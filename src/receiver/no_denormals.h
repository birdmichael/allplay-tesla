#pragma once

#include <xmmintrin.h>

namespace carplay {

// In silence, filters fade towards numbers so close to 0 that this processor calculates them some 20 times slower:
// 10 ms from the microphone took 10-15 ms, and calls lost sound. While one of these exists, such numbers are 0 in
// this thread. WebRTC has the same in itself, but only when built with clang. The sound stays the same.
class NoDenormals {
public:
    NoDenormals() : before_(_mm_getcsr()) { _mm_setcsr(before_ | 0x8040); } // flush to zero, denormals are zero
    ~NoDenormals() { _mm_setcsr(before_); }
    NoDenormals(const NoDenormals&) = delete;
    NoDenormals& operator=(const NoDenormals&) = delete;

private:
    unsigned before_;
};

} // namespace carplay
