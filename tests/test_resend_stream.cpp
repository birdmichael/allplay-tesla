// In-memory media transport. The real stream processes synthetic packets,
// including a lost packet recovered on either socket and a duplicate reply.
#include "airplay/audio_stream.h"
#include "crypto/chacha20poly1305.h"
#include "crypto/hkdf.h"
#include <cassert>
#include <deque>
#include <cstring>
#include <condition_variable>
#include <cstdio>

using Bytes=std::vector<uint8_t>;
using namespace std::chrono_literals;

struct Case : core::IAudioOutput {
    std::deque<Bytes> data,control;
    std::vector<Bytes> answers;
    unsigned blockedWithReplies=0;
    unsigned requests=0, concealed=0;
    bool onData=false;
    std::mutex lock;
    std::condition_variable done;
    std::vector<uint32_t> timestamps;
    void configure(core::AudioCodec,int,int) override {}
    void reset() override {}
    void concealOpusBefore(const uint8_t* next,size_t size) override {
        assert(size==10 && *next==3 && timestamps.size()==1);
        ++concealed;
    }
    void feed(const uint8_t *p,size_t size,uint32_t stamp) override {
        std::lock_guard<std::mutex> guard(lock);
        assert(size==10 && p[0]==stamp/1024);
        timestamps.push_back(stamp);
        done.notify_one();
    }
};
struct Socket : core::IUdpSocket {
    Case& test;
    bool control;
    Socket(Case &t,bool c):test(t),control(c){}
    bool bind(uint16_t,std::string*) override { return true; }
    uint16_t port() const override { return control?5001:5000; }
    void close() override {}
    bool send(const uint8_t*,size_t) override { return false; }
    bool sendTo(const core::UdpPeer& peer,uint16_t port,const uint8_t *p,size_t n) override {
        assert(peer.valid && control && port==6000 && n==8);
        assert(p[1]==0xd5 && p[4]==0 && p[5]==2 && p[6]==0 && p[7]==test.answers.size());
        ++test.requests;
        auto &q=test.onData?test.data:test.control;
        for (const auto &packet:test.answers) q.push_back(packet);
        q.push_back(test.answers.back()); // duplicate
        return true;
    }
    int recv(uint8_t *dst,size_t cap,int ms) override {
        auto &q=control?test.control:test.data;
        if(q.empty()){
            if(!control && ms>0 && !test.control.empty()) ++test.blockedWithReplies;
            if(ms>0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            return 0;
        }
        auto packet=std::move(q.front()); q.pop_front();
        assert(packet.size()<=cap); std::memcpy(dst,packet.data(),packet.size());
        return int(packet.size());
    }
};
static void exercise(bool onData,bool enabled,core::AudioCodec codec=core::AudioCodec::AAC_LC, uint8_t last=3) {
    Case t;
    t.onData=onData;
    Bytes secret(32,17);
    auto key=core::crypto::hkdfSha512(secret,"DataStream-Salt1","DataStream-Output-Encryption-Key",32);
    for(uint8_t i=1;i<=last;i++) {
        Bytes packet{0x80,0x60,0,i,0,0,uint8_t(i*4),0,0,0,0,1};
        Bytes payload(10,i);
        auto nonce=core::crypto::nonce64(i);
        auto sealed=core::crypto::chachaSeal(key.data(),nonce,packet.data()+4,8,payload.data(),payload.size());
        packet.insert(packet.end(),sealed.begin(),sealed.end());
        packet.insert(packet.end(),nonce.begin()+4,nonce.end());
        if(i>1 && i<last) {
            Bytes answer{0x80,0xd6,0,1};
            answer.insert(answer.end(),packet.begin(),packet.end());
            t.answers.push_back(std::move(answer));
        } else t.data.push_back(packet);
    }
    core::UdpPeer peer{};
    peer.valid=true;
    bool control=false;
    core::airplay::AudioStream rx(core::IAudioOutput::Role::Main,
        [&]{auto s=std::make_unique<Socket>(t,control); control=true; return s;},
        secret,"1",codec,48000,2,&t,peer,enabled?6000:0);
    {
        std::unique_lock<std::mutex> guard(t.lock);
        assert(t.done.wait_for(guard,2s,[&]{return t.timestamps.size()>=(enabled?last:2u);}));
    }
    rx.stop();
    assert(t.concealed==(codec==core::AudioCodec::OPUS && last==3 ? 1u : 0u));
    assert(!t.blockedWithReplies);
    assert(t.requests==(enabled?1u:0u));
    if(enabled) {
        assert(t.timestamps.size()==last);
        for(unsigned i=0;i<last;++i) assert(t.timestamps[i]==(i+1)*1024);
    }
    else assert((t.timestamps==std::vector<uint32_t>{1024,last*1024u}));
}
int main(){
    setenv("ALLPLAY_AUDIO_RESEND","1",1);
    exercise(false,true,core::AudioCodec::AAC_LC,34); // 32 queued control replies
    exercise(true,true); exercise(false,true); exercise(false,false);
    exercise(false,false,core::AudioCodec::OPUS);
    exercise(false,false,core::AudioCodec::OPUS,4);
    exercise(false,false,core::AudioCodec::LPCM);
    std::puts("PASS AAC recovery on data or control with duplicate, and no-control fallback");
}
