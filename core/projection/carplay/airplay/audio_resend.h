// Adapted from MingSpace/allplay-tesla 4a2b80f and DooperJ/MCU2-CarPlay 36484d2.
// ============================================================================
// core/airplay/audio_resend.h - asking the phone again for lost audio packets
// ============================================================================
// AirPlay receivers send RTCP type 85 (0xd5) to the control port the phone
// named in SETUP: 80 d5 00 01 <first seq BE16> <count BE16>. The phone answers
// with type 86 (0xd6): 4 bytes, then the RTP packet as it was first sent, on
// the control or the data port. In calls the phone names no control port.
// After DooperJ/MCU2-CarPlay src/airplay/resend_requests.{h,cpp} (e108011,
// 36484d2), GPL-3.0; that receiver saw 119 of 120 come back, within 134 ms.
//
// Sequence numbers here are the stream's 64-bit extended numbers, so a wrap
// never reorders the table. Run-thread only: no locks.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <utility>

namespace core::airplay {

class ResendTracker {
public:
    using Send = std::function<bool(const uint8_t*, size_t)>;

    static constexpr size_t kMaxPending = 48;
    static constexpr uint64_t kMaxGap = 32;     // a longer jump is an outage or a new timeline
    static constexpr int kMaxTimes = 2;
    static constexpr uint64_t kRetryMs = 65;

    // Stop sending after two requests, but accept either reply through the reorder window.
    static constexpr uint64_t kHoldMs = 140;

    struct Stats {
        uint64_t lost = 0, recovered = 0, late = 0, concealed = 0, gaveUp = 0, notAsked = 0, requests = 0;
        uint64_t slowestMs = 0, sumMs = 0;
    };

    explicit ResendTracker(Send send) : send_(std::move(send)) {}

    static bool isAnswer(const uint8_t* p, size_t n) { return n >= 4 && (p[1] & 0x7f) == 0x56; }
    static std::array<uint8_t, 8> request(uint16_t first, uint16_t count) {
        return {0x80, 0xd5, 0x00, 0x01, uint8_t(first >> 8), uint8_t(first), uint8_t(count >> 8), uint8_t(count)};
    }

    /// Packets [first, first + count) did not arrive in order.
    void missing(uint64_t first, uint64_t count, uint64_t nowMs) {
        stats_.lost += count;
        if (count > kMaxGap || pending_.size() + count > kMaxPending) {
            stats_.notAsked += count;
            return;
        }
        for (uint64_t i = 0; i < count; ++i) pending_[first + i] = {nowMs, nowMs, 1};
        ask(first, count);
    }

    /// A packet came, late or resent. True if it was being asked for.
    bool arrived(uint64_t seq, uint64_t nowMs) {
        const auto it = pending_.find(seq);
        if (it == pending_.end()) return false;
        const uint64_t ms = nowMs - it->second.since;
        ++stats_.recovered;
        stats_.sumMs += ms;
        stats_.slowestMs = std::max(stats_.slowestMs, ms);
        pending_.erase(it);
        return true;
    }

    /// The player concealed everything before `next`: stop asking for it.
    void abandon(uint64_t next) {
        while (!pending_.empty() && pending_.begin()->first < next) {
            ++stats_.concealed;
            pending_.erase(pending_.begin());
        }
    }

    /// A resent packet the player had already concealed.
    void late() { ++stats_.late; }

    /// Ask again for what has not come in kRetryMs; neighbours share a request.
    void tick(uint64_t nowMs) {
        uint64_t first = 0, count = 0;
        const auto flush = [&] {
            if (count) ask(first, count);
            count = 0;
        };
        for (auto it = pending_.begin(); it != pending_.end();) {
            Pending& p = it->second;
            // Reorder uses the exact arrival time. Rounded millisecond ticks
            // must not expire a request just before its playout deadline.
            if (nowMs - p.since > kHoldMs) {
                ++stats_.gaveUp;
                it = pending_.erase(it);
                continue;
            }
            if (p.times >= kMaxTimes || nowMs - p.asked < kRetryMs || nowMs - p.since >= kHoldMs) {
                ++it;
                continue;
            }
            ++p.times;
            p.asked = nowMs;
            if (count && it->first != first + count) flush();
            if (!count++) first = it->first;
            ++it;
        }
        flush();
    }

    bool waiting(uint64_t seq) const { return pending_.count(seq) != 0; }
    bool any() const { return !pending_.empty(); }
    const Stats& stats() const { return stats_; }

private:
    struct Pending {
        uint64_t since = 0, asked = 0;
        int times = 0;
    };
    void ask(uint64_t first, uint64_t count) {
        const auto p = request(uint16_t(first), uint16_t(count));
        ++stats_.requests;
        if (send_) send_(p.data(), p.size());   // a failed send is asked again on the next tick
    }

    Send send_;
    std::map<uint64_t, Pending> pending_;
    Stats stats_;
};

}  // namespace core::airplay
