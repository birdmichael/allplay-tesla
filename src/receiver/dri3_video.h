#pragma once

#include <memory>
#include <va/va.h>

struct _XDisplay;
struct AVFrame;

namespace allplay {
// The caller synchronizes the VA decoder and sends the existing X11 frame
// notification only after the destination pixmap has been updated.
class Dri3Video {
    struct State;
    std::unique_ptr<State> state;
public:
    Dri3Video();
    ~Dri3Video();
    bool open(_XDisplay* x, VADisplay va, unsigned long root, int w, int h, bool dual = false);
    enum class Result { Presented, ImportFailed, FenceFailed, CopyFailed };
    Result present(const AVFrame& frame, unsigned long pixmap, int w, int h, bool linearChroma);
};
} // namespace allplay
