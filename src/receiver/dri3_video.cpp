#include "dri3_video.h"
#include "nv12_shader.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <va/va_drmcommon.h>
}
#include <X11/Xlib.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2ext.h>
#include <xcb/dri3.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace allplay {
namespace {
struct Library {
    void* handle;
    explicit Library(const char* name) : handle(dlopen(name, RTLD_NOW | RTLD_LOCAL)) {}
    Library(const Library&) = delete;
    ~Library() { if (handle) dlclose(handle); }
    template<class T> T find(const char* name) const {
        return handle ? reinterpret_cast<T>(dlsym(handle, name)) : nullptr;
    }
};

// EGL imports borrow fds. Only the XCB request takes ownership of one.
struct Export {
    VADRMPRIMESurfaceDescriptor desc{};
    ~Export() {
        for (unsigned i = 0; i < std::min(desc.num_objects, 4u); ++i)
            if (desc.objects[i].fd >= 0) close(desc.objects[i].fd);
    }
    bool get(VADisplay va, VASurfaceID id, bool output) {
        VADRMPRIMESurfaceDescriptor d{};
        const auto access = output ? VA_EXPORT_SURFACE_READ_WRITE : VA_EXPORT_SURFACE_READ_ONLY;
        if (vaExportSurfaceHandle(va, id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                  access | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &d) != VA_STATUS_SUCCESS)
            return false;
        desc = d;
        return d.num_objects >= 1 && d.num_objects <= 4 && d.num_layers == (output ? 1u : 2u) &&
               d.fourcc == (output ? VA_FOURCC_BGRA : VA_FOURCC_NV12);
    }
};

bool extension(const char* list, const char* name) {
    if (!list) return false;
    const size_t n = std::strlen(name);
    for (auto p = list; (p = std::strstr(p, name)); p += n)
        if ((p == list || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return true;
    return false;
}
} // namespace

struct Dri3Video::State {
    // A separate XCB client owns the imported pixmap and GC. It never takes
    // events from the receiver's Xlib queue. Checked copies order notification.
    Library dri{"libxcb-dri3.so.0"};
    Library egl{"libEGL.so.1"};
    xcb_connection_t* connection = nullptr;
    struct Buffer {
        VASurfaceID surface = VA_INVALID_ID;
        xcb_pixmap_t pixmap = 0;
        GLuint fbo = 0;
    };
    Buffer outputs[2];
    unsigned count = 1, cursor = 0;
    xcb_gcontext_t gc = 0;
    VADisplay va = nullptr;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    decltype(&::eglTerminate) terminate = nullptr;
    decltype(&::eglDestroyContext) destroyContext = nullptr;
    decltype(&::eglMakeCurrent) makeCurrent = nullptr;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bindImage = nullptr;
    Nv12Shader shader;
    GLsync pending = nullptr, older = nullptr;

    struct Input {
        VASurfaceID id = VA_INVALID_ID;
        int width = 0, height = 0;
        GLuint textures[2]{};
    };
    std::array<Input, 8> inputs{};
    unsigned next = 0;
    AVBufferRef* pool = nullptr;

    ~State() {
        if (connection) xcb_disconnect(connection);
        if (display != EGL_NO_DISPLAY) {
            if (context != EGL_NO_CONTEXT) {
                makeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                // All textures, the FBO and the program belong to this context.
                destroyContext(display, context);
            }
            terminate(display);
        }
        av_buffer_unref(&pool);
        for (auto& target : outputs)
            if (target.surface != VA_INVALID_ID) vaDestroySurfaces(va, &target.surface, 1);
    }

    bool connect(Display* x) {
        int opcode, event, error;
        if (!XQueryExtension(x, "DRI3", &opcode, &event, &error)) return false;
        const auto query = dri.find<decltype(&xcb_dri3_query_version)>("xcb_dri3_query_version");
        const auto reply = dri.find<decltype(&xcb_dri3_query_version_reply)>("xcb_dri3_query_version_reply");
        if (!query || !reply) return false;
        connection = xcb_connect(DisplayString(x), nullptr);
        if (!connection || xcb_connection_has_error(connection)) return false;
        auto* version = reply(connection, query(connection, 1, 2), nullptr);
        if (!version) return false;
        const bool ok = version->major_version == 1 && version->minor_version >= 2;
        std::free(version);
        return ok;
    }

    bool checked(xcb_void_cookie_t cookie) {
        if (!cookie.sequence || xcb_connection_has_error(connection)) return false;
        if (auto* error = xcb_request_check(connection, cookie)) {
            std::free(error);
            return false;
        }
        return !xcb_connection_has_error(connection);
    }

    bool initGl(Display* x) {
#define EGL_FN(fn) const auto fn = egl.find<decltype(&::fn)>(#fn); if (!fn) return false
        EGL_FN(eglGetDisplay);
        EGL_FN(eglInitialize);
        EGL_FN(eglBindAPI);
        EGL_FN(eglChooseConfig);
        EGL_FN(eglCreateContext);
        EGL_FN(eglGetProcAddress);
        EGL_FN(eglQueryString);
#undef EGL_FN
        terminate = egl.find<decltype(terminate)>("eglTerminate");
        destroyContext = egl.find<decltype(destroyContext)>("eglDestroyContext");
        makeCurrent = egl.find<decltype(makeCurrent)>("eglMakeCurrent");
        if (!terminate || !destroyContext || !makeCurrent || !shader.load()) return false;
        EGLDisplay d = eglGetDisplay(x);
        if (!d || !eglInitialize(d, nullptr, nullptr)) return false;
        display = d;
        const char* ext = eglQueryString(d, EGL_EXTENSIONS);
        if (!extension(ext, "EGL_EXT_image_dma_buf_import_modifiers") ||
            !eglBindAPI(EGL_OPENGL_ES_API)) return false;
        const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
        EGLint count = 0;
        EGLConfig config{};
        if (!eglChooseConfig(d, attrs, &config, 1, &count) || count != 1) return false;
        const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        context = eglCreateContext(d, config, EGL_NO_CONTEXT, version);
        if (!context || !makeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) return false;
        const auto* renderer = shader.renderer();
        if (!renderer || !std::strstr(renderer, "Intel")) return false;
        createImage = reinterpret_cast<decltype(createImage)>(eglGetProcAddress("eglCreateImageKHR"));
        destroyImage = reinterpret_cast<decltype(destroyImage)>(eglGetProcAddress("eglDestroyImageKHR"));
        bindImage = reinterpret_cast<decltype(bindImage)>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        return createImage && destroyImage && bindImage && shader.setup();
    }

    bool import(const VADRMPRIMESurfaceDescriptor& d, unsigned plane, unsigned w, unsigned h,
                uint32_t format, unsigned bytes, GLuint& texture) {
        const auto& l = d.layers[plane];
        if (l.drm_format != format || l.num_planes != 1 || l.object_index[0] >= d.num_objects)
            return false;
        const auto& obj = d.objects[l.object_index[0]];
        if (obj.fd < 0 || !w || !h || l.pitch[0] < w * bytes ||
            l.offset[0] + uint64_t(l.pitch[0]) * (h - 1) + w * bytes > obj.size) return false;
        const auto mod = obj.drm_format_modifier;
        const EGLint attrs[] = {
            EGL_WIDTH, int(w), EGL_HEIGHT, int(h), EGL_LINUX_DRM_FOURCC_EXT, int(format),
            EGL_DMA_BUF_PLANE0_FD_EXT, obj.fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, int(l.offset[0]),
            EGL_DMA_BUF_PLANE0_PITCH_EXT, int(l.pitch[0]),
            EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, int(mod),
            EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, int(mod >> 32), EGL_NONE
        };
        auto image = createImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
        if (!image) return false;
        const bool ok = shader.texture(texture, [&] { bindImage(GL_TEXTURE_2D, image); }, plane == 1);
        destroyImage(display, image);
        return ok;
    }

    bool allocate(xcb_window_t root, int w, int h, Buffer& target) {
        auto& output = target.surface;
        auto& source = target.pixmap;
        const auto share = dri.find<decltype(&xcb_dri3_pixmap_from_buffers_checked)>(
            "xcb_dri3_pixmap_from_buffers_checked");
        if (!share) return false;
        VASurfaceAttrib attr{};
        attr.type = VASurfaceAttribPixelFormat;
        attr.flags = VA_SURFACE_ATTRIB_SETTABLE;
        attr.value.type = VAGenericValueTypeInteger;
        attr.value.value.i = VA_FOURCC_BGRA;
        if (vaCreateSurfaces(va, VA_RT_FORMAT_RGB32, w, h, &output, 1, &attr, 1) != VA_STATUS_SUCCESS)
            return false;
        // i965 can defer allocation until the first image is derived.
        VAImage image{};
        if (vaDeriveImage(va, output, &image) != VA_STATUS_SUCCESS) return false;
        if (vaDestroyImage(va, image.image_id) != VA_STATUS_SUCCESS) return false;
        Export buffer;
        auto& d = buffer.desc;
        GLuint texture = 0;
        if (!buffer.get(va, output, true) || d.num_objects != 1 ||
            !import(d, 0, w, h, VA_FOURCC('A','R','2','4'), 4, texture) ||
            !shader.target(texture, &target.fbo)) return false;
        source = xcb_generate_id(connection);
        const bool first = !gc;
        if (first) gc = xcb_generate_id(connection);
        const auto& l = d.layers[0];
        auto& obj = d.objects[0];
        auto cookie = share(connection, source, root, 1, w, h, l.pitch[0], l.offset[0],
                            0, 0, 0, 0, 0, 0, 24, 32, obj.drm_format_modifier, &obj.fd);
        obj.fd = -1;
        const uint32_t noExposures = 0;
        return checked(cookie) && (!first || checked(xcb_create_gc_checked(connection, gc, source,
                                                               XCB_GC_GRAPHICS_EXPOSURES, &noExposures)));
    }

    const GLuint* planes(const AVFrame& frame) {
        // Only fixed FFmpeg pools guarantee stable VA IDs. Keep one pool ref
        // (never one decoded frame per cached texture), invalidate on reconfigure.
        auto* ref = frame.hw_frames_ctx;
        const auto* frames = reinterpret_cast<const AVHWFramesContext*>(ref->data);
        if (pool && pool->data != ref->data) {
            for (auto& entry : inputs) {
                shader.release(entry.textures);
                entry = {};
            }
            av_buffer_unref(&pool);
        }
        const auto id = VASurfaceID(reinterpret_cast<uintptr_t>(frame.data[3]));
        if (id == VA_INVALID_ID) return nullptr;
        const bool cache = frames->initial_pool_size > 0;
        if (cache) {
            if (!pool && !(pool = av_buffer_ref(ref))) return nullptr;
            for (const auto& entry : inputs)
                if (entry.id == id && entry.width == frame.width && entry.height == frame.height)
                    return entry.textures;
        }
        auto& entry = inputs[cache ? next++ % inputs.size() : 0];
        shader.release(entry.textures);
        entry = {};
        Export buffer;
        const auto& d = buffer.desc;
        if (!buffer.get(va, id, false) ||
            !import(d, 0, frame.width, frame.height, VA_FOURCC('R','8',' ',' '), 1, entry.textures[0]) ||
            !import(d, 1, (frame.width+1)/2, (frame.height+1)/2, VA_FOURCC('G','R','8','8'),
                    2, entry.textures[1])) return nullptr;
        if (cache) {
            entry.id = id;
            entry.width = frame.width;
            entry.height = frame.height;
        }
        return entry.textures;
    }
};

Dri3Video::Dri3Video() : state(new State) {}
Dri3Video::~Dri3Video() = default;

bool Dri3Video::open(Display* x, VADisplay va, unsigned long root, int w, int h, bool dual) {
    auto& s = *state;
    s.va = va;
    const char* stage = !s.connect(x) ? "X11 DRI3 1.2" : !s.initGl(x) ? "EGL/GLES3" :
                        !s.allocate(root, w, h, s.outputs[0]) ? "BGRA export/import" : nullptr;
    if (stage) {
        std::fprintf(stderr, "AllPlay DRI3 setup failed at %s\n", stage);
        return false;
    }
    if (dual && s.allocate(root, w, h, s.outputs[1])) s.count = 2;
    std::fprintf(stderr, "AllPlay DRI3 EGL renderer=%s target=%dx%d RGB888 buffers=%u\n",
                 s.shader.renderer(), w, h, s.count);
    return true;
}

bool Dri3Video::retireOldest() {
    auto& s = *state;
    if (!s.older) return true;
    const bool ok = s.shader.complete(s.older, 45000000);
    s.older = nullptr;
    if (!ok && s.pending) {
        s.shader.complete(s.pending, 0);
        s.pending = nullptr;
    }
    return ok;
}

bool Dri3Video::finish() {
    auto& s = *state;
    if (!s.pending) return true;
    // Both draws are in one GL command stream. Waiting for its last fence
    // covers all earlier writes without a second 45 ms timeout.
    const bool ok = s.shader.complete(s.pending, 45000000);
    s.pending = nullptr;
    if (s.older) {
        const bool previous = s.shader.complete(s.older, 0);
        s.older = nullptr;
        return ok && previous;
    }
    return ok;
}

Dri3Video::Result Dri3Video::present(const AVFrame& frame, unsigned long pixmap, int w, int h,
                                    bool linearChroma, bool overlap, VideoDetail detail, bool deferPrevious) {
    auto& s = *state;
    if (s.older) return Result::FenceFailed;
    // A single target cannot be overwritten while its draw is outstanding.
    // Also drain before invalidating any views of the old decoder pool.
    const bool alternate = s.count == 2 && overlap && s.pool &&
                           s.pool->data == frame.hw_frames_ctx->data;
    if (!alternate && !finish()) return Result::FenceFailed;
    const auto* planes = s.planes(frame);
    if (!planes) return finish() ? Result::ImportFailed : Result::FenceFailed;
    // On distinct targets, begin this draw before retiring the previous one.
    const auto& target = s.outputs[s.cursor++ % s.count];
    s.shader.select(target.fbo);
    auto fence = s.shader.draw(planes, w, h, frame.colorspace == AVCOL_SPC_BT709,
                               frame.color_range == AVCOL_RANGE_JPEG,
                               linearChroma ? frame.chroma_location : AVCHROMA_LOC_UNSPECIFIED,
                               s.count == 2 ? detail : VideoDetail::Normal);
    // With two independent outputs the other target need not be writable
    // yet. X reads remain ordered by the checked copy and i915 dependency.
    const bool canDefer = alternate && deferPrevious && fence && s.pending;
    const bool ok = canDefer ? s.shader.poll(s.pending) : finish();
    if (!ok) {
        // Drop the new sync without another blocking wait. Neither
        // surface is recycled when the previous fence has failed.
        if (fence) s.shader.complete(fence, 0);
        return Result::FenceFailed;
    }
    if (!fence) return Result::FenceFailed;
    // i915 orders the X server's read of the shared dma-buf after the
    // flushed GPU write. Queue that read before waiting on the CPU.
    // Retain the input until completion, even if the X request failed.
    const auto cookie = xcb_copy_area_checked(s.connection, target.pixmap, pixmap, s.gc,
                                              0, 0, 0, 0, w, h);
    // X must accept the copy before notification. For a synchronous dual
    // draw, allow the X round trip to overlap the current GL wait.
    const bool checkLater = s.count == 2 && !overlap;
    if (checkLater) xcb_flush(s.connection);
    bool copied = !checkLater && s.checked(cookie);
    if (copied && overlap) {
        s.older = s.pending;
        s.pending = fence;
        return s.older ? Result::QueuedPair : Result::Queued;
    }
    // Even a rejected copy must drain both inputs before VA fallback.
    s.older = s.pending;
    s.pending = fence;
    const bool complete = finish();
    if (checkLater) copied = s.checked(cookie);
    if (!complete) return Result::FenceFailed;
    return copied ? Result::Presented : Result::CopyFailed;
}
} // namespace allplay
