#include "nv12_rgb565.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

void scalar_nv12_to_rgb565(uint8_t*, int, const uint8_t*, int, const uint8_t*, int, int, int, bool, bool);

// Average a complete dither tile before comparing to a floating-point
// reference. A single, quantized pixel cannot detect systematic tint.
static void colorTiles(bool hd, bool full) {
    uint8_t y[256], uv[128], out[512];
    double worst = 0;
    auto check = [&](int l, int u, int v) {
        std::fill_n(y, 256, l);
        for (int i = 0; i < 128; i += 2) {
            uv[i] = u;
            uv[i+1] = v;
        }
        allplay_nv12_to_rgb565(out, 32, y, 16, uv, 16, 16, 16, hd, full);
        double rgb[3]{};
        for (int i = 0; i < 512; i += 2) {
            const int pixel = out[i] + 256 * out[i+1];
            rgb[0] += (pixel >> 11) * 255./31;
            rgb[1] += ((pixel >> 5) & 63) * 255./63;
            rgb[2] += (pixel & 31) * 255./31;
        }
        const double lum = full ? l : (l-16)*255./219;
        const double du = (u-128)*(full ? 1. : 255./224);
        const double dv = (v-128)*(full ? 1. : 255./224);
        const double ref[] = {lum + (hd ? 1.5748 : 1.402)*dv,
            lum - (hd ? .187324 : .344136)*du - (hd ? .468124 : .714136)*dv,
            lum + (hd ? 1.8556 : 1.772)*du};
        for (int c = 0; c < 3; ++c) {
            const double err = std::abs(rgb[c]/256 - std::clamp(ref[c], 0., 255.));
            if (u == 128 && v == 128) assert(err < .05);
            worst = std::max(worst, err);
        }
    };
    for (int l = 0; l < 256; ++l) check(l, 128, 128);
    for (int l : {0, 16, 32, 64, 128, 200, 235, 255})
        for (int u : {0, 16, 90, 128, 182, 240, 255})
            for (int v : {0, 16, 90, 128, 182, 240, 255}) check(l, u, v);
    std::printf("BT.%d full=%d max tile error %.3f\n", hd ? 709 : 601, full, worst);
    assert(worst < 1.55);
}

static void compare(bool hd, bool full) {
    colorTiles(hd, full);
    std::mt19937 random(3837);
    for (int w : {1, 7, 8, 9, 15, 16, 17, 1180, 1188, 1920}) {
        for (int h : {1, 2, 3, 17, 1020, 1080}) {
            const int ys = w + 9, uvs = (w + 1) / 2 * 2 + 9, ds = w * 2 + 17;
            std::vector<uint8_t> y(h * ys), uv((h + 1) / 2 * uvs);
            std::vector<uint8_t> a(h * ds, 0xa3), b(a);
            for (auto& v : y) v = random();
            for (auto& v : uv) v = random();
            scalar_nv12_to_rgb565(a.data(), ds, y.data(), ys, uv.data(), uvs, w, h, hd, full);
            allplay_nv12_to_rgb565(b.data(), ds, y.data(), ys, uv.data(), uvs, w, h, hd, full);
            assert(a == b); // Includes stride padding and odd tails.
        }
    }
    // Exhaust the full input range, including the blue-channel saturation boundary.
    uint8_t y[512], uv[256], a[1024], b[1024];
    for (int i = 0; i < 512; ++i) y[i] = uint8_t(i);
    for (int u = 0; u < 256; ++u) {
        for (int v = 0; v < 256; ++v) {
            for (int i = 0; i < 256; i += 2) {
                uv[i] = u;
                uv[i+1] = v;
            }
            scalar_nv12_to_rgb565(a, 512, y, 256, uv, 256, 256, 2, hd, full);
            allplay_nv12_to_rgb565(b, 512, y, 256, uv, 256, 256, 2, hd, full);
            assert(std::equal(a, a + sizeof a, b));
        }
    }
}

int main() {
    for (bool hd : {false, true}) for (bool full : {false, true}) compare(hd, full);
}
