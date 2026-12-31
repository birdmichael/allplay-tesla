#include "nv12_rgb565.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

void allplay_nv12_to_rgb565(uint8_t* dst, int dstStride,
                           const uint8_t* ySrc, int yStride,
                           const uint8_t* uvSrc, int uvStride, int w, int h) {
    // 16x16 per-channel ordered dithering tables recovered from the vehicle binary
    // (carplay-allplay SHA-256 f19e15d7..., .rodata dR/dG/dB).
    alignas(16) static constexpr int16_t dR[16][16] = {
        {136,  16,  50, 110, 175,  11, 193,  69, 232, 154,  97, 168, 254,  20, 224, 194},
        { 76, 237, 152, 214, 250,  91, 159, 107, 184,   2,  61, 204, 118,  87, 166,  34},
        {102, 177,  66, 126,  19,  58, 227,  24, 123, 245, 139,  39, 185,  54, 128, 206},
        {230,   3, 197,  42, 169, 140, 203,  46,  83, 195, 101, 220,   7, 240, 155,  26},
        {143, 117,  85, 223, 104, 242,  95, 179, 156,  28,  72, 150, 114,  79, 213,  62},
        { 40, 251, 158, 187,  29,  71,   6, 131, 235, 209,  51, 249, 178,  18,  99, 173},
        {202,  77,  10,  57, 135, 165, 217,  60, 111,  13, 167, 124,  35, 196, 236, 132},
        { 21, 219, 109, 231, 198, 119, 255,  38, 192, 141,  88, 226,  68, 147,  86,  53},
        {120, 171, 149,  89,  47,  17,  98,  81, 174, 241,  27, 106, 215,   0, 161, 190},
        {238,  63,  33, 244, 180, 145, 210, 160,   4,  65, 201,  48, 134, 253,  41, 100},
        {  8, 216, 130,  14,  75, 225,  55, 127, 229, 115, 153, 183,  82, 172, 207,  74},
        {181, 157,  92, 200, 164, 105,  23, 188,  37,  90, 246,  12, 122,  22, 112, 138},
        {228,  52, 113, 252,  43, 137, 239,  70, 208, 142,  56, 221, 199,  64, 243,  36},
        { 84,  25, 189,  67,   1, 182,  93, 162,   9, 176, 103,  31, 163,  94, 151, 212},
        {125, 170, 148, 233, 121, 222,  49, 116, 248,  80, 191, 129, 234,  45, 186,   5},
        {247,  96, 205,  32,  78, 144, 211,  30, 133,  44, 218,  15,  73, 146, 108,  59},
    };
    alignas(16) static constexpr int16_t dG[16][16] = {
        { 68, 202,  82, 221,  57, 235, 159,  26, 116, 168, 205,  47, 222,  59,  14, 144},
        {242, 129,  34, 153,  98, 191, 134, 208,  92,   3, 127,  29, 102, 174, 119, 215},
        {  9,  54, 177, 248,  21,  73,  39, 171, 249,  69, 189, 151, 255, 197,  37,  95},
        {160, 230, 106, 139, 207, 123, 227,  15, 146, 109, 224,  86,  17,  65, 132, 184},
        { 32, 198,  85,   8,  49, 186, 103,  58, 194,  30,  52, 167, 211, 142, 232,  76},
        {113, 148,  63, 219, 165,  75, 154, 241,  83, 137, 238, 115,  42, 101,   1, 206},
        {239,  22, 178, 118, 251,  27, 209,   6, 175, 216,  11,  74, 183, 247, 156,  53},
        {130,  96, 228,  41,  90, 140, 111,  45, 122,  94, 163, 203, 125,  28,  91, 172},
        { 43, 190,   5, 161, 199,  62, 233, 196,  66, 252,  35,  60, 152, 225,  70, 212},
        {253, 145,  72, 218, 131,  12, 180, 149,  24, 135, 223, 104,   7, 193, 112,  16},
        { 84, 121,  50, 105, 246,  36,  78, 100, 210, 173,  80, 187, 245,  46, 136, 164},
        {201, 236, 176,  25, 188, 155, 117, 243,   0,  51, 120,  20, 143,  97, 231,  31},
        { 61,  10, 150,  87, 226,  55, 204, 166,  71, 234, 157, 213,  64, 170,  77, 185},
        {133,  99, 214,  67, 124,  18,  93,  33, 128, 192,  89,  38, 240, 126,   2, 220},
        {158, 250,  40, 195, 141, 254, 181, 217, 147,  13, 107, 179,  23, 200, 110,  44},
        {182,  19, 114, 169,   4, 108,  48,  79, 229,  56, 244, 138,  81, 162, 237,  88},
    };
    alignas(16) static constexpr int16_t dB[16][16] = {
        { 79, 235, 117, 226,  93, 188,  62, 249,  43,  18, 134, 200, 177, 239, 122, 204},
        {186, 140,   8, 157,  26, 208, 105, 159, 180, 233,  70,  34, 114,  49,  17,  96},
        { 59,  39, 251, 174,  55, 237, 138,  11,  85, 111, 150, 211,  87, 230, 170, 220},
        {109, 213,  81, 100, 127,  73,  40, 197, 218,  53, 253,   7, 189, 129,  29, 145},
        {  1, 131, 199,  20, 184, 223, 162, 118,  28, 136, 169,  99,  61, 158,  76, 247},
        {179, 160,  51, 229, 144,   5,  89, 245, 191,  78,  23, 203, 242,  44, 195,  92},
        { 63, 240,  33, 113,  68, 207,  47, 143,  64, 231, 121, 147,  13, 116, 224,  25},
        {209, 123,  86, 173, 255, 103, 181,  15, 108, 172,  46, 219,  84, 176, 139, 104},
        { 16, 149, 194,   9, 135,  31, 161, 238, 210,  30,  97, 187,  58, 234,  35, 167},
        { 52, 216,  75, 228,  56, 201,  77, 126,  57, 151, 252, 132,   6, 156,  72, 250},
        {185, 106,  37, 120, 153,  94, 221,   0, 183,  74,  21, 205, 115, 196,  95, 128},
        {  2, 142, 246, 178,  19, 236,  42, 141, 101, 217, 166,  88,  45, 241,  22, 225},
        { 60, 168,  90,  66, 198, 164, 119, 193, 244,  38, 124, 227,  65, 175, 152,  83},
        {212,  32, 232,  10, 107,  50,  82,  24,  67, 154,  12, 190, 137,  27, 110, 192},
        {130, 102, 155, 206, 133, 243, 215, 171, 202, 112,  54, 248,  98, 214,  41, 254},
        { 14,  48, 182,  71,  36, 146,   4, 125,  91, 222, 165,  80,   3, 148,  69, 163},
    };
#if defined(__SSE2__)
    const __m128i zero = _mm_setzero_si128();
    const __m128i c16 = _mm_set1_epi16(16);
    const __m128i c128 = _mm_set1_epi16(128);
    const __m128i cy = _mm_set1_epi16(75);
    const __m128i crv = _mm_set1_epi16(102);
    const __m128i cgu = _mm_set1_epi16(25);
    const __m128i cgv = _mm_set1_epi16(52);
    const __m128i rnd = _mm_set1_epi16(32);
    const __m128i cbu = _mm_set1_epi16(129);
    const __m128i maxv = _mm_set1_epi16(255);
    const __m128i max5 = _mm_set1_epi16(31);
    const __m128i max6 = _mm_set1_epi16(63);
#endif
    for (int row = 0; row + 1 < h; row += 2) {
        const uint8_t* y0 = ySrc + row * yStride;
        const uint8_t* y1 = y0 + yStride;
        const uint8_t* uv = uvSrc + (row / 2) * uvStride;
        uint8_t* d0 = dst + row * dstStride;
        uint8_t* d1 = d0 + dstStride;
        int x = 0;
#if defined(__SSE2__)
        const int ry0 = row & 15;
        const int ry1 = (row + 1) & 15;
        for (; x + 8 <= w; x += 8) {
            const int rx = x & 15;
            __m128i uv8 = _mm_unpacklo_epi8(
                _mm_loadl_epi64(reinterpret_cast<const __m128i*>(uv + x)), zero);
            __m128i u = _mm_shufflehi_epi16(
                _mm_shufflelo_epi16(uv8, _MM_SHUFFLE(2, 2, 0, 0)), _MM_SHUFFLE(2, 2, 0, 0));
            __m128i v = _mm_shufflehi_epi16(
                _mm_shufflelo_epi16(uv8, _MM_SHUFFLE(3, 3, 1, 1)), _MM_SHUFFLE(3, 3, 1, 1));
            __m128i du = _mm_sub_epi16(u, c128);
            __m128i dv = _mm_sub_epi16(v, c128);
            // Both luma rows use the same chroma. With the rounding bias
            // folded in, all three chroma terms fit in signed 16 bits.
            const __m128i red = _mm_add_epi16(rnd, _mm_mullo_epi16(crv, dv));
            const __m128i green = _mm_sub_epi16(_mm_sub_epi16(rnd, _mm_mullo_epi16(cgu, du)),
                                                _mm_mullo_epi16(cgv, dv));
            const __m128i blue = _mm_add_epi16(rnd, _mm_mullo_epi16(cbu, du));
            auto convert = [&](const uint8_t* yp, uint8_t* dp, int ry) {
                __m128i Y = _mm_sub_epi16(
                    _mm_unpacklo_epi8(_mm_loadl_epi64(
                        reinterpret_cast<const __m128i*>(yp + x)), zero), c16);
                __m128i yy = _mm_mullo_epi16(cy, Y);
                __m128i R = _mm_srai_epi16(_mm_add_epi16(yy, red), 6);
                __m128i G = _mm_srai_epi16(_mm_add_epi16(yy, green), 6);
                // Only blue can exceed 32767. Saturating there gives 511
                // after shifting, still above the 255 clip below.
                __m128i B = _mm_srai_epi16(_mm_adds_epi16(yy, blue), 6);
                R = _mm_min_epi16(_mm_max_epi16(R, zero), maxv);
                G = _mm_min_epi16(_mm_max_epi16(G, zero), maxv);
                B = _mm_min_epi16(_mm_max_epi16(B, zero), maxv);
                __m128i tr = _mm_load_si128(reinterpret_cast<const __m128i*>(&dR[ry][rx]));
                __m128i tg = _mm_load_si128(reinterpret_cast<const __m128i*>(&dG[ry][rx]));
                __m128i tb = _mm_load_si128(reinterpret_cast<const __m128i*>(&dB[ry][rx]));
                __m128i r5 = _mm_min_epi16(
                    _mm_srli_epi16(_mm_add_epi16(_mm_slli_epi16(R, 5), tr), 8), max5);
                __m128i g6 = _mm_min_epi16(
                    _mm_srli_epi16(_mm_add_epi16(_mm_slli_epi16(G, 6), tg), 8), max6);
                __m128i b5 = _mm_min_epi16(
                    _mm_srli_epi16(_mm_add_epi16(_mm_slli_epi16(B, 5), tb), 8), max5);
                __m128i rgb = _mm_or_si128(
                    _mm_or_si128(_mm_slli_epi16(r5, 11), _mm_slli_epi16(g6, 5)),
                    b5);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + x * 2), rgb);
            };
            convert(y0, d0, ry0);
            convert(y1, d1, ry1);
        }
#endif
        for (; x < w; ++x) {
            const int rx = x & 15;
            for (int half = 0; half < 2; ++half) {
                const uint8_t* yp = half ? y1 : y0;
                uint8_t* dp = half ? d1 : d0;
                const int ry = (row + half) & 15;
                int du = uv[(x / 2) * 2] - 128;
                int dv = uv[(x / 2) * 2 + 1] - 128;
                int Y = yp[x] - 16;
                int r = (75 * Y + 102 * dv + 32) >> 6;
                int g = (75 * Y - 25 * du - 52 * dv + 32) >> 6;
                int b = (75 * Y + 129 * du + 32) >> 6;
                r = r < 0 ? 0 : (r > 255 ? 255 : r);
                g = g < 0 ? 0 : (g > 255 ? 255 : g);
                b = b < 0 ? 0 : (b > 255 ? 255 : b);
                int r5 = ((r << 5) + dR[ry][rx]) >> 8;
                int g6 = ((g << 6) + dG[ry][rx]) >> 8;
                int b5 = ((b << 5) + dB[ry][rx]) >> 8;
                if (r5 > 31) r5 = 31;
                if (g6 > 63) g6 = 63;
                if (b5 > 31) b5 = 31;
                uint16_t p = uint16_t((r5 << 11) | (g6 << 5) | b5);
                dp[x * 2] = uint8_t(p);
                dp[x * 2 + 1] = uint8_t(p >> 8);
            }
        }
    }
    if (h & 1) {
        int row = h - 1;
        const int ry = row & 15;
        const uint8_t* yp = ySrc + row * yStride;
        const uint8_t* uv = uvSrc + (row / 2) * uvStride;
        uint8_t* dp = dst + row * dstStride;
        for (int x = 0; x < w; ++x) {
            const int rx = x & 15;
            int du = uv[(x / 2) * 2] - 128;
            int dv = uv[(x / 2) * 2 + 1] - 128;
            int Y = yp[x] - 16;
            int r = (75 * Y + 102 * dv + 32) >> 6;
            int g = (75 * Y - 25 * du - 52 * dv + 32) >> 6;
            int b = (75 * Y + 129 * du + 32) >> 6;
            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);
            int r5 = ((r << 5) + dR[ry][rx]) >> 8;
            int g6 = ((g << 6) + dG[ry][rx]) >> 8;
            int b5 = ((b << 5) + dB[ry][rx]) >> 8;
            if (r5 > 31) r5 = 31;
            if (g6 > 63) g6 = 63;
            if (b5 > 31) b5 = 31;
            uint16_t p = uint16_t((r5 << 11) | (g6 << 5) | b5);
            dp[x * 2] = uint8_t(p);
            dp[x * 2 + 1] = uint8_t(p >> 8);
        }
    }
}
