#include "nv12_rgb565.h"

#include <algorithm>
#include <cassert>
#include <random>
#include <vector>

void scalar_nv12_to_rgb565(uint8_t*, int, const uint8_t*, int, const uint8_t*, int, int, int);

int main() {
    std::mt19937 random(3837);
    for (int w : {1, 7, 8, 9, 15, 16, 17, 1180, 1188, 1920}) {
        for (int h : {1, 2, 3, 17, 1020, 1080}) {
            const int ys = w + 9, uvs = (w + 1) / 2 * 2 + 9, ds = w * 2 + 17;
            std::vector<uint8_t> y(h * ys), uv((h + 1) / 2 * uvs);
            std::vector<uint8_t> a(h * ds, 0xa3), b(a);
            for (auto& v : y) v = random();
            for (auto& v : uv) v = random();
            scalar_nv12_to_rgb565(a.data(), ds, y.data(), ys, uv.data(), uvs, w, h);
            allplay_nv12_to_rgb565(b.data(), ds, y.data(), ys, uv.data(), uvs, w, h);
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
            scalar_nv12_to_rgb565(a, 512, y, 256, uv, 256, 256, 2);
            allplay_nv12_to_rgb565(b, 512, y, 256, uv, 256, 256, 2);
            assert(std::equal(a, a + sizeof a, b));
        }
    }
}
