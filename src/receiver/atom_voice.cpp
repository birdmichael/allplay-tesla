// The 10 ms WebRTC APM pipeline and denormal guard are adapted from
// DooperJ/MCU2-CarPlay 53bba5b, src/audio/echo_canceller.cpp (GPL-3.0).
#include "atom_voice.h"
#include "no_denormals.h"
#include <api/audio/audio_processing.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <cstdio>

namespace allplay {
namespace {
constexpr size_t frames=480;
constexpr size_t capacity=frames*2*24;
struct Reference {
    std::mutex lock;
    std::atomic<bool> active{false};
    std::array<int16_t,capacity> samples{};
    size_t start=0, size=0;
} reference;
}
struct AtomVoice::State {
    webrtc::scoped_refptr<webrtc::AudioProcessing> processor;
    unsigned slow=0;
    bool owns=false;
};

AtomVoice::AtomVoice() : state(std::make_unique<State>()) {
    carplay::NoDenormals fast;
    webrtc::AudioProcessing::Config cfg;
    cfg.echo_canceller.enabled=true;
    cfg.high_pass_filter.enabled=true;
    cfg.noise_suppression.enabled=true;
    cfg.noise_suppression.level=webrtc::AudioProcessing::Config::NoiseSuppression::kModerate;
    auto &gain=cfg.gain_controller2;
    gain.enabled=true;
    gain.adaptive_digital.enabled=true;
    gain.adaptive_digital.initial_gain_db=6;
    gain.adaptive_digital.max_gain_db=18;
    gain.adaptive_digital.max_output_noise_level_dbfs=-45;
    state->processor=webrtc::AudioProcessingBuilder().SetConfig(cfg).Create();
    if (!state->processor) return;
    std::lock_guard<std::mutex> lock(reference.lock);
    state->owns=!reference.active.exchange(true);
}
AtomVoice::~AtomVoice() {
    if (!state->owns) return;
    std::lock_guard<std::mutex> lock(reference.lock);
    reference.active=false;
    reference.samples.fill(0);
    reference.start=reference.size=0;
}

void AtomVoice::played(const int16_t *data, size_t count) {
    if (!reference.active.load()) return;
    std::unique_lock<std::mutex> lock(reference.lock,std::try_to_lock);
    if (!lock || !reference.active.load()) return;
    // Never wait on a microphone, and never retain more than 240 ms.
    if (count>capacity/2) { data+=(count-capacity/2)*2; count=capacity/2; }
    const size_t n=count*2;
    auto &r=reference;
    const size_t tail=(r.start+r.size)%capacity;
    const size_t first=std::min(capacity-tail,n);
    std::copy_n(data,first,r.samples.begin()+tail);
    std::copy_n(data+first,n-first,r.samples.begin());
    if (r.size+n>capacity) r.start=(tail+n)%capacity;
    r.size=std::min(capacity,r.size+n);
}

bool AtomVoice::clean(int16_t *mic, size_t n) {
    if (!state->owns || !n || n%frames) return false;
    using Clock=std::chrono::steady_clock;
    const auto begin=Clock::now();
    carplay::NoDenormals fast;
    const webrtc::StreamConfig stereo(48000,2), mono(48000,1);
    auto &apm=*state->processor;
    for(size_t i=0;i<n;i+=frames) {
        int16_t far[frames*2]{}, out[frames];
        {
            std::lock_guard<std::mutex> lock(reference.lock);
            auto &r=reference;
            auto available=std::min(frames*2,r.size);
            auto first=std::min(available,capacity-r.start);
            std::copy_n(r.samples.begin()+r.start,first,far);
            std::copy_n(r.samples.begin(),available-first,far+first);
            r.start=(r.start+available)%capacity;
            r.size-=available;
        }
        if (apm.ProcessReverseStream(far,stereo,mono,out)!=0) return false;
        apm.set_stream_delay_ms(0);
        if (apm.ProcessStream(mic+i,mono,mono,out)!=0) return false;
        std::copy_n(out,frames,mic+i);
    }
    // Preserve capture cadence on the A3950 under competing load.
    if (Clock::now()-begin > std::chrono::milliseconds(8*n/frames)) ++state->slow;
    else if (state->slow) --state->slow;
    return state->slow<3;
}
}
