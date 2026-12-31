// Exercise the real bridge callbacks with a synthetic BSA service. No radio.
#include "bsa_client.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

using namespace carplay::wireless;
using namespace carplay::wireless::bsa_abi;

namespace {
void (*management)(int, void*);
void (*gateway)(int, void*);
int sessions, enables;
enum { Normal, LostOnConnect, LostOnDial, Rejected, PhoneAbsent } scenario;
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
int dial(DgOpen*) {
    if (scenario == Rejected) return 105;
    if (scenario == LostOnDial) {
        management(0, nullptr);
        return 0;
    }
    DgOpenMsg msg{};
    msg.status = scenario == PhoneAbsent ? 105 : 0;
    msg.handle = 1;
    msg.uipc_channel = 11;
    gateway(kDgOpenEvt, &msg);
    return 0;
}
uint8_t opened(uint8_t, void (*)(BtHdr*)) { return 1; }
uint8_t ready(uint8_t, uint32_t, void*) { return 1; }
void unused() { std::abort(); }
}

extern "C" void* __wrap_dlopen(const char*, int) { return &sessions; }
extern "C" void* __wrap_dlsym(void*, const char* name) {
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
    SYMBOL(UIPC_Open, opened);
    SYMBOL(UIPC_Ioctl, ready);
#undef SYMBOL
    return reinterpret_cast<void*>(unused);
}

int main() {
    alarm(5);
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
    management(0, nullptr);
}
