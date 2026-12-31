#pragma once
#include <algorithm>
#include <cstdint>
namespace allplay {
// Rendering policy affects only local presentation. Keep decode, HID, audio
// and the sender's negotiated refresh ceiling independent of visibility.
struct DisplayPolicy {
    int mode = 0;
    bool hidden = false;
    int64_t last = 0, boostUntil = 0, hiddenSince = 0;
    bool released = false;
    unsigned slow = 0;
    int64_t limitedUntil = 0;
    void submitted(int64_t now, int64_t elapsed) {
        if (mode || hidden || now < boostUntil) { slow = 0; return; }
        if (elapsed > 16667) ++slow;
        else if (slow) --slow;
        if (slow >= 6) { limitedUntil = now + 1200000; slow = 0; }
    }
    bool visibility(bool hide, int64_t now) {
        if (hide == hidden) return false;
        hidden = hide;
        hiddenSince = now;
        released = false;
        last = 0;
        return !hide;
    }
    bool releaseDue(int64_t now) {
        if (!hidden || released || now - hiddenSince < 15000000) return false;
        return released = true;
    }
    // Reuse the existing direct-video heartbeat. A layout change also
    // redraws an old frame, but it is latency sensitive like a new frame.
    bool refineStill(int64_t now, bool fresh, bool redraw, bool pressed) const {
        return mode == 1 && !hidden && !fresh && !redraw && !pressed &&
               now >= boostUntil && last && now - last >= 2000000;
    }
    bool defer(int64_t now, bool pressed, bool redraw) const {
        if (redraw || !last) return false;
        if (hidden) return true;
        return (mode == 2 || (mode == 0 && now < limitedUntil)) && !pressed &&
               now >= boostUntil && now - last < 31000;
    }
};
struct RetryDri {
    int64_t due = 0;
    unsigned attempts = 0;
    void backoff(int64_t now) {
        if (attempts < 3) due = now + (15000000LL << attempts++);
    }
    bool ready(int64_t now) {
        if (!due || now < due) return false;
        due = 0;
        return true;
    }
};
struct AudioMix {
    int mode = 0, media = 100, prompt = 100;
    int gain(bool alternate, bool music, bool speaking) const {
        if (mode == 3) return 0;
        if (alternate) return mode == 2 ? 0 : prompt;
        if (!music) return 100; // main voice PCM includes calls
        if (mode == 1) return 0;
        return mode == 4 && speaking ? media / 4 : media;
    }
};
}
