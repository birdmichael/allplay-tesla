// Exercise the real bridge callbacks with a synthetic BSA service. No radio.
#include "bsa_client.h"
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unistd.h>

using namespace carplay::wireless;
using namespace carplay::wireless::bsa_abi;

namespace {
void (*management)(int, void*);
void (*gateway)(int, void*);
void (*channelEvent)(BtHdr*);
int sessions, enables;
bool incomplete = false;
enum { Normal, WrongPhone, WrongChannel, LostOnConnect, LostOnDial, Rejected, PhoneAbsent, LateClose, ClosedDuringOpen } scenario;
int closes;
template<class T> int init(T*) { return 0; }
int connect_service(MgtOpen* p) {
    ++sessions;
    management = p->callback;
    if (scenario == LostOnConnect) management(0, nullptr);
    return 0;
}
int enable(DgEnable* p) {
    ++enables;
    gateway = p->cback;
    return 0;
}
int dial(DgOpen* request) {
    if (scenario == Rejected) return 105;
    if (scenario == LostOnDial) {
        management(0, nullptr);
        return 0;
    }
    DgOpenMsg msg{};
    std::memcpy(msg.bd_addr, request->bd_addr,6);
    msg.service=request->service;
    if (scenario==WrongPhone) msg.bd_addr[5]^=1;
    msg.status = scenario == PhoneAbsent ? 105 : 0;
    if (scenario == LateClose) gateway(kDgCloseEvt, nullptr);
    msg.handle = scenario == LateClose ? 2 : 1;
    msg.uipc_channel = scenario == LateClose ? 12 : 11;
    if (scenario==WrongChannel) msg.uipc_channel=0;
    gateway(kDgOpenEvt, &msg);
    if (scenario == ClosedDuringOpen) gateway(kDgCloseEvt, nullptr);
    return 0;
}
int close_dg(DgClose* p) {
    assert(p->handle);
    ++closes;
    return 0;
}
void close_channel(uint8_t) {}
void free_message(void*) {}
uint8_t opened(uint8_t, void (*cb)(BtHdr*)) { channelEvent = cb; return 1; }
void channel_closed(uint8_t ch) {
    BtHdr msg{};
    msg.event = kUipcCloseEvt;
    msg.layer_specific = ch;
    channelEvent(&msg);
}
uint8_t ready(uint8_t, uint32_t, void*) { return 1; }
void unused() { std::abort(); }
}

extern "C" void* __wrap_dlopen(const char*, int) { return &sessions; }
extern "C" void* __wrap_dlsym(void*, const char* name) {
    if (incomplete && !std::strcmp(name, "BSA_DmGetConfigInit")) return nullptr;
#define SYMBOL(label, fn) if (!std::strcmp(name, #label)) return reinterpret_cast<void*>(fn)
    SYMBOL(BSA_MgtOpenInit, init<MgtOpen>);
    SYMBOL(BSA_MgtOpen, connect_service);
    SYMBOL(BSA_MgtCloseInit, init<MgtClose>);
    SYMBOL(BSA_MgtClose, init<MgtClose>);
    SYMBOL(BSA_DgEnableInit, init<DgEnable>);
    SYMBOL(BSA_DgEnable, enable);
    SYMBOL(BSA_DgDisableInit, init<DgDisable>);
    SYMBOL(BSA_DgDisable, init<DgDisable>);
    SYMBOL(BSA_DgOpenInit, init<DgOpen>);
    SYMBOL(BSA_DgOpen, dial);
    SYMBOL(BSA_DgCloseInit, init<DgClose>);
    SYMBOL(BSA_DgClose, close_dg);
    SYMBOL(UIPC_Open, opened);
    SYMBOL(UIPC_Close, close_channel);
    SYMBOL(UIPC_Ioctl, ready);
    SYMBOL(GKI_freebuf, free_message);
#undef SYMBOL
    return reinterpret_cast<void*>(unused);
}

int main() {
    alarm(5);
    {
        incomplete = true;
        BsaClient incompatible;
        assert(!incompatible.connect() && !incompatible.connect());
        assert(!incompatible.is_connected() && sessions == 0);
        incomplete = false;
    }
    BsaClient client;
    auto open = [&] { return client.open_rfcomm({}, {}, 18000); };
    assert(client.connect() && open());
    management(1, nullptr);
    assert(client.is_connected() && client.is_rfcomm_open());
    management(0, nullptr);
    assert(!client.is_connected() && !client.is_rfcomm_open());
    uint8_t byte;
    assert(client.rfcomm_read(&byte, 1, 18000) == -1);
    scenario = LostOnConnect;
    assert(!client.connect());
    scenario = LostOnDial;
    assert(client.connect() && !open() && !client.is_connected());
    scenario = PhoneAbsent;
    assert(client.connect() && !open() && client.is_connected());
    scenario = Rejected;
    assert(!open() && !client.is_connected());
    scenario = Normal;
    assert(client.connect() && open());
    assert(sessions == 5 && enables == 4);
    // The previous close arrived between the new dial and its successful
    // OPEN on the vehicle. It must not poison the new channel.
    client.close_rfcomm();
    assert(closes == 1);
    // Local close is asynchronous. A new dial must wait for confirmation.
    std::thread ack([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        gateway(kDgCloseEvt, nullptr);
    });
    assert(open());
    ack.join();
    assert(client.is_rfcomm_open());
    // Remote channel EOF may also be followed by the previous gateway's
    // close notification while the next dial is pending.
    channel_closed(11);
    scenario = LateClose;
    assert(open());
    channel_closed(11);
    assert(client.is_rfcomm_open());
    channel_closed(12);
    assert(!client.is_rfcomm_open());
    scenario = ClosedDuringOpen;
    assert(!open() && !client.is_rfcomm_open());
    scenario = Normal;
    assert(open());
    gateway(kDgCloseEvt, nullptr);
    assert(!client.is_rfcomm_open());
    // A lost close event cannot block subsequent dials indefinitely.
    assert(open());
    client.close_rfcomm();
    assert(!open() && !client.is_connected());
    assert(client.connect() && open());
    management(0,nullptr);
    scenario=WrongPhone;
    assert(client.connect() && !open() && !client.is_rfcomm_open());
    gateway(kDgCloseEvt, nullptr);
    scenario=WrongChannel;
    assert(!open() && !client.is_rfcomm_open());
    gateway(kDgCloseEvt, nullptr);
    scenario=Normal;
    assert(open());
    client.serverReplaced();
    assert(!client.is_connected() && !client.is_rfcomm_open());
    assert(client.connect() && open());
    management(0, nullptr);
}
