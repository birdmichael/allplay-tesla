#pragma once
#include <cstdint>

namespace allplay {
// A 24-bit X11 image takes both slots. Measure conversion through viewer
// consumption, not just the time to write the four-byte notification.
// A slow burst falls back to dithered RGB565 without changing resolution.
class VideoQuality {
    int64_t retryAt = 0;
    int64_t started = -1;
    unsigned debt = 0;
public:
    bool active(int64_t now) const { return started < 0 && now >= retryAt; }
    void begin(int64_t now) { started = now; }
    void finish(int64_t now) {
        if (started < 0) return;
        const auto cost = now - started;
        started = -1;
        // A single scheduling hiccup should not cause repeated format switches.
        if (cost <= 16667) {
            if (debt) --debt;
        } else if (cost > 50000 || ++debt >= 3) {
            defer(now);
        }
    }
    void defer(int64_t now) {
        started = -1;
        debt = 0;
        retryAt = now + 10000000;
    }
};
} // namespace allplay
