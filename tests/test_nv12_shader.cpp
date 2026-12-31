// Run the production ES3 shader on Mesa without a window, VA driver or phone.
#include "nv12_shader.h"
#include "nv12_bgr0.h"
#include <EGL/egl.h>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

int main() {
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
    const int w = 256, h = 64;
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
    }));
    for (bool hd : {false, true}) for (bool full : {false, true}) for (bool split : {true, false}) {
        const int width = split ? w-17 : w, height = split ? h-7 : h;
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        auto fence = shader.draw(planes, width, height, hd, full);
        assert(shader.complete(fence, 2000000000));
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
    shader.release(planes);
    assert(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    assert(eglDestroyContext(display, ctx) && eglTerminate(display));
}
