#include "nv12_bgr0.h"

#include <algorithm>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

void nv12ToBgr0(uint8_t* dst, int stride, const uint8_t* y, int yStride,
                const uint8_t* uv, int uvStride, int width, int height,
                bool bt709, bool fullRange) {
    // Q13 coefficients. Compute each chroma contribution once per 2x2
    // block, accumulate with luma in 32 bits, then round and clip once.
    struct Matrix { int y, rv, gu, gv, bu; };
    constexpr Matrix matrices[2][2] = {
        {{9539, 13075, -3209, -6660, 16525}, {8192, 11485, -2819, -5850, 14516}},
        {{9539, 14686, -1747, -4366, 17305}, {8192, 12901, -1535, -3835, 15201}}
    };
    const auto m = matrices[bt709][fullRange];
    const int black = fullRange ? 0 : 16;
#if defined(__SSE2__)
    const __m128i zero = _mm_setzero_si128();
    const __m128i center = _mm_set1_epi16(128);
    const __m128i offset = _mm_set1_epi16(black);
    const __m128i one = _mm_set1_epi16(1);
    auto pair = [](int a, int b) {
        return _mm_set1_epi32(int(uint16_t(a) | (uint32_t(uint16_t(b)) << 16)));
    };
    const auto ym = pair(m.y, 4096), rm = pair(0, m.rv);
    const auto gm = pair(m.gu, m.gv), bm = pair(m.bu, 0);
#endif
    for (int row = 0; row < height; row += 2) {
        const auto* chroma = uv + (row / 2) * uvStride;
        const auto* luma = y + row * yStride;
        auto* out = dst + row * stride;
        int x = 0;
#if defined(__SSE2__)
        for (; x + 8 <= width; x += 8) {
            const auto bytes = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(chroma + x));
            const auto uvs = _mm_sub_epi16(_mm_unpacklo_epi8(bytes, zero), center);
            const auto red = _mm_madd_epi16(uvs, rm);
            const auto green = _mm_madd_epi16(uvs, gm);
            const auto blue = _mm_madd_epi16(uvs, bm);
            auto convert = [&](const uint8_t* src, uint8_t* dest) {
                const auto ys = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src + x));
                const auto values = _mm_sub_epi16(_mm_unpacklo_epi8(ys, zero), offset);
                const auto lo = _mm_madd_epi16(_mm_unpacklo_epi16(values, one), ym);
                const auto hi = _mm_madd_epi16(_mm_unpackhi_epi16(values, one), ym);
                auto channel = [&](const __m128i c) {
                    const auto a = _mm_add_epi32(lo, _mm_unpacklo_epi32(c, c));
                    const auto b = _mm_add_epi32(hi, _mm_unpackhi_epi32(c, c));
                    return _mm_packs_epi32(_mm_srai_epi32(a, 13), _mm_srai_epi32(b, 13));
                };
                const auto bg = _mm_packus_epi16(channel(blue), channel(green));
                const auto bgbg = _mm_unpacklo_epi8(bg, _mm_srli_si128(bg, 8));
                const auto r0 = _mm_unpacklo_epi8(_mm_packus_epi16(channel(red), zero), zero);
                auto* p = reinterpret_cast<__m128i*>(dest + x * 4);
                _mm_storeu_si128(p, _mm_unpacklo_epi16(bgbg, r0));
                _mm_storeu_si128(p + 1, _mm_unpackhi_epi16(bgbg, r0));
            };
            convert(luma, out);
            if (row + 1 < height) convert(luma + yStride, out + stride);
        }
#endif
        for (; x < width; ++x) {
            const int u = chroma[x & ~1] - 128, v = chroma[x | 1] - 128;
            for (int dy = 0; dy < 2 && row + dy < height; ++dy) {
                const int yy = m.y * (luma[dy * yStride + x] - black) + 4096;
                auto* p = out + dy * stride + x * 4;
                p[0] = std::clamp((yy + m.bu * u) >> 13, 0, 255);
                p[1] = std::clamp((yy + m.gu * u + m.gv * v) >> 13, 0, 255);
                p[2] = std::clamp((yy + m.rv * v) >> 13, 0, 255);
                p[3] = 0;
            }
        }
    }
}
