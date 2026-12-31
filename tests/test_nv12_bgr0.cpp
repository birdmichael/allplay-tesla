#include "nv12_bgr0.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

// Independent floating-point reference, including nominal and extended ranges.
int main() {
    std::mt19937 random(3950);
    for (bool hd : {false, true}) for (bool full : {false, true}) {
        const double kr = hd ? .2126 : .299, kb = hd ? .0722 : .114, kg = 1 - kr - kb;
        const auto byte = [](double component) {
            return std::clamp(int(std::lround(component)), 0, 255);
        };
        for (int w : {1, 7, 8, 9, 15, 17, 1180, 1920}) {
            const int h = 65, ys = w + 3, uvs = w + 5, stride = 4 * w + 7;
            std::vector<uint8_t> y(ys*h), uv(uvs*((h+1)/2)), image(stride*h, 0xa7);
            for (auto& v : y) v = random();
            for (auto& v : uv) v = random();
            nv12ToBgr0(image.data(), stride, y.data(), ys, uv.data(), uvs, w, h, hd, full);
            for (int row = 0; row < h; ++row) {
                const auto* line = image.data() + row * stride;
                for (int x = 0; x < w; ++x) {
                    const auto* c = uv.data() + (row/2)*uvs + (x & ~1);
                    double l = (y[row*ys+x] - (full ? 0 : 16)) * (full ? 1. : 255./219);
                    double u = (int(c[0]) - 128) * (full ? 1. : 255./224);
                    double v = (int(c[1]) - 128) * (full ? 1. : 255./224);
                    double blue = l + 2*(1-kb)*u, red = l + 2*(1-kr)*v;
                    double green = (l - kr*red - kb*blue) / kg;
                    const auto* p = line + x*4;
                    assert(std::abs(p[0] - byte(blue)) <= 1);
                    assert(std::abs(p[1] - byte(green)) <= 1);
                    assert(std::abs(p[2] - byte(red)) <= 1);
                    assert(p[3] == 0);
                }
                for (int j = w*4; j < stride; ++j) assert(line[j] == 0xa7);
            }
        }
    }
    std::puts("PASS BT.601/709 limited and full range, odd rows, stride and tails");
}
