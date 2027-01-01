#include "session_cards.h"
#include "playback_guard.h"
#include "../src/supervisor/restart_window.h"
#include "assist_display.h"
#include "media_card.h"
#include "wired/lwip_ports.h"
#include "airplay/rtsp.h"
extern "C" {
#include "ncm_codec.h"
}
#include <cassert>
#include <cstring>
#include <iostream>

using namespace allplay;
using core::iap2::Params;

static void metadata() {
    SessionCards cards;
    NowPlayingDecoder decoder;
    cards.enabled=true;
    decoder.services.nowPlaying=[&](const auto &info){ cards.update(info); };
    decoder.services.artwork=[&](const auto &bytes){ cards.cover(bytes); };
    std::vector<uint8_t> response;
    decoder.reply=[&](const auto &packet){ response=packet; };
    auto send=[&](Params fields){
        decoder.onNowPlaying(Params().group(0,fields).encode());
    };
    send(Params().bytes(0,{0,0,0,0,0,0,0,1}).str(1,"A").u32(4,200000).str(6,"B").str(12,"C").u8(26,128));
    decoder.onNowPlaying(Params().group(1,Params().u8(0,2).u32(1,14000)).encode());
    auto info=cards.read();
    assert(!strcmp(info.artist,"C") && !strcmp(info.album,"B") && info.duration_ms==200000);
    assert(info.elapsed_ms==14000 && info.playback==2);
    send(Params().str(12,"D"));
    assert(!strcmp(cards.read().artist,"D") && !strcmp(cards.read().title,"A"));
    decoder.onFileTransfer({128,4,0,0,0,0,0,0,0,4});
    assert(response.size()==2 && response[1]==1);
    decoder.onFileTransfer({128,0xc0,0xff,0xd8,0xff,0xd9});
    unsigned revision=0;
    std::vector<uint8_t> art;
    assert(cards.takeCover(revision,art) && art.size()==4);
    decoder.onFileTransfer({128,4,0,0,0,0,0,0,0,4});
    send(Params().bytes(0,{0,0,0,0,0,0,0,2}).str(1,"A"));
    decoder.onFileTransfer({128,0xc0,0xff,0xd8,0xff,0xd9});
    info=cards.read();
    assert(info.track==2 && !info.artist[0] && !info.album[0] && !info.elapsed_ms);
    assert(cards.takeCover(revision,art) && art.empty());
    decoder.onFileTransfer({129,4,0,0,0,0,0,4,0,1});
    assert(response[1]==2);
    send(Params().str(1,"Delta").str(12,"Artist").u32(4,90000));
    assert(cards.read().track==0 && !strcmp(cards.read().title,"Delta"));
    send(Params().bytes(0,{0,0,0,0,0,0,0,3}));
    info=cards.read();
    assert(info.track==3 && !strcmp(info.title,"Delta") &&
           !strcmp(info.artist,"Artist") && info.duration_ms==90000);
    cards.cover({0xff,0xd8,0xff,0xd9});
    assert(cards.takeCover(revision,art) && !art.empty());
    send(Params().str(1,"Next"));
    assert(cards.takeCover(revision,art) && art.empty());
    assert(cards.read().track==0 && !cards.read().artist[0]);
    cards.enabled=false;
    send(Params().str(1,"hidden"));
    assert(!cards.read().title[0]);
}

static void panel() {
    media_panel::MediaCard c("test","local/","none.jpg");
    NowPlayingInfo i{};
    i.trackId=1; i.title="A"; i.artist="C"; i.album="shared"; i.playbackStatus=1;
    c.on_now_playing(i,1000);
    assert(c.poll(1001).empty());
    c.on_audio_started(1002);
    c.on_cover("a.jpg",1100);
    assert(!c.poll(1101).empty());
    c.poll(1500);
    i.trackId=2; i.title="B";
    c.on_now_playing(i,2000);
    c.poll(2001);
    bool changed=false;
    for (const auto &message:c.poll(2900)) {
        assert(message.find("a.jpg")==std::string::npos);
        if (message.find("none.jpg")!=std::string::npos) changed=true;
    }
    assert(changed);
    assert(c.on_car_message(R"({"method":"SleepPlayback","source":"XimalayaWeb"})",3100)==core::MediaKey::Pause);
    c.on_now_playing(i,3150);
    assert(c.poll(3151).empty());
    c.on_audio_started(4000);
    assert(!c.poll(4001).empty());
    c.on_session_end();
    c.poll(4002);
    assert(c.poll(5000).empty());
    c.on_now_playing(i,5001);
    assert(c.poll(5002).empty());
    c.on_audio_started(5003);
    assert(!c.poll(6000).empty());
}

static void transport() {
    uint8_t data[1514]={}, buf[1600]={};
    for (size_t i=0;i<sizeof data;i++) data[i]=uint8_t(7*i+9);
    for (size_t n=60;n<=1514;n++) {
        auto size=ntb16_build_single(buf,sizeof buf,data,n,uint16_t(n));
        assert(size>=32+n && size%512);
        auto check=[](const uint8_t *packet,size_t count,void *expected){
            assert(*static_cast<size_t*>(expected)==count);
            for (size_t i=0;i<count;i++) assert(packet[i]==uint8_t(7*i+9));
        };
        assert(ntb16_parse(buf,size,check,&n)==1);
    }
    wired::MuxByteStream stream([](const uint8_t*,size_t){return true;});
    stream.pushRx(data,24);
    assert(stream.read(buf,24,5)==24 && !memcmp(data,buf,24));
    stream.markClosed();
    assert(stream.read(buf,24,5)==-1 && !stream.writeAll(data,24));
    carplay::LwipStack stack;
    stack.set_io([](const uint8_t*,size_t){return true;},[]{});
    for (int i=0;i<10;++i) {
        assert(stack.bring_up({2,3,4,5,6,7}));
        auto tcp=stack.listen_tcp(7000,[](auto c){c->close_now();});
        auto udp=stack.bind_udp(0,[](const auto&,const auto*,size_t){});
        assert(tcp && udp);
        tcp->close_now(); udp->close_now();
        stack.bring_down();
    }
}

int main() {
    metadata(); panel(); transport();
    PlaybackGuard watch;
    for(unsigned t=0;t<30000;t+=100) assert(watch.step(t,0,0,true)==PlaybackGuard::NoneNeeded);
    for(unsigned t=30000;t<40000;t+=100) assert(watch.step(t,t,0,false)==PlaybackGuard::NoneNeeded);
    unsigned requested=0,recovered=0;
    for(unsigned t=40000;t<=50000;t+=100) {
        auto action=watch.step(t,t,0,true);
        if (action==PlaybackGuard::Keyframe) ++requested;
        if (action==PlaybackGuard::Recover) ++recovered;
    }
    assert(requested==1 && recovered==1);
    RestartWindow failures{};
    assert(!restart_cooldown(&failures,50));
    assert(!restart_cooldown(&failures,120000));
    assert(restart_cooldown(&failures,250000));
    assert(!restart_cooldown(&failures,550000));
    core::airplay::RtspServer listener;
    assert(listener.reserveWired(true) && !listener.reserveWired(true));
    listener.pauseConnections(true);
    assert(listener.reserveWired(false) && !listener.reserveWired(true));
    listener.pauseConnections(false);
    assert(listener.reserveWired(true) && listener.reserveWired(false));
    assert(assistLabel("Active","Enabled")==1);
    assert(assistLabel("Available","Hold")==2);
    assert(!assistLabel("Fault","Enabled") && !assistLabel("ActiveFault","Enabled"));
    DriveSpeed speed{1000,80,0};
    assert(drive_speed_value(speed,999)==-1 && drive_speed_value(speed,1500)==80);
    assert(drive_speed_value(speed,1751)==-1);
    std::cout<<"OK: metadata, artwork, media handoff, NCM, USB stream, lwIP restart and speed expiry\n";
}
