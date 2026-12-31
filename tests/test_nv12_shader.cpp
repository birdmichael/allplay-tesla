// Run the production ES3 shader on Mesa without a window, VA driver or phone.
#include "nv12_shader.h"
#include "nv12_bgr0.h"
#include <EGL/egl.h>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

// Independent 4:2:0 reference, with positions in luma pixels measured from
// the top-left pixel center. Interpolate before applying the color matrix.
struct Siting { AVChromaLocation location; double x, y; };
static double sample(const uint8_t* uv, int stride, int width, int height,
                     int x, int y, Siting site, int component) {
    const double u = std::clamp((x-site.x)/2, 0., double((width-1)/2));
    const double v = std::clamp((y-site.y)/2, 0., double((height-1)/2));
    auto row = [&](int r) {
        auto p = uv + r * stride + component;
        return p[int(u)*2] + (u-int(u)) * (p[int(std::ceil(u))*2] - p[int(u)*2]);
    };
    return row(int(v)) + (v-int(v)) * (row(int(std::ceil(v))) - row(int(v)));
}

int main(int argc, char** argv) {
    const bool wide = argc == 2 && !std::strcmp(argv[1], "--full-hd");
    assert(argc == 1 || wide);
    auto display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    assert(display && eglInitialize(display, nullptr, nullptr));
    assert(eglBindAPI(EGL_OPENGL_ES_API));
    EGLConfig config{};
    EGLint count = 0;
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    assert(eglChooseConfig(display, attrs, &config, 1, &count) && count == 1);
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    auto ctx = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
    assert(ctx && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    allplay::Nv12Shader shader;
    assert(shader.load() && shader.setup());
    std::printf("Renderer %s\n", shader.renderer());
    const int w = wide ? 1920 : 256, h = wide ? 1080 : 64;
    std::vector<uint8_t> y(w*h), uv(w*h/2), rgba(4*w*h), bgr(4*w*h);
    std::mt19937 random(3950);
    for (auto& l : y) l = random();
    for (auto& c : uv) c = random();
    for (int x = 0; x < w; ++x) {
        y[x] = x;
        y[w+x] = (x & 1) ? 235 : 16;
        uv[x] = 128;
    }
    GLuint target = 0, planes[2]{};
    assert(shader.texture(target, [&] {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    }) && shader.target(target));
    assert(shader.texture(planes[0], [&] {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, y.data());
    }));
    assert(shader.texture(planes[1], [&] {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, w/2, h/2, 0, GL_RG, GL_UNSIGNED_BYTE, uv.data());
    }, true));
    for (bool hd : {false, true}) for (bool full : {false, true}) for (bool split : {true, false}) {
        const int width = split ? (wide ? 1180 : w-17) : w;
        const int height = split ? (wide ? 1020 : h-7) : h;
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        auto fence = shader.draw(planes, width, height, hd, full);
        assert(fence && shader.poll(fence));
        if (fence) assert(shader.complete(fence, 2000000000));
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        assert(glGetError() == GL_NO_ERROR);
        nv12ToBgr0(bgr.data(), 4*w, y.data(), w, uv.data(), w, w, h, hd, full);
        for (int row = 0; row < h; ++row) for (int x = 0; x < w; ++x) {
            const int offset = 4 * (row*w + x);
            if (row >= height || x >= width) {
                assert(rgba[offset+3] == 0);
                continue;
            }
            assert(rgba[offset+3] == 255);
            for (int c = 0; c < 3; ++c)
                assert(std::abs(rgba[offset+c] - bgr[offset+2-c]) <= 1);
            if (!row && x > 16 && x <= 235) assert(rgba[offset] > rgba[offset-4]);
        }
    }
    const Siting sites[] = {
        {AVCHROMA_LOC_LEFT, 0, .5}, {AVCHROMA_LOC_CENTER, .5, .5},
        {AVCHROMA_LOC_TOPLEFT, 0, 0}, {AVCHROMA_LOC_TOP, .5, 0},
        {AVCHROMA_LOC_BOTTOMLEFT, 0, 1}, {AVCHROMA_LOC_BOTTOM, .5, 1}
    };
    for (auto site : sites) for (bool hd : {false, true}) for (bool full : {false, true}) {
        // Include even crops where the last visible row/column could leak
        // the hidden phone margins, as well as odd crops and uncropped frames.
        for (int crop : {0, 8, 9}) {
            if (wide && crop == 9) continue;
            const int width = wide && crop ? 1180 : w-crop;
            const int height = wide && crop ? 1020 : h-crop;
            glClear(GL_COLOR_BUFFER_BIT);
            auto fence = shader.draw(planes, width, height, hd, full, site.location);
            assert(shader.complete(fence, 2000000000));
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            assert(glGetError() == GL_NO_ERROR);
            for (int row = 0; row < h; ++row) for (int x = 0; x < w; ++x) {
                const int i = row*w+x;
                if (row >= height || x >= width) {
                    assert(rgba[4*i+3] == 0);
                    continue;
                }
                const double luma = full ? y[i] : (y[i]-16) * 255./219;
                const double scale = full ? 1. : 255./224;
                const double u = (sample(uv.data(), w, width, height, x, row, site, 0) - 128) * scale;
                const double v = (sample(uv.data(), w, width, height, x, row, site, 1) - 128) * scale;
                const double rgb[] = {luma + (hd ? 1.5748 : 1.402)*v,
                                      luma - (hd ? .187324 : .344136)*u - (hd ? .468124 : .714136)*v,
                                      luma + (hd ? 1.8556 : 1.772)*u};
                for (int c = 0; c < 3; ++c) {
                    const int expected = std::clamp(int(std::round(rgb[c])), 0, 255);
                    // RG8 hardware filtering may round both interpolation axes.
                    assert(std::abs(int(rgba[4*i+c])-expected) <= 3);
                }
            }
        }
    }
    // A neutral grayscale ramp and single-pixel contrast must survive
    // unchanged. A linear UV ramp should lose the old two-pixel staircase.
    for (int row = 0; row < h/2; ++row) for (int x = 0; x < w; x += 2) {
        uv[row*w+x] = row < 2 ? 128 : 64 + 2*(x % 64);
        uv[row*w+x+1] = 128;
    }
    std::fill(y.begin()+2*w, y.end(), 128);
    glBindTexture(GL_TEXTURE_2D, planes[1]);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w/2, h/2, GL_RG, GL_UNSIGNED_BYTE, uv.data());
    glBindTexture(GL_TEXTURE_2D, planes[0]);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_UNSIGNED_BYTE, y.data());
    for (auto site : {AVCHROMA_LOC_LEFT, AVCHROMA_LOC_UNSPECIFIED}) {
        assert(shader.complete(shader.draw(planes, w, h, true, true, site), 2000000000));
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        for (int x = 0; x < 2*w; ++x)
            for (int c = 0; c < 3; ++c) assert(rgba[4*x+c] == y[x]);
        int error = 0;
        for (int x = 0; x < 63; ++x) {
            const int expected = std::lround(128 + 1.8556 * (2*x - 64));
            error += std::abs(int(rgba[4*(8*w+x)+2]) - expected);
        }
        std::printf("UV ramp %s blue MAE=%.3f\n",
                    site == AVCHROMA_LOC_LEFT ? "linear" : "nearest", error / 63.);
        if (site == AVCHROMA_LOC_LEFT) assert(error <= 1);
        else assert(error >= 90);
    }
    // The blue stripe starts inside a chroma pair and ends at a pair
    // boundary. Its known full-resolution color tests both edge phases.
    std::fill(uv.begin(), uv.end(), 128);
    std::fill(y.begin(), y.end(), 80);
    for (int row = 0; row < h; ++row) {
        for (int x = 31; x < 64; ++x) y[row*w+x] = 165;
        for (int x = 0; x < 96; x += 2)
            uv[row/2*w+x] = x >= 32 && x < 64 ? 158 : 98;
        // Antialiased stroke beside an unmodified single-pixel line.
        const uint8_t stroke[] = {40,40,80,198,232,232,198,80,40,40};
        std::copy_n(stroke, 10, y.begin()+row*w+112);
        y[row*w+140] = 235;
    }
    auto upload = [&] {
        glBindTexture(GL_TEXTURE_2D, planes[0]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_UNSIGNED_BYTE, y.data());
        glBindTexture(GL_TEXTURE_2D, planes[1]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w/2, h/2, GL_RG, GL_UNSIGNED_BYTE, uv.data());
    };
    auto paint = [&](int mode, int width, int height) {
        glClear(GL_COLOR_BUFFER_BIT);
        const auto fence = shader.draw(planes, width, height, true, true,
                                       AVCHROMA_LOC_LEFT, allplay::VideoDetail(mode));
        assert(shader.complete(fence, 2000000000));
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        assert(glGetError() == GL_NO_ERROR);
    };
    upload();
    int error[3]{};
    std::vector<uint8_t> moving;
    for (int mode : {0,1,2}) {
        paint(mode,w,h);
        if (mode == 1) moving = rgba;
        auto blue = [&](int x) { return int(rgba[4*(w*8+x)+2]); };
        const int bg = std::lround(80 - 30*1.8556);
        const int fg = std::lround(165 + 30*1.8556);
        error[mode] = std::abs(blue(31)-fg) + std::abs(blue(63)-fg);
        assert(blue(30) == bg && blue(32) == fg && blue(62) == fg && blue(64) == bg);
        assert(blue(139) == 80 && blue(140) == 235 && blue(141) == 80);
        for (int x = 112; x < 122; ++x) {
            assert(blue(x) >= 40 && blue(x) <= 232);
            assert(std::abs(blue(x)-y[x]) <= (mode == 2 ? 5 : 0));
        }
        if (mode == 2) assert(blue(114) < 80 && blue(115) > 198);
    }
    assert(error[1] < error[0] && error[2] < error[1]);
    std::printf("Stripe blue edge absolute error: linear=%d moving=%d still=%d\n",
                error[0],error[1],error[2]);
    paint(1,w,h);
    assert(rgba == moving); // No residual detail after movement resumes.
    // Change every hidden luma and chroma value. Even the last visible
    // pixel must not change. Exercise a partial final chroma pair too.
    for (int crop : {8,9}) {
        int width = w-crop, height = h-crop;
        paint(2,width,height);
        const auto visible = rgba;
        for (int row = 0; row < h; ++row) {
            auto start = y.begin()+row*w;
            std::fill(start+(row<height ? width : 0), start+w, 255);
        }
        for (int row = 0; row < h/2; ++row) {
            auto start = uv.begin()+row*w;
            std::fill(start+(row<(height+1)/2 ? (width+1)/2*2 : 0), start+w, 0);
        }
        upload();
        paint(2,width,height);
        assert(rgba == visible);
    }
    shader.release(planes);
    assert(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    assert(eglDestroyContext(display, ctx) && eglTerminate(display));
}
