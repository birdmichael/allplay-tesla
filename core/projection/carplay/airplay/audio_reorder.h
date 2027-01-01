#pragma once

#include "audio_resend.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <vector>

namespace core::airplay {

// Single RTP thread. A batch can end with fewer than nine successors
// behind a lost packet. Do not hold them until the next 384 ms batch.
class AudioReorder {
public:
    using Clock = std::chrono::steady_clock;
    explicit AudioReorder(bool music, ResendTracker *r=nullptr) : music_(music), requests(music ? r : nullptr) {}
    bool requested(uint16_t seq) const {
        if (!started || !requests) return false;
        const int16_t delta = int16_t(uint16_t(seq - uint16_t(next)));
        return delta >= 0 && requests->waiting(next+delta);
    }

    // Bound the wait by the oldest successor, not the lowest sequence
    // number. A late packet inserted in front must not restart the timer.
    int receiveTimeout(Clock::time_point now, int normal) const {
        if (pending.empty()) return normal;
        auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline() - now);
        return int(std::clamp<int64_t>(remaining.count(), 0, normal));
    }

    template<class Emit>
    void push(const uint8_t* data, size_t size, uint32_t sample, uint16_t seq,
              Clock::time_point now, Emit&& emit) {
        if (!started) {
            next = high = (uint64_t(1)<<32) + seq;
            started = true;
        }
        const auto distance = int16_t(uint16_t(seq - uint16_t(next)));
        if (distance < 0) {
            drain(now, emit);
            return;
        }
        const auto serial = next + distance;
        if (requests) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
            if (serial > high) requests->missing(high, serial-high, ms);
            if (serial < high) requests->arrived(serial, ms);
        }
        high=std::max(high, serial+1);
        if (!distance) {
            emit(data, size, sample, 0);
            ++next;
        } else {
            pending.try_emplace(next + distance, data, size, sample, now);
        }
        drain(now, emit);
    }

    template<class Emit>
    void drain(Clock::time_point now, Emit&& emit) {
        while (!pending.empty()) {
            auto it = pending.begin();
            auto& p = it->second;
            const bool recovering = requests && requests->waiting(next);
            // Keep the original 8 slots for short (5 ms) PCM prompts. The
            // time limit below handles long frames and the end of speech.
            const size_t limit = recovering ? ResendTracker::kMaxGap : 8u;
            if (it->first != next && pending.size() <= limit && now < deadline()) break;
            emit(p.bytes.data(), p.bytes.size(), p.sample, it->first - next);
            next = it->first + 1;
            if (requests) requests->abandon(next);
            pending.erase(it);
        }
    }

private:
    struct Packet {
        std::vector<uint8_t> bytes;
        uint32_t sample;
        Clock::time_point arrival;
        Packet(const uint8_t* p, size_t n, uint32_t stamp, Clock::time_point time)
            : bytes(p, p + n), sample(stamp), arrival(time) {}
    };
    Clock::time_point deadline() const {
        auto oldest = pending.begin()->second.arrival;
        for (const auto& entry : pending) oldest = std::min(oldest, entry.second.arrival);
        // Interactive timeout from MingSpace/allplay-tesla 4a2b80f.
        const auto hold = requests && requests->waiting(next) ? ResendTracker::kHoldMs : (music_ ? 40 : 45);
        return oldest + std::chrono::milliseconds(hold);
    }

    const bool music_;
    bool started = false;
    ResendTracker *requests;
    uint64_t next = 0, high = 0;
    std::map<uint64_t, Packet> pending;
};

} // namespace core::airplay
