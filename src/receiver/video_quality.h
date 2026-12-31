#pragma once
#include <cstdint>

namespace allplay {
enum class VideoDetail { Normal, Edge, Still };

// The extra luma fetch fits slower phone cadences. Require both the source
// and the local clock to agree so a delayed or skipped frame cannot opt
// a 60 Hz stream into a heavier shader.
class DetailBudget {
    int64_t lastPts = -1, lastStart = -1, resume = 0;
    unsigned steady = 0;
public:
    bool motion(int64_t pts, int64_t start) {
        const auto spaced = [](int64_t prev, int64_t now) {
            return prev >= 0 && now >= prev && now-prev >= 25000 && now-prev <= 100000;
        };
        if (!spaced(lastPts, pts) || !spaced(lastStart, start)) steady = 0;
        else if (steady < 3) ++steady;
        lastPts = pts;
        lastStart = start;
        return steady == 3 && start >= resume;
    }
    void measured(int64_t start, int64_t end) {
        if (end-start > 16667) {
            steady = 0;
            resume = end + 1000000;
        }
    }
};

// Independent budgets for optional quality work. Shared RGB888 measures
// conversion through viewer consumption. DRI3 chroma reconstruction measures
// VA sync through notification and always retains RGB888.
class VideoQuality {
    int64_t retryAt = 0;
    int64_t started = -1;
    unsigned debt = 0, fast = 0;
public:
    bool active(int64_t now) const { return started < 0 && now >= retryAt; }
    void begin(int64_t now) { started = now; }
    void finish(int64_t now, int64_t spikeUs = 50000) {
        if (started < 0) return;
        const auto cost = now - started;
        started = -1;
        // A single scheduling hiccup should not cause repeated format switches.
        if (cost <= 16667) {
            if (debt) --debt;
        } else if (cost > spikeUs || ++debt >= 3) {
            defer(now);
        }
    }
    void defer(int64_t now) {
        started = -1;
        debt = fast = 0;
        retryAt = now + 10000000;
    }
    // Only the DRI3 filter can probe early. Its fallback still has the
    // same pixel format and buffer ownership. Require sustained headroom
    // and at least one second between attempts, even on very fast hardware.
    void unfiltered(int64_t start, int64_t end) {
        if (start >= retryAt || started >= 0) return;
        if (end < start || end - start > 12000) fast = 0;
        else if (fast < 12) ++fast;
        if (fast == 12 && end >= retryAt - 9000000) retryAt = end;
    }
};
} // namespace allplay
