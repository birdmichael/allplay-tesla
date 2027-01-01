#pragma once
#include "drive_status.h"
#include "now_playing.h"
#include "iap2/wire.h"
#include <map>
#include <algorithm>
#include <mutex>
#include <string>
#include <atomic>
#include <chrono>

namespace allplay {
// Only the authenticated projection link feeds the card snapshot. No log sink.
class SessionCards {
    using Fields = std::vector<core::iap2::Param>;
    using Clock = std::chrono::steady_clock;
    std::mutex lock;
    DriveCards data{};
    std::vector<uint8_t> image;
    unsigned revision = 0;
    std::map<int,std::string> turns, lanes;
    int turn = -1, lane = -1;
    size_t sourceTag = 0, destinationTag = 0;
    Clock::time_point nav{}, media{};
    static std::string text(const Fields& fields, int id) {
        const auto *p = core::iap2::findParam(fields, id);
        if (!p || p->payload.empty()) return {};
        auto n = p->payload.size();
        if (!p->payload.back()) --n;
        if (n > 512) return {};
        for (size_t i = 0; i < n; ++i)
            if (p->payload[i] < 32 || p->payload[i] == 127) return {};
        return {reinterpret_cast<const char*>(p->payload.data()), n};
    }
    template<size_t N> static void put(char (&dst)[N], const std::string& value) {
        size_t n = std::min(N-1, value.size());
        while (n && n < value.size() && (value[n] & 0xc0) == 0x80) --n;
        std::fill_n(dst, N, 0);
        std::copy_n(value.data(), n, dst);
    }
    void clearNav() {
        turns.clear(); lanes.clear(); turn = lane = -1;
        sourceTag = destinationTag = 0;
        data.next_m = data.remaining_m = data.remaining_s = -1;
        put(data.instruction, {}); put(data.lane, {});
        nav = {};
    }
public:
    std::atomic<bool> enabled{false};
    void reset() {
        std::lock_guard<std::mutex> guard(lock);
        data = {}; media = {}; clearNav();
        image.clear();
        ++revision;
    }
    void navigation(uint16_t id, const Fields& f) {
        if (!enabled) return;
        std::lock_guard<std::mutex> guard(lock);
        auto field = [&](int k, int fallback) {
            auto *p = core::iap2::findParam(f, k);
            if (!p) return fallback;
            if (p->payload.empty() || p->payload.size() > 8) return -1;
            uint64_t x = 0;
            for (auto b : p->payload) x = x*256 + b;
            return x < 100000000 ? int(x) : -1;
        };
        if (id == 0x5201) {
            int state = field(1, -1);
            if (state == 0 || state == 5) { clearNav(); return; }
            // Never retain instructions from a previous map app or destination.
            const auto tag = [&](int k, size_t prior) {
                return core::iap2::findParam(f,k) ? std::hash<std::string>{}(text(f,k)) : prior;
            };
            auto src=tag(19,sourceTag), dst=tag(4,destinationTag);
            if ((sourceTag && src!=sourceTag) || (destinationTag && dst!=destinationTag))
                clearNav();
            if (!nav.time_since_epoch().count() && state != 1) return;
            sourceTag=src;
            destinationTag=dst;
            if (auto p = core::iap2::findParam(f, 13)) {
                int next = p->payload.size() >= 2 ? (p->payload[0]<<8) | p->payload[1] : -1;
                if (next != turn) { data.next_m = -1; lane = -1; }
                turn = next;
            }
            lane = field(16, lane);
            if (!field(18, 1)) lane = -1;
            data.next_m = field(10, data.next_m);
            data.remaining_m = field(7, data.remaining_m);
            data.remaining_s = field(6, data.remaining_s);
            nav = Clock::now();
        } else {
            const int i = field(1, -1);
            if (i < 0 || !nav.time_since_epoch().count()) return;
            auto& items = id == 0x5202 ? turns : lanes;
            if (items.size() >= 128 && !items.count(i)) items.erase(items.begin());
            items[i] = text(f, id == 0x5202 ? 2 : 3);
        }
        put(data.instruction, turns.count(turn) ? turns.at(turn) : "");
        put(data.lane, lanes.count(lane) ? lanes.at(lane) : "");
    }
    void cover(const std::vector<uint8_t>& bytes) {
        if (!enabled || bytes.size()>256*1024) return;
        std::lock_guard<std::mutex> guard(lock);
        image=bytes;
        ++revision;
    }
    bool takeCover(unsigned& seen, std::vector<uint8_t>& bytes) {
        std::lock_guard<std::mutex> guard(lock);
        if (seen==revision) return false;
        bytes.clear();
        bytes.swap(image);
        seen=revision;
        return true;
    }
    void update(const NowPlayingInfo& n) {
        std::lock_guard<std::mutex> guard(lock);
        if (!enabled) return;
        auto now = Clock::now();
        const bool changed = (data.track && n.trackId && data.track != n.trackId) ||
            (data.title[0] && n.title != data.title && !(data.track && data.track == n.trackId));
        if (changed) {
            image.clear();
            ++revision;
            data.elapsed_ms = 0;
        } else if (data.playback==1 && data.duration_ms) {
            data.elapsed_ms = position(now);
        }
        if (n.hasElapsed) data.elapsed_ms = n.elapsedMs;
        data.track = n.trackId;
        data.playback = n.playbackStatus;
        data.duration_ms = n.durationMs;
        put(data.title,n.title);
        put(data.artist,n.artist);
        put(data.album,n.album);
        media = now;
    }
    uint32_t position(Clock::time_point now) const {
        if (!data.duration_ms) return 0;
        auto offset = data.playback == 1 ?
            std::chrono::duration_cast<std::chrono::milliseconds>(now-media).count() : 0;
        return static_cast<uint32_t>(std::min<int64_t>(data.duration_ms,data.elapsed_ms+offset));
    }
    DriveCards read() {
        std::lock_guard<std::mutex> guard(lock);
        if (Clock::now()-nav > std::chrono::seconds(15)) clearNav();
        if (data.title[0] && Clock::now()-media > std::chrono::milliseconds(300000LL + data.duration_ms)) {
            image.clear();
            ++revision;
            put(data.title, {}); put(data.artist, {}); put(data.album, {});
            data.track = data.elapsed_ms = data.duration_ms = data.playback = 0;
        }
        DriveCards result = data;
        result.elapsed_ms = position(Clock::now());
        return enabled ? result : DriveCards{};
    }
};
inline SessionCards sessionCards;
}
