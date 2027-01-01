#pragma once

// Input-side detection for main AAC only. A quiet intro can be arbitrarily
// long. After yielding, iPhone may keep SETUP open and send empty AAC frames.
// Never infer a resume from a network gap or an ordinary quiet PCM passage.
class MusicOnset {
public:
    enum class Action { prime, play, continueStream };
    Action observe(bool audible, bool emptyAac, bool held) {
        if (!audible) {
            if (held && emptyAac) waiting = true;
            return waiting ? Action::prime : Action::continueStream;
        }
        if (!waiting) return Action::continueStream;
        waiting = false;
        return Action::play;
    }
    void mute() { waiting = false; }
    // Only an explicit repair or a new SETUP may re-arm a held stream
    // without an intervening empty AAC packet.
    void repair() { waiting = true; }
private:
    bool waiting = true;
};
