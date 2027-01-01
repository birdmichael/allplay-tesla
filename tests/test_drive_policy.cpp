#include "drive_policy.h"
#include "assist_display.h"
#include "airplay/audio_uplink.h"
#include "cover_art.h"
#include <cairo.h>
#include "projection/androidauto/backend_androidauto.h"
#include "projection/androidauto/aap.h"
#include "port/platform.h"
#include "share_usage.h"
#include "session_cards.h"
#include "route_guidance.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <thread>

namespace allplay {
int readAssistLabel() { return 0; }
} // namespace allplay

int main() {
    using namespace allplay;
    namespace aa = core::projection::androidauto;
    aa::AndroidAutoOptions opt;
    std::string error;
    core::PlatformServices services{};
    assert(aa::AndroidAutoBackend(opt).probe(services,&error).empty() && !error.empty());
    opt.usb.probeDevices = [](std::string*) { return std::vector<std::string>{"simulated"}; };
    auto found = aa::AndroidAutoBackend(opt).probe(services,&error);
    assert(found.size()==1 && found[0].transport=="usb" && found[0].id=="simulated");
    const uint8_t sample[]={1,2,3,4,5};
    auto frame=aa::encodeFrame(aa::Channel::Video,false,false,sample,sizeof sample,true,true,sizeof sample);
    aa::FrameParser parser;
    aa::Frame parsed;
    parser.feed(frame.data(),2);
    assert(!parser.next(&parsed));
    parser.feed(frame.data()+2,frame.size()-2);
    assert(parser.next(&parsed) && parsed.channel==aa::Channel::Video && parsed.payload.size()==5);
    DisplayPolicy d;
    d.mode = 1;
    d.last = 1000000;
    assert(d.refineStill(3000000, false, false, false));
    assert(!d.refineStill(2999999, false, false, false));
    assert(!d.refineStill(3000000, true, false, false));
    assert(!d.refineStill(3000000, false, true, false));
    assert(!d.refineStill(3000000, false, false, true));
    d.boostUntil = 3000001;
    assert(!d.refineStill(3000000, false, false, false));
    d.hidden = true;
    assert(!d.refineStill(4000000, false, false, false));
    d = {};
    for (int i=0;i<6;++i) d.submitted(20000*i,18000);
    d.last=100000;
    assert(d.defer(115000,false,false) && !d.defer(135000,false,false));
    assert(!d.defer(115000,true,false));
    d.last = 100000;
    d.mode = 2;
    assert(d.defer(115000,false,false));
    assert(!d.defer(115000,true,false) && !d.defer(115000,false,true));
    d.boostUntil = 140000;
    assert(!d.defer(115000,false,false));
    assert(!d.visibility(true,150000));
    d.last = 160000;
    assert(d.defer(500000,false,false));
    assert(!d.releaseDue(15149999));
    assert(d.releaseDue(15150000));
    assert(!d.releaseDue(16000000));
    assert(d.visibility(false,17000000) && !d.defer(17000000,false,false));
    RetryDri r;
    for (int i=0; i<3; ++i) {
        r.backoff(123);
        auto due = 123 + (15000000LL << i);
        assert(!r.ready(due-1) && r.ready(due) && !r.ready(due));
    }
    r.backoff(999);
    assert(!r.ready(999999999));
    AudioMix m{4,80,60};
    assert(m.gain(false,true,true)==20 && m.gain(false,true,false)==80);
    assert(m.gain(true,false,false)==60 && m.gain(false,false,true)==100);
    m.mode = 1;
    assert(!m.gain(false,true,false) && m.gain(true,false,false)==60);
    m.mode = 2;
    assert(!m.gain(true,false,true) && m.gain(false,true,true)==80);
    m.mode = 3;
    assert(!m.gain(false,false,false) && !m.gain(true,false,true));
    char rules[] = "1 4321 ACCEPT all -- ap eth0.2 192.168.9.0/24 0.0.0.0/0\n"
                   "1 9999 RETURN all -- ap eth0.2 192.168.9.0/24 0.0.0.0/0\n"
                   "1 1234 ACCEPT all -- eth0.2 ap 0.0.0.0/0 192.168.9.0/24\n";
    unsigned long long sum;
    assert(share_usage(rules,"ap","eth0.2","192.168.9.0/24",&sum) && sum==5555);
    char partial[]="1 4 ACCEPT all -- ap eth0.2 192.168.9.0/24 0.0.0.0/0";
    assert(!share_usage(partial,"ap","eth0.2","192.168.9.0/24",&sum));
    using core::iap2::Params;
    RouteGuidance link(true);
    link.reset(1,true);
    link.subscribed(2);
    auto state = Params().u8(1,1).u32(7,4200).u32(10,320).u16List(13,{2,3}).u16(16,2).encode();
    auto turn = Params().u16(1,2).str(2,"测试转向").encode();
    link.receive(0x5201,state,3);
    link.receive(0x5202,turn,4);
    assert(!sessionCards.read().instruction[0]);
    sessionCards.enabled = true;
    sessionCards.reset();
    link.receive(0x5201,state,5);
    link.receive(0x5202,turn,6);
    link.receive(0x5204,Params().u16(1,2).str(3,"测试车道").encode(),7);
    auto data=sessionCards.read();
    assert(!strcmp(data.instruction,"测试转向") && data.next_m==320 && !strcmp(data.lane,"测试车道"));
    link.receive(0x5201,Params().u16(0,99).u32(10,123).encode(),8);
    assert(sessionCards.read().next_m==320);
    link.receive(0x5201,Params().str(19,"app-one").encode(),8);
    link.receive(0x5201,Params().str(19,"app-two").u8(1,1).encode(),8);
    assert(!sessionCards.read().instruction[0]);
    link.receive(0x5201,state,8);
    link.receive(0x5202,turn,8);
    link.receive(0x5201,Params().u16List(13,{3}).encode(),9);
    assert(!sessionCards.read().instruction[0] && sessionCards.read().next_m == -1);
    link.receive(0x5201,Params().u8(1,0).encode(),10);
    assert(sessionCards.read().remaining_m == -1);
    Params item;
    item.str(1,"测试标题").u32(4,210000).str(12,"测试艺人");
    NowPlayingDecoder media;
    media.services.nowPlaying = [](const auto &n){ sessionCards.update(n); };
    media.onNowPlaying(Params().group(0,item).encode());
    assert(!strcmp(sessionCards.read().artist,"测试艺人"));
    assert(sessionCards.read().duration_ms==210000);
    media.onNowPlaying(Params().group(0,Params().str(12,"歌手")).encode());
    assert(!strcmp(sessionCards.read().artist,"歌手"));
    assert(!strcmp(sessionCards.read().title,"测试标题"));
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24,64,64);
    auto *ctx = cairo_create(surface);
    cairo_set_source_rgb(ctx,0,1,0);
    cairo_paint(ctx);
    std::vector<uint8_t> png;
    assert(cairo_surface_write_to_png_stream(surface,[](void *p,const unsigned char *d,unsigned n) {
        auto &v=*static_cast<std::vector<uint8_t>*>(p);
        v.insert(v.end(),d,d+n);
        return CAIRO_STATUS_SUCCESS;
    },&png) == CAIRO_STATUS_SUCCESS);
    cairo_destroy(ctx);
    cairo_surface_destroy(surface);
    sessionCards.cover(png);
    std::vector<uint8_t> cover;
    unsigned revision=0;
    assert(sessionCards.takeCover(revision,cover) && cover==png);
    uint32_t pixels[DRIVE_ART*DRIVE_ART]{};
    assert(thumbnail(cover,pixels) && (pixels[0]&0xffffff)==0x00ff00);
    assert(!thumbnail({},pixels));
    assert(!sessionCards.takeCover(revision,cover));
    sessionCards.reset();
    assert(sessionCards.takeCover(revision,cover) && cover.empty());
    assert(!sessionCards.read().title[0]);

    // Verify AssistDisplay on-demand wake/suspend with zero polling when disabled.
    static std::atomic<int> assistReads{0};
    static std::atomic<int> assistReturn{1};
    AssistDisplay assist([] {
        assistReads.fetch_add(1);
        return assistReturn.load();
    });
    assert(!assist.isEnabled());
    assert(assist.sample(true) == 0 && assistReads.load() == 0);
    assist.setEnabled(true);
    assert(assist.isEnabled());
    int label = 0;
    for (int i = 0; i < 40 && !label; ++i) {
        label = assist.sample(true);
        if (!label) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(label == 1 && assistReads.load() >= 1);
    assist.setEnabled(false);
    assert(!assist.isEnabled() && assist.sample(true) == 0);
    const int readsAfterDisable = assistReads.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    assert(assistReads.load() == readsAfterDisable);

    // Verify AudioUplink runtime voice recovery toggle.
    core::airplay::setVoiceRecoveryEnabled(true);
    assert(core::airplay::voiceRecoveryEnabled());
    core::airplay::setVoiceRecoveryEnabled(false);
    assert(!core::airplay::voiceRecoveryEnabled());
}
