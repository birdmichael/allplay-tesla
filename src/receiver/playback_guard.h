// Based on MCU2-CarPlay Ultra d9f8662, adapted for AllPlay's DRI3 pump.
#pragma once
#include <cstdint>

namespace allplay {
class PlaybackGuard {
    uint64_t rx=0, tx=0, seen=0, last=0, mark=0, resume=0;
    bool requested=false, running=false;
public:
    enum Action { NoneNeeded, Keyframe, Recover };
    Action step(uint64_t now, uint64_t received, uint64_t submitted, bool visible) {
        if (!visible || !running || submitted!=tx || received<rx || now<resume) {
            rx=mark=received; tx=submitted; last=seen=now;
            requested=false; running=visible;
            return NoneNeeded;
        }
        if (received!=rx) { seen=now; rx=received; }
        if (now-seen>500) {
            last=now; mark=rx; requested=false;
        } else if (!requested && rx>=mark+2 && now-last>=1800) {
            requested=true; mark=rx; last=now;
            return Keyframe;
        } else if (requested && rx>=mark+2 && now-last>=2500) {
            resume=now+30000;
            running=false;
            return Recover;
        }
        return NoneNeeded;
    }
};
}
