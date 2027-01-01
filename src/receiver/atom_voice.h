#pragma once
#include <cstdint>
#include <cstddef>
#include <memory>

namespace allplay {
// Only active during a 48 kHz microphone request. Speaker samples are kept
// in memory on the current call, never persisted or shared between sessions.
class AtomVoice {
    struct State;
    std::unique_ptr<State> state;
public:
    AtomVoice();
    ~AtomVoice();
    static void played(const int16_t *stereo, size_t frames);
    bool clean(int16_t *mono, size_t samples);
};
}
