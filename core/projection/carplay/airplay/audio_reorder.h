#pragma once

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
    explicit AudioReorder(bool music) : timed(music) {}

    // Bound the wait by the oldest successor, not the lowest sequence
    // number. A late packet inserted in front must not restart the timer.
    int receiveTimeout(Clock::time_point now, int normal) const {
        if (!timed || pending.empty()) return normal;
        auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline() - now);
        return int(std::clamp<int64_t>(remaining.count(), 0, normal));
    }

    template<class Emit>
    void push(const uint8_t* data, size_t size, uint32_t sample, uint16_t seq,
              Clock::time_point now, Emit&& emit) {
        if (!started) {
            next = seq;
            started = true;
        }
        const auto distance = int16_t(uint16_t(seq - uint16_t(next)));
        if (distance < 0) {
            if (timed) drain(now, emit);
            return;
        }
        if (!distance) {
            emit(data, size, sample);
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
            if (it->first != next && pending.size() <= 8 &&
                (!timed || now < deadline())) break;
            emit(p.bytes.data(), p.bytes.size(), p.sample);
            next = it->first + 1;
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
        return oldest + std::chrono::milliseconds(40);
    }

    const bool timed;
    bool started = false;
    uint64_t next = 0;
    std::map<uint64_t, Packet> pending;
};

} // namespace core::airplay
