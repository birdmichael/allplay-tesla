#include "native_video.h"
#include "nv12_rgb565.h"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <va/va_x11.h>
}

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
// This receiver owns its X connection. A view restart can invalidate the old
// XIDs between any two calls. Do not let an X error tear down the phone.
std::atomic<unsigned> xErrors{0};
int onXError(Display*, XErrorEvent* err) {
    ++xErrors;
    std::fprintf(stderr, "AllPlay X error=%u request=%u resource=%lu\n",
                 err->error_code, err->request_code, err->resourceid);
    return 0;
}

enum class Gpu { Unsupported, Amd, Intel };

Gpu nativeGpu() {
    // Never ask virtual/virgl render nodes to allocate VA surfaces.
    char buf[256]{};
    auto len = readlink("/sys/class/drm/renderD128/device/driver", buf, sizeof(buf)-1);
    if (len <= 0 || len >= ssize_t(sizeof(buf)-1)) return Gpu::Unsupported;
    auto slash = std::strrchr(buf, '/');
    if (slash && !std::strcmp(slash+1, "amdgpu")) return Gpu::Amd;
    if (slash && !std::strcmp(slash+1, "i915")) return Gpu::Intel;
    return Gpu::Unsupported;
}

void flushCpuCache(void* data, size_t bytes) {
    // The VA image stays mapped between frames. Invalidate stale CPU cache
    // lines so vaGetImage's freshly written pixels are visible.
    auto start = reinterpret_cast<uintptr_t>(data) & ~uintptr_t(63);
    auto end = reinterpret_cast<uintptr_t>(data) + bytes;
#if defined(__x86_64__) || defined(__i386__)
    for (auto p = start; p < end; p += 64)
        __asm__ __volatile__("clflushopt (%0)" :: "r"(p) : "memory");
    __asm__ __volatile__("mfence" ::: "memory");
#else
    (void)start;
    (void)end;
#endif
}

bool matchesVendor(Gpu gpu, std::string_view vendor) {
    // X11 may select a different VA driver than the one behind renderD128.
    if (gpu == Gpu::Amd) return vendor.find("radeonsi") != vendor.npos;
    return gpu == Gpu::Intel && (vendor.rfind("Intel iHD driver", 0) == 0 ||
                                 vendor.rfind("Intel i965 driver", 0) == 0);
}

AVBufferRef* openVa(Display* x, Gpu gpu) {
    auto* ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VAAPI);
    if (!ref) return nullptr;
    auto* ctx = reinterpret_cast<AVHWDeviceContext*>(ref->data);
    auto* hw = static_cast<AVVAAPIDeviceContext*>(ctx->hwctx);
    hw->display = vaGetDisplay(x);
    int major, minor;
    if (!hw->display || vaInitialize(hw->display, &major, &minor) != VA_STATUS_SUCCESS) {
        av_buffer_unref(&ref);
        return nullptr;
    }
    ctx->free = [](AVHWDeviceContext* context) {
        vaTerminate(static_cast<AVVAAPIDeviceContext*>(context->hwctx)->display);
    };
    const char* vendor = vaQueryVendorString(hw->display);
    if (!vendor || !matchesVendor(gpu, vendor) || av_hwdevice_ctx_init(ref) < 0) {
        av_buffer_unref(&ref);
        return nullptr;
    }
    std::fprintf(stderr, "AllPlay VAAPI %d.%d device ready, %s\n", major, minor, vendor);
    return ref;
}
} // namespace

struct NativeVideo::State {
    State(int w, int h) : width(w), height(h) {}
    const int width, height;
    Display* x = nullptr;
    AVBufferRef* ref = nullptr;
    VADisplay va = nullptr;
    Atom notify = None;
    Window window = None;
    Pixmap pixmap = None;
    // A replacement X client can get the exact XID of the previous viewer.
    // VA may still associate that ID with the old drawable. Keep the first
    // binding zero-copy, then give VA a destination owned by this connection.
    bool usedViewerDrawable = false;
    Pixmap backing = None;
    GC copy = nullptr;
    bool reported = false;
    XErrorHandler previous = nullptr;
    ~State() {
        av_buffer_unref(&ref);
        if (x) {
            if (copy) XFreeGC(x, copy);
            if (backing) XFreePixmap(x, backing);
            XCloseDisplay(x);
            XSetErrorHandler(previous);
        }
    }
};

NativeVideo::NativeVideo(int width, int height) : state(new State(width, height)) {
    // The 1920x1180 outer window includes the system bar. The video source
    // contains only the negotiated 1920x1080 or 1180x1020 phone image.
    if ((width != CARPLAY_NARROW && width != CARPLAY_WIDE) ||
        height != carplay_content_height(width)) return;
    auto& s = *state;
    auto* mode = std::getenv("ALLPLAY_RENDER");
    if (mode && !std::strcmp(mode, "software")) return;
    const auto gpu = nativeGpu();
    if (gpu == Gpu::Unsupported || !XInitThreads()) return;
    s.x = XOpenDisplay(nullptr);
    if (!s.x) return;
    s.previous = XSetErrorHandler(onXError);
    s.ref = openVa(s.x, gpu);
    if (!s.ref) return;
    auto* ctx = reinterpret_cast<AVHWDeviceContext*>(s.ref->data);
    s.va = static_cast<AVVAAPIDeviceContext*>(ctx->hwctx)->display;
    if (!mode || std::strcmp(mode, "download"))
        s.notify = XInternAtom(s.x, "_ALLPLAY_FRAME_V1", False);
}

NativeVideo::~NativeVideo() = default;
AVBufferRef* NativeVideo::device() const { return state->ref; }
unsigned NativeVideo::xErrorCount() { return xErrors.load(); }

bool NativeVideo::supportsHevc() const {
    if (!state->va) return false;
    const int capacity = vaMaxNumEntrypoints(state->va);
    if (capacity <= 0) return false;
    std::vector<VAEntrypoint> entries(capacity);
    int count = 0;
    if (vaQueryConfigEntrypoints(state->va, VAProfileHEVCMain, entries.data(), &count) !=
        VA_STATUS_SUCCESS || count < 0 || count > capacity) return false;
    for (int i = 0; i < count; ++i)
        if (entries[i] == VAEntrypointVLD) return true;
    return false;
}

Display* NativeVideo::parkConnection() {
    // Both presenters are driven on the same thread. Keep the independent
    // parked-video pixmap out of the normal VA surface and raw frame pipe.
    if (!state->x) {
        state->x = XOpenDisplay(nullptr);
        if (state->x) state->previous = XSetErrorHandler(onXError);
    }
    return state->x;
}

void NativeVideo::detach() {
    state->window = None;
    state->pixmap = None;
    state->reported = false;
}

bool NativeVideo::attach(unsigned long window, unsigned long pixmap) {
    detach();
    auto& s = *state;
    if (!s.notify || !window || !pixmap) return false;
    XWindowAttributes attributes{};
    Window root;
    int x, y;
    unsigned width, height, border, depth;
    // A restarted viewer can already be maximized. Only the presentation
    // window resizes, the source pixmap must still match the phone exactly.
    if (!XGetWindowAttributes(s.x, window, &attributes) || attributes.depth != 24 ||
        attributes.width < CARPLAY_NARROW || attributes.width > CARPLAY_WIDE ||
        attributes.height < 840 || attributes.height > 1200 ||
        !XGetGeometry(s.x, pixmap, &root, &x, &y, &width, &height, &border, &depth) ||
        root != attributes.root || depth != 24 ||
        width != unsigned(s.width) || height != unsigned(s.height))
        return false;
    if (!s.backing) {
        s.usedViewerDrawable = true;
        const unsigned errors = xErrors.load();
        Pixmap backing = XCreatePixmap(s.x, root, width, height, depth);
        XGCValues values{};
        values.graphics_exposures = False;
        GC copy = XCreateGC(s.x, backing, GCGraphicsExposures, &values);
        XSync(s.x, False);
        if (!backing || !copy || errors != xErrors.load()) {
            if (copy) XFreeGC(s.x, copy);
            if (backing) XFreePixmap(s.x, backing);
            std::fputs("AllPlay VAAPI rebind failed, using raw output\n", stderr);
            return false;
        }
        s.backing = backing;
        s.copy = copy;
    }
    s.window = window;
    s.pixmap = pixmap;
    return true;
}

bool NativeVideo::present(const AVFrame* frame, bool fresh, bool split,
                          int64_t arrivalUs, Timings* timings, CarplayCodec codec) {
    auto& s = *state;
    if (!s.pixmap || frame->format != AV_PIX_FMT_VAAPI || !frame->hw_frames_ctx ||
        frame->width <= 0 || frame->height <= 0 || frame->width > 8192 || frame->height > 8192)
        return false;
    // The software path can letterbox an unexpected phone aspect ratio
    // and translate touches into its smaller content rectangle.
    // Some senders reconfigure the codec itself to the active rectangle.
    // Keep the original pixmap and paint that smaller frame at the origin.
    const bool compact = split && carplay_split_frame_size(frame->width, frame->height) &&
                         frame->width <= s.width && frame->height <= s.height;
    const int width = compact ? frame->width : s.width;
    const int height = compact ? frame->height : s.height;
    if (frame->width * height != frame->height * width) return false;
    const unsigned errors = xErrors.load();
    const auto id = VASurfaceID(reinterpret_cast<uintptr_t>(frame->data[3]));
    unsigned flags = frame->colorspace == AVCOL_SPC_BT709 ? VA_SRC_BT709 : VA_SRC_BT601;
    using Clock = std::chrono::steady_clock;
    auto start = Clock::now();
    auto elapsedUs = [&] {
        const auto now = Clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - start);
        start = now;
        return elapsed.count();
    };
    auto status = vaSyncSurface(s.va, id);
    if (timings) timings->vaSyncUs = elapsedUs();
    if (status == VA_STATUS_SUCCESS) {
        status = vaPutSurface(s.va, id, s.backing ? s.backing : s.pixmap,
                              0, 0, frame->width, frame->height,
                              0, 0, width, height, nullptr, 0, flags);
        if (status == 18 && s.backing) {
            // iHD can briefly report the decoded surface or target as busy.
            for (int attempt = 0; attempt < 4 && status == 18; ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                status = vaPutSurface(s.va, id, s.backing,
                                      0, 0, frame->width, frame->height,
                                      0, 0, width, height, nullptr, 0, flags);
            }
        }
        if (status == VA_STATUS_SUCCESS && s.backing)
            XCopyArea(s.x, s.backing, s.pixmap, s.copy, 0, 0, width, height, 0, 0);
    }
    if (timings) timings->vaPutUs = elapsedUs();
    // Finish the pixmap update before the other client's XRenderComposite.
    XSync(s.x, False);
    if (timings) timings->xSyncUs = elapsedUs();
    XEvent event{};
    auto& msg = event.xclient;
    msg.type = ClientMessage;
    msg.window = s.window;
    msg.message_type = s.notify;
    msg.format = 32;
    msg.data.l[0] = long(s.pixmap);
    msg.data.l[1] = fresh;
    msg.data.l[2] = split;
    msg.data.l[3] = CARPLAY_DIRECT_CLOCK | codec;
    msg.data.l[4] = fresh ? uint32_t(arrivalUs) : 0;
    bool sent = status == VA_STATUS_SUCCESS && errors == xErrors.load() &&
                XSendEvent(s.x, s.window, False, NoEventMask, &event);
    XSync(s.x, False);
    if (timings) timings->notifyUs = elapsedUs();
    if (!sent || errors != xErrors.load()) {
        std::fprintf(stderr, "AllPlay VAAPI pixmap unavailable (status=%d), using raw output\n", status);
        detach();
        return false;
    }
    if (!s.reported) {
        std::fprintf(stderr, "AllPlay VAAPI direct source=%dx%d content=%dx%d pixmap=%lu backing=%lu\n",
                     frame->width, frame->height, width, height, s.pixmap, s.backing);
        s.reported = true;
    }
    return true;
}

bool NativeVideo::convertCropRGB565(const AVFrame* frame, int cropW, int cropH,
                                    uint8_t* dst, int dstStride) {
    if (!dst || cropW <= 0 || cropH <= 0 || !frame ||
        frame->format != AV_PIX_FMT_VAAPI || !frame->hw_frames_ctx ||
        cropW > frame->width || cropH > frame->height ||
        (cropW & 1) || (cropH & 1)) return false;
    auto* frames = reinterpret_cast<AVHWFramesContext*>(frame->hw_frames_ctx->data);
    auto* device = frames->device_ctx;
    auto* hw = static_cast<AVVAAPIDeviceContext*>(device->hwctx);
    struct VaImageCache {
        VADisplay display = nullptr;
        VAImage image{};
        int width = 0, height = 0;
        void* mapped = nullptr;
    };
    static thread_local VaImageCache cache;
    if (cache.display != hw->display || cache.width != cropW || cache.height != cropH) {
        if (cache.display) {
            if (cache.mapped) vaUnmapBuffer(cache.display, cache.image.buf);
            vaDestroyImage(cache.display, cache.image.image_id);
        }
        VAImageFormat format{};
        format.fourcc = VA_FOURCC_NV12;
        format.bits_per_pixel = 8;
        VAImage image{};
        if (vaCreateImage(hw->display, &format, cropW, cropH, &image) != VA_STATUS_SUCCESS)
            return false;
        void* mapped = nullptr;
        if (vaMapBuffer(hw->display, image.buf, &mapped) != VA_STATUS_SUCCESS || !mapped) {
            vaDestroyImage(hw->display, image.image_id);
            return false;
        }
        cache = VaImageCache{hw->display, image, cropW, cropH, mapped};
    }
    const auto surface = VASurfaceID(reinterpret_cast<uintptr_t>(frame->data[3]));
    if (vaGetImage(hw->display, surface, 0, 0, cropW, cropH, cache.image.image_id) !=
        VA_STATUS_SUCCESS)
        return false;
    flushCpuCache(cache.mapped, cache.image.data_size);
    const auto* src = static_cast<const uint8_t*>(cache.mapped);
    allplay_nv12_to_rgb565(dst, dstStride, src, cache.image.pitches[0],
                          src + cache.image.offsets[1], cache.image.pitches[1], cropW, cropH);
    return true;
}

std::shared_ptr<AVFrame> NativeVideo::download(const AVFrame* frame, int cropW, int cropH) {
    if (cropW > 0 && cropH > 0 && frame && frame->format == AV_PIX_FMT_VAAPI &&
        frame->hw_frames_ctx && cropW <= frame->width && cropH <= frame->height &&
        (cropW & 1) == 0 && (cropH & 1) == 0) {
        auto* frames = reinterpret_cast<AVHWFramesContext*>(frame->hw_frames_ctx->data);
        auto* device = frames->device_ctx;
        auto* hw = static_cast<AVVAAPIDeviceContext*>(device->hwctx);
        struct VaImageCache {
            VADisplay display = nullptr;
            VAImage image{};
            int width = 0, height = 0;
        };
        static thread_local VaImageCache cache;
        static thread_local std::shared_ptr<AVFrame> reused;
        if (cache.display != hw->display || cache.width != cropW || cache.height != cropH) {
            VAImageFormat format{};
            format.fourcc = VA_FOURCC_NV12;
            format.bits_per_pixel = 8;
            VAImage image{};
            if (vaCreateImage(hw->display, &format, cropW, cropH, &image) != VA_STATUS_SUCCESS)
                goto fallback;
            cache = VaImageCache{hw->display, image, cropW, cropH};
        }
        {
            const auto surface = VASurfaceID(reinterpret_cast<uintptr_t>(frame->data[3]));
            if (vaGetImage(hw->display, surface, 0, 0, cropW, cropH, cache.image.image_id) !=
                VA_STATUS_SUCCESS)
                goto fallback;
            void* mapped = nullptr;
            if (vaMapBuffer(hw->display, cache.image.buf, &mapped) != VA_STATUS_SUCCESS || !mapped)
                goto fallback;
            if (!reused)
                reused.reset(av_frame_alloc(), [](AVFrame* p){ av_frame_free(&p); });
            AVFrame* copy = reused.get();
            if (copy) {
                if (copy->format != AV_PIX_FMT_NV12 || copy->width != cropW ||
                    copy->height != cropH || !copy->buf[0]) {
                    av_frame_unref(copy);
                    copy->format = AV_PIX_FMT_NV12;
                    copy->width = cropW;
                    copy->height = cropH;
                    if (av_frame_get_buffer(copy, 64) < 0) {
                        vaUnmapBuffer(hw->display, cache.image.buf);
                        goto fallback;
                    }
                }
                const auto* src = static_cast<const uint8_t*>(mapped);
                if (copy->linesize[0] == int(cache.image.pitches[0]) &&
                    copy->linesize[1] == int(cache.image.pitches[1])) {
                    std::memcpy(copy->data[0], src,
                                size_t(cache.image.pitches[0]) * size_t(cropH));
                    std::memcpy(copy->data[1], src + cache.image.offsets[1],
                                size_t(cache.image.pitches[1]) * size_t(cropH / 2));
                } else {
                    for (int row = 0; row < cropH; ++row)
                        std::memcpy(copy->data[0] + row * copy->linesize[0],
                                    src + row * cache.image.pitches[0], size_t(cropW));
                    for (int row = 0; row < cropH / 2; ++row)
                        std::memcpy(copy->data[1] + row * copy->linesize[1],
                                    src + cache.image.offsets[1] + row * cache.image.pitches[1],
                                    size_t(cropW));
                }
                vaUnmapBuffer(hw->display, cache.image.buf);
                av_frame_copy_props(copy, frame);
                copy->format = AV_PIX_FMT_NV12;
                copy->width = cropW;
                copy->height = cropH;
                return reused;
            }
            vaUnmapBuffer(hw->display, cache.image.buf);
        }
    }
fallback:
    std::shared_ptr<AVFrame> copy(av_frame_alloc(), [](AVFrame* p){ av_frame_free(&p); });
    if (!copy || av_hwframe_transfer_data(copy.get(), frame, 0) < 0) return {};
    av_frame_copy_props(copy.get(), frame);
    return copy;
}
