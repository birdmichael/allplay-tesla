// Offline synthetic input only. No socket, ALSA device or vehicle service.
#include "music_buffer.h"
#include "airplay/audio_reorder.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>

using namespace std::chrono_literals;
using core::airplay::AudioReorder;
using Block = MusicBuffer::Block;

static void reorder(bool music) {
    AudioReorder q(music);
    auto t = AudioReorder::Clock::time_point{};
    std::vector<uint32_t> out;
    auto emit = [&](const uint8_t* data, size_t len, uint32_t stamp, uint64_t missed) {
        if (!out.empty()) assert(stamp == out.back() + missed + 1);
        assert(len == 1 && *data == uint8_t(stamp));
        out.push_back(stamp);
    };
    auto send = [&](int seq) {
        auto byte = uint8_t(seq);
        q.push(&byte, 1, seq, uint16_t(seq), t, emit);
    };
    send(65534);
    send(65536);
    send(65536); // duplicate while pending
    t += 20ms;
    send(65535);
    send(65535); // old duplicate
    assert((out == std::vector<uint32_t>{65534,65535,65536}));
    assert(q.receiveTimeout(t, 50) == 50);
    send(65539);
    t += 34ms;
    send(65538);
    t += 5ms;
    assert(q.receiveTimeout(t, 50) == (music ? 1 : 6));
    q.drain(t, emit);
    assert(out.size() == 3);
    t += 1ms;
    assert(q.receiveTimeout(t, 50) == (music ? 0 : 5));
    q.drain(t, emit);
    // A lost packet at the tail of a batch may only hold AAC until the
    // next receive timeout. Voice and prompts still have 5 ms left.
    assert(out.size() == (music ? 5 : 3));
    assert(q.receiveTimeout(t, 50) == (music ? 50 : 5));
    send(65537);
    assert(out.back() == 65539 && out.size() == (music ? 5 : 6));

    const auto count = out.size();
    const int limit = 8;
    for (int i = 0; i < limit; ++i) send(65541+i);
    assert(out.size() == count);
    send(65541+limit);
    assert(out.size() == count + limit + 1);
    if (!music) {
        send(65551); // no more packets after a missing 65550
        q.drain(t+44ms, emit);
        assert(out.back() == 65549);
        q.drain(t+45ms, emit);
        assert(out.back() == 65551);
        send(65550);
        assert(out.back() == 65551);
    }
}

static Block tone(int period) {
    Block b(2048);
    for (int i = 0; i < 1024; ++i) {
        b[2*i] = int16_t(15000 * std::sin(6.283185307179586 * i / period));
        b[2*i+1] = -b[2*i];
    }
    return b;
}

static void testTimeline() {
    MusicBuffer m;
    auto a = tone(216), b = a;
    uint32_t ts = 0xfffffc00;
    m.process(a, nullptr, ts, 1024, 48000, 0);
    auto good = m.process(b, &a, ts += 1024, 1024, 48000, 0);
    assert(!good.extended && !good.missing && b == a);
    auto gap = m.process(b, &a, ts += 3072, 1024, 48000, 0);
    assert(gap.missing == 2 && !gap.extended);
    assert(a.back() == 0 && b[0] == 0 && b[1] == 0);
    const auto reference = tone(216);
    unsigned sum = 0;
    for (int i = 0; i < 300; ++i) {
        auto block = tone(216);
        auto r = m.process(block, nullptr, ts += 1024, 1024, 48000, 0);
        assert(!r.missing && block.size() == 2*(1024+r.extended));
        sum += r.extended;
        assert(sum <= 2048);
        if (r.extended) {
            // The matched stretch must preserve waveform, pitch and stereo phase,
            // including the case where the delay is shorter than the overlap.
            assert(r.extended == 216);
            for (size_t j = 0; j < block.size(); ++j)
                assert(std::abs(int(block[j]) - int(reference[j%(216*2)])) <= 1);
        }
    }
    assert(sum > 1856);
    for (auto n : {44100u, 48000u}) {
        m.reset();
        unsigned expanded = 0;
        for (int i = 0; i < 200; ++i) {
            auto block = tone(380);
            auto r = m.process(block, nullptr, ts += i==1 ? 3072 : 1024, 1024, n, 0);
            if (r.extended) {
                assert(r.extended == 380);
                for (int j=0; j<1404; ++j)
                    assert(std::abs(block[2*j] - 15000*std::sin(6.283185307179586*j/380)) <= 2);
            }
            expanded += r.extended;
        }
        assert(expanded <= 2048*48000/n && expanded >= 1900);
    }
}

static void testLimits() {
    MusicBuffer m;
    uint32_t ts = 0;
    auto b = tone(220);
    m.process(b, nullptr, ts, 1024, 48000, 0);
    for (auto jump : {0u, 1u, 0x7fffffffu, 34u*1024, 0xfffffc00u}) {
        auto r = m.process(b, nullptr, ts += jump, 1024, 48000, 0);
        assert(!r.missing && !r.extended && b == tone(220));
    }
    m.underrun();
    std::mt19937 rng(42);
    for (int i = 0; i < 120; ++i) {
        Block noise(2048);
        if (i%2) for (auto& x: noise) x = int16_t(rng());
        const auto copy = noise;
        auto r = m.process(noise, nullptr, ts += 1024, 1024, 48000, 0);
        assert(noise == copy && !r.extended);
    }
    for (int i = 0; i < 50; ++i) {
        auto r = m.process(b, nullptr, ts += 1024, 1024, 48000, 32000);
        assert(!r.extended);
    }
    m.reset();
    for (int i = 0; i < 50; ++i) {
        auto r = m.process(b, nullptr, ts += 1024, 1024, 48000, 0);
        assert(!r.missing && !r.extended);
    }
}

static void resendTimeline() {
    using core::airplay::ResendTracker;
    auto t = AudioReorder::Clock::time_point{};
    unsigned asked=0;
    ResendTracker requests([&](const uint8_t* p,size_t n) {
        assert(n==8 && p[1]==0xd5 && p[4]==0xff && p[5]==0xff && p[7]==1);
        ++asked; return true;
    });
    AudioReorder queue(true,&requests);
    std::vector<uint32_t> out;
    auto emit=[&](const uint8_t*,size_t,uint32_t s,uint64_t){out.push_back(s);};
    auto send=[&](unsigned seq) {
        uint8_t v=0;
        queue.push(&v,1,seq,uint16_t(seq),t,emit);
    };
    send(65534); send(65536); send(65537);
    assert(asked==1 && queue.requested(65535));
    t+=65ms; requests.tick(65);
    assert(asked==2 && out.size()==1);
    for (int i=66; i<=139; ++i) {
        t+=1ms;
        queue.drain(t,emit);
        requests.tick(i);
        assert(asked==2 && queue.requested(65535) && out.size()==1);
    }
    send(65535); send(65535);
    assert((out==std::vector<uint32_t>{65534,65535,65536,65537}));
    assert(!requests.any() && requests.stats().recovered==1);
    ResendTracker lost(nullptr);
    AudioReorder fail(true,&lost);
    uint8_t b=0;
    fail.push(&b,1,50,50,t,emit);
    fail.push(&b,1,52,52,t,emit);
    fail.drain(t+139ms,emit); assert(out.back()==50);
    fail.drain(t+140ms,emit); assert(out.back()==52 && !lost.any());
    assert(!fail.requested(51));
    assert(MusicBuffer::refillMs(128)==140 && MusicBuffer::refillMs(192)==100 &&
           MusicBuffer::refillMs(340)==MusicBuffer::restartMs);
}

int main() {
    resendTimeline();
    assert(!MusicBuffer::burst(8 * 1024));
    assert(MusicBuffer::burst(18 * 1024));
    assert(!MusicBuffer::burst(36 * 1024));
    reorder(true);
    reorder(false);
    testTimeline();
    testLimits();
    std::puts("OK: burst tail, ordering, wraps, discontinuities, stereo overlap, quiet and noisy blocks");
}
