#pragma once
#include "video_quality.h"

#include <GLES3/gl3.h>
#include <dlfcn.h>
extern "C" {
#include <libavutil/pixfmt.h>
}

namespace allplay {
// One program per ES3 context. Keep the four-neighbor filter exclusive
// to stationary refreshes and avoid compiling a new shader at idle.
class Nv12Shader {
    void* library = nullptr;
    GLint levels = -1, matrix = -1, sampling = -1, quality = -1;
    int lastMode = -1, lastColor = -1, lastWidth = 0, lastHeight = 0;
    AVChromaLocation lastLocation = AVCHROMA_LOC_UNSPECIFIED;
#define ALLPLAY_GL_FUNCTIONS(X) \
    X(glCreateProgram) X(glCreateShader) X(glShaderSource) X(glCompileShader) \
    X(glAttachShader) X(glDeleteShader) X(glLinkProgram) X(glGetProgramiv) X(glUseProgram) \
    X(glGetUniformLocation) X(glUniform1i) X(glUniform2f) X(glUniform4f) \
    X(glGenTextures) X(glBindTexture) X(glTexParameteri) X(glDeleteTextures) \
    X(glGenFramebuffers) X(glBindFramebuffer) X(glFramebufferTexture2D) \
    X(glCheckFramebufferStatus) X(glGetError) X(glGetString) X(glDisable) \
    X(glActiveTexture) X(glViewport) X(glDrawArrays) X(glFenceSync) X(glFlush) \
    X(glClientWaitSync) X(glDeleteSync)
#define DECLARE(fn) decltype(&::fn) fn = nullptr;
    ALLPLAY_GL_FUNCTIONS(DECLARE)
#undef DECLARE

public:
    Nv12Shader() = default;
    Nv12Shader(const Nv12Shader&) = delete;
    ~Nv12Shader() { if (library) dlclose(library); }

    bool load() {
        library = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
        if (!library) return false;
#define LOAD(fn) if (!(fn = reinterpret_cast<decltype(fn)>(dlsym(library, #fn)))) return false;
        ALLPLAY_GL_FUNCTIONS(LOAD)
#undef LOAD
#undef ALLPLAY_GL_FUNCTIONS
        return true;
    }
    const char* renderer() const {
        return reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    }
    bool setup() {
        const GLuint program = glCreateProgram();
        auto attach = [&](GLenum type, const char* source) {
            GLuint shader = glCreateShader(type);
            glShaderSource(shader, 1, &source, nullptr);
            glCompileShader(shader);
            glAttachShader(program, shader);
            glDeleteShader(shader);
        };
        attach(GL_VERTEX_SHADER, R"(#version 300 es
            uniform highp sampler2D chroma;
            uniform vec4 sampling;
            out vec2 uvPosition;
            flat out vec2 uvLimit;
            void main() {
                vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
                gl_Position = vec4(2.0 * p - 1.0, 0.0, 1.0);
                // Normalize at the three vertices, including when a cropped
                // viewport is backed by a larger decoder surface.
                vec2 scale = 0.5 / vec2(textureSize(chroma, 0));
                uvPosition = (p * sampling.zw + sampling.xy) * scale;
                uvLimit = (2.0 * ceil(sampling.zw * 0.5) - 1.0) * scale;
            })");
        attach(GL_FRAGMENT_SHADER, R"(#version 300 es
            precision highp float;
            uniform highp sampler2D luma, chroma;
            uniform vec2 levels;
            uniform int quality;
            uniform vec4 coeff, sampling;
            in vec2 uvPosition;
            flat in vec2 uvLimit;
            out vec4 color;
            void main() {
                ivec2 p = ivec2(gl_FragCoord.xy);
                float c = texelFetch(luma, p, 0).r;
                float y = (c - levels.x) * levels.y;
                vec2 uv;
                if (sampling.z == 0.0) {
                    uv = texelFetch(chroma, p / 2, 0).rg;
                } else if (quality == 2) {
                    // Determine which side of each luma edge best represents
                    // the current pixel. Never sample the phone's hidden margins.
                    ivec2 end = ivec2(sampling.zw) - 1;
                    float l = texelFetch(luma, ivec2(max(p.x-1,0), p.y), 0).r;
                    float r = texelFetch(luma, ivec2(min(p.x+1,end.x), p.y), 0).r;
                    float t = texelFetch(luma, ivec2(p.x, max(p.y-1,0)), 0).r;
                    float b = texelFetch(luma, ivec2(p.x, min(p.y+1,end.y)), 0).r;
                    vec2 diff = abs(vec2(l,t)-c) - abs(vec2(r,b)-c);
                    vec2 strength = clamp((abs(diff)-0.075)*5.0, 0.0, 1.0);
                    // Move at most 75% of the distance to the nearer sample.
                    // Co-sited components remain exact for all six locations.
                    vec2 phase = fract((gl_FragCoord.xy + sampling.xy - 1.0)*0.5);
                    vec2 shift = 0.75 * sign(diff) * strength * min(phase, 1.0-phase);
                    vec2 pos = uvPosition + shift / vec2(textureSize(chroma, 0));
                    uv = texture(chroma, min(pos, uvLimit)).rg;

                    // Limit contrast recovery to five luma codes and the local
                    // range. Flat fills, smooth gradients and extrema stay put.
                    float lo = min(min(l,r), min(t,b));
                    float hi = max(max(l,r), max(t,b));
                    float gain = clamp((hi-lo-0.045)*8.0, 0.0, 1.0);
                    float delta = (c - 0.25*(l+r+t+b)) * 0.32 * gain;
                    float lift = clamp(delta, -5.0/255.0, 5.0/255.0);
                    y += clamp(lift, min(lo-c,0.0), max(hi-c,0.0)) * levels.y;
                } else {
                    vec2 pos = uvPosition;
                    if (quality == 1) {
                        // Only left-sited odd columns lie halfway between two
                        // samples. Move up to half a luma pixel to the right
                        // when the current pixel is across a strong luma edge.
                        float left = texelFetch(luma, ivec2(p.x & ~1, p.y), 0).r;
                        float edge = clamp((abs(c-left)*levels.y-0.04)*2.0, 0.0, 0.5);
                        pos.x += edge * (0.5 / float(textureSize(chroma, 0).x));
                    }
                    uv = texture(chroma, min(pos, uvLimit)).rg;
                }
                uv -= 128.0 / 255.0;
                color = vec4(y + coeff.x * uv.y, y + dot(coeff.yz, uv), y + coeff.w * uv.x, 1.0);
            })");
        glLinkProgram(program);
        GLint linked = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) return false;
        glUseProgram(program);
        glDisable(GL_DITHER);
        glUniform1i(glGetUniformLocation(program, "luma"), 0);
        glUniform1i(glGetUniformLocation(program, "chroma"), 1);
        levels = glGetUniformLocation(program, "levels");
        matrix = glGetUniformLocation(program, "coeff");
        sampling = glGetUniformLocation(program, "sampling");
        quality = glGetUniformLocation(program, "quality");
        return quality >= 0 && levels >= 0 && matrix >= 0 && sampling >= 0 && glGetError() == GL_NO_ERROR;
    }

    template<class Bind>
    bool texture(GLuint& id, Bind bind, bool chroma = false) {
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        bind();
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, chroma ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, chroma ? GL_LINEAR : GL_NEAREST);
        if (chroma) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        return glGetError() == GL_NO_ERROR;
    }
    void release(const GLuint planes[2]) { glDeleteTextures(2, planes); }

    void select(GLuint fbo) { glBindFramebuffer(GL_FRAMEBUFFER, fbo); }
    bool target(GLuint texture, GLuint *save = nullptr) {
        GLuint fbo;
        glGenFramebuffers(1, &fbo);
        if (save) *save = fbo;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
               glGetError() == GL_NO_ERROR;
    }

    GLsync draw(const GLuint planes[2], int w, int h, bool hd, bool full,
                AVChromaLocation location = AVCHROMA_LOC_UNSPECIFIED,
                VideoDetail detail = VideoDetail::Normal) {
        const int mode = detail == VideoDetail::Still ? 2 :
                         detail == VideoDetail::Edge && location == AVCHROMA_LOC_LEFT ? 1 : 0;
        if (mode != lastMode) {
            glUniform1i(quality, mode);
            lastMode = mode;
        }
        // Fold the UV range into the matrix once per color change.
        const int color = 2 * hd + full;
        if (color != lastColor) {
            const float s = full ? 1.f : 255.f/224;
            glUniform2f(levels, full ? 0.f : 16.f/255, full ? 1.f : 255.f/219);
            if (hd) glUniform4f(matrix, 1.5748f*s, -.187324f*s, -.468124f*s, 1.8556f*s);
            else glUniform4f(matrix, 1.402f*s, -.344136f*s, -.714136f*s, 1.772f*s);
            lastColor = color;
        }
        if (w != lastWidth || h != lastHeight || location != lastLocation) {
            // Offsets are in luma pixels relative to centered 4:2:0.
            const bool left = location == AVCHROMA_LOC_LEFT || location == AVCHROMA_LOC_TOPLEFT ||
                              location == AVCHROMA_LOC_BOTTOMLEFT;
            const bool top = location == AVCHROMA_LOC_TOPLEFT || location == AVCHROMA_LOC_TOP;
            const bool bottom = location == AVCHROMA_LOC_BOTTOMLEFT || location == AVCHROMA_LOC_BOTTOM;
            if (left || top || bottom || location == AVCHROMA_LOC_CENTER)
                glUniform4f(sampling, left ? .5f : 0.f, top ? .5f : bottom ? -.5f : 0.f, w, h);
            else
                glUniform4f(sampling, 0, 0, 0, 0);
            glViewport(0, 0, w, h);
            lastLocation = location;
            lastWidth = w;
            lastHeight = h;
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, planes[0]);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, planes[1]);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        auto fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
        return glGetError() == GL_NO_ERROR ? fence : nullptr;
    }
    // Keep an unsignalled fence for target reuse. Consume completed or
    // failed fences here so neither case needs a second driver call.
    bool poll(GLsync& fence) {
        const auto result = glClientWaitSync(fence, 0, 0);
        if (result == GL_TIMEOUT_EXPIRED) return true;
        glDeleteSync(fence);
        fence = nullptr;
        return result == GL_ALREADY_SIGNALED || result == GL_CONDITION_SATISFIED;
    }
    bool complete(GLsync fence, GLuint64 timeoutNs) {
        if (!fence) return false;
        auto result = glClientWaitSync(fence, 0, timeoutNs);
        glDeleteSync(fence);
        return result == GL_ALREADY_SIGNALED || result == GL_CONDITION_SATISFIED;
    }
};
} // namespace allplay
