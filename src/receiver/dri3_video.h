#pragma once
#include "video_quality.h"

#include <memory>
#include <va/va.h>

struct _XDisplay;
struct AVFrame;

namespace allplay {
// The caller synchronizes the VA decoder. A checked X11 copy orders all
// subsequent viewer reads. The GL fence protects decoder surface reuse.
class Dri3Video {
    struct State;
    std::unique_ptr<State> state;
public:
    Dri3Video();
    ~Dri3Video();
    bool open(_XDisplay* x, VADisplay va, unsigned long root, int w, int h, bool dual = false);
    enum class Result { Presented, Queued, QueuedPair, ImportFailed, FenceFailed, CopyFailed };
    // QueuedPair keeps the previous input as well as this one. Retire the
    // older input before another present. On failure keep both until reset.
    Result present(const AVFrame& frame, unsigned long pixmap, int w, int h,
                   bool linearChroma, bool overlap, VideoDetail detail, bool deferPrevious);
    bool retireOldest();
    bool finish();
};
} // namespace allplay
