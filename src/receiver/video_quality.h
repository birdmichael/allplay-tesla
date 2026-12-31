#pragma once
#include <cstdint>

namespace allplay {
// Independent budgets for optional quality work. Shared RGB888 measures
// conversion through viewer consumption. DRI3 chroma reconstruction measures
// VA sync through notification and always retains RGB888.
class VideoQuality {
    int64_t retryAt = 0;
    int64_t started = -1;
    unsigned debt = 0;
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
        debt = 0;
        retryAt = now + 10000000;
    }
};
} // namespace allplay
