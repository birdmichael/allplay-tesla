#include "audio_output.h"
#include "media_route.h"
#include <alsa/asoundlib.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <thread>
#include <vector>
#include <chrono>
#include <iterator>
#include <string>
#include <fstream>
#include <algorithm>
using namespace std::chrono;
using Clock = steady_clock;

bool nativePlayerRunning() { std::abort(); }
bool pauseNativePlayback() { std::abort(); }
bool nativeMixerAvailable() { return false; }
MediaRoute::Playback nativePlayback() { std::abort(); }
// Only the writer thread accesses this sink. Emulate a 12k-frame
// prefill and 6k-frame steady period. Count starvation up to restart.
static Clock::time_point horizon, start;
static bool playing=false;
static int xruns=0;
static double starved=0, firstMs=0;
static long long total=0;
static unsigned prefill=0;
extern "C" snd_pcm_sframes_t __wrap_snd_pcm_writei(snd_pcm_t*, const void*, snd_pcm_uframes_t n) {
    auto now=Clock::now();
    if (playing && now>horizon) {
        ++xruns;
        playing=false;
        return -EPIPE;
    }
    if (!playing) {
        auto accepted=std::min<unsigned>(12000-prefill,n);
        total+=accepted;
        prefill+=accepted;
        if (prefill==12000) {
            if (!xruns) firstMs=duration<double,std::milli>(now-start).count();
            else {
                double gap=duration<double,std::milli>(now-horizon).count();
                std::printf("%.3f underrun=%.1fms\n",duration<double>(now-start).count(),gap);
                starved+=gap;
            }
            playing=true;
            prefill=0;
            horizon=now+250ms;
        }
        return accepted;
    }
    auto span=nanoseconds(n*1000000000LL/48000);
    if (horizon+span>now+250ms) std::this_thread::sleep_until(horizon-125ms);
    horizon+=span;
    total+=n;
    return n;
}

int main(int argc,char**argv) {
    std::setbuf(stdout,nullptr);
    if (argc != 3 || (std::strcmp(argv[1], "late") && std::strcmp(argv[1], "loss") && std::strcmp(argv[1], "burst"))) {
        std::fprintf(stderr, "usage: music-replay late|loss|burst <48k stereo test tone.adts>\n");
        return 1;
    }
    std::ifstream file(argv[2],std::ios::binary);
    std::vector<unsigned char> b((std::istreambuf_iterator<char>(file)),{});
    std::vector<std::vector<unsigned char>> tone;
    for (size_t p=0;p+7<=b.size();) {
        if (b[p] != 0xff || (b[p+1]&0xf7)!=0xf1 || ((b[p+2]>>2)&15)!=3 ||
            ((b[p+2]&1)*4 + (b[p+3]>>6))!=2) return 2;
        size_t size=((b[p+3]&3)<<11)|(b[p+4]<<3)|(b[p+5]>>5);
        if (size<=7||size>b.size()-p) return 2;
        tone.emplace_back(b.begin()+p+7,b.begin()+p+size);
        p+=size;
    }
    if (tone.size()<82) return 3;
    auto audio=makeAudioOutput("null",nullptr,false);
    audio->configure(core::AudioCodec::AAC_LC,48000,2);
    // Timestamp deficits per scan from live observations. Intra-scan
    // distribution is synthetic, not captured traffic. Never use a song.
    const int missing[]={23,12,17,19,27};
    // A 597 ms arrival gap with a missing frame, observed at 14:57:25.
    const bool burst=std::string(argv[1])=="burst";
    const bool late=std::string(argv[1])=="late";
    int sent=0;
    start=Clock::now();
    for (int batch=0;batch<(late || burst ? 48 : 405);++batch) {
        int pos=(batch+70)%78, scan=(batch+70)/78-1;
        bool incident=scan>=0&&scan<5&&pos<8;
        int loss=burst ? int(batch==8) : incident&&!late ? missing[scan]/8+(pos<missing[scan]%8):0;
        auto delay=burst && batch==8 ? 213ms : late && batch%9==5 ? 125ms : 0ms;
        std::this_thread::sleep_until(start+384ms*batch+delay);
        for (int k=0;k<18;++k) {
            if (k<loss) continue;
            int idx=batch*18+k;
            auto &data=tone[idx%80+2];
            audio->feed(data.data(),data.size(),idx*1024u);
            ++sent;
        }
    }
    std::this_thread::sleep_for(950ms);
    audio->reset();
    std::printf("sent=%d written=%lld first_ms=%.1f xruns=%d starvation_ms=%.1f\n",sent,total,firstMs,xruns,starved);
    return total < int64_t(sent)*1024 || (late && total != int64_t(sent)*1024);
}
