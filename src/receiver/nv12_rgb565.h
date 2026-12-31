#pragma once

#include <cstdint>

void allplay_nv12_to_rgb565(uint8_t* dst, int dstStride,
                            const uint8_t* ySrc, int yStride,
                            const uint8_t* uvSrc, int uvStride, int w, int h,
                            bool bt709 = false, bool fullRange = false);
