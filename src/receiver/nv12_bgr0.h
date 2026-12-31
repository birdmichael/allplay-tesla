#pragma once
#include <cstdint>

// X11 depth 24, packed blue/green/red/padding. Each UV sample covers 2x2 Y.
void nv12ToBgr0(uint8_t* dst, int stride, const uint8_t* y, int yStride,
                const uint8_t* uv, int uvStride, int width, int height,
                bool bt709, bool fullRange);
