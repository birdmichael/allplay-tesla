#include "native_video.h"
#include "drive_policy.h"
#include "dri3_video.h"
#include "video_quality.h"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <va/va_x11.h>
}

#include <atomic>
#include <chrono>
#include <climits>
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
    if (__builtin_cpu_supports("clflushopt")) {
        for (auto p = start; p < end; p += 64)
            __asm__ __volatile__("clflushopt (%0)" :: "r"(p) : "memory");
    } else {
        for (auto p = start; p < end; p += 64)
            __asm__ __volatile__("clflush (%0)" :: "r"(p) : "memory");
    }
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
    // Only the first binding may target the viewer drawable directly.
    bool firstBinding = true;
    bool viewerTarget = false;
    Pixmap backing = None;
    GC copy = nullptr;
    std::unique_ptr<allplay::Dri3Video> dri;
    AVFrame* stalled = nullptr;
    bool tryDri = false, capable = false, doubleBuffer = false, raw = false;
    allplay::RetryDri retry{};
    bool enhanceChroma = true;
    allplay::VideoQuality chromaBudget;
    unsigned slowFrames = 0;
    VAImage readImage{};
    void* mapped = nullptr;
    void releaseBacking() {
        if (copy) XFreeGC(x, copy);
        if (backing) XFreePixmap(x, backing);
        copy = nullptr;
        backing = None;
    }
    bool ensureBacking(Window root) {
        if (backing) return true;
        const unsigned errors = xErrors.load();
        backing = XCreatePixmap(x, root, width, height, 24);
        XGCValues values{};
        values.graphics_exposures = False;
        if (backing) copy = XCreateGC(x, backing, GCGraphicsExposures, &values);
        XSync(x, False);
        if (backing && copy && errors == xErrors.load()) return true;
        releaseBacking();
        return false;
    }
    Window root = None;
    bool reported = false;
    XErrorHandler previous = nullptr;
    ~State() {
        dri.reset();
        av_frame_free(&stalled);
        av_buffer_unref(&ref);
        if (x) {
            releaseBacking();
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

NativeVideo::~NativeVideo() { releaseReadback(); }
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

void NativeVideo::idle() {
    releaseReadback();
    state->dri.reset();
    state->releaseBacking();
    state->slowFrames = 0;
}

void NativeVideo::prewarm(bool dual) {
    auto& s = *state;
    s.doubleBuffer = dual;
    if (!s.pixmap || !s.tryDri || s.dri || s.stalled) return;
    s.releaseBacking();
    s.dri = std::make_unique<allplay::Dri3Video>();
    if (!s.dri->open(s.x, s.va, s.root, s.width, s.height, dual)) {
        s.dri.reset();
        s.tryDri = false;
    }
}

void NativeVideo::releaseSession() {
    state->retry = {};
    state->tryDri = state->capable;
    state->raw = false;
    state->releaseBacking();
    state->chromaBudget = {};
    releaseReadback();
    state->dri.reset();
    av_frame_free(&state->stalled);
    state->slowFrames = 0;
}

void NativeVideo::detach() {
    state->chromaBudget = {};
    // Viewer restarts may occur before the decoder session has ended.
    state->dri.reset();
    state->slowFrames = 0;
    state->retry = {};
    state->raw = false;
    state->capable = state->tryDri = false;
    state->window = None;
    state->pixmap = None;
    state->reported = false;
    state->releaseBacking();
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
    s.root = root;
    // i965 can reject a backing drawable even though decoding succeeded.
    // Try the original viewer pixmap once, then use our own on replacement.
    const char *vendor = vaQueryVendorString(s.va);
    const bool i965 = vendor && !std::strncmp(vendor, "Intel i965 driver", 17);
    s.viewerTarget = s.firstBinding && i965;
    const auto* mode = std::getenv("ALLPLAY_DRI3");
    const auto* color = std::getenv("ALLPLAY_COLOR");
    const auto* chroma = std::getenv("ALLPLAY_CHROMA");
    s.enhanceChroma = !chroma || !std::strcmp(chroma, "auto");
    s.capable = s.tryDri = i965 && (!mode || !std::strcmp(mode, "auto") || !std::strcmp(mode, "1")) &&
               (!color || std::strcmp(color, "565"));
    s.firstBinding = false;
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
    const auto nowUs = [] {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    if (!s.stalled && s.retry.ready(nowUs())) {
        s.tryDri = s.capable;
        s.raw = false;
        s.slowFrames = 0;
    }
    if (s.raw) return false;
    const unsigned errors = xErrors.load();
    const auto id = VASurfaceID(reinterpret_cast<uintptr_t>(frame->data[3]));
    unsigned flags = frame->colorspace == AVCOL_SPC_BT709 ? VA_SRC_BT709 : VA_SRC_BT601;
    using Clock = std::chrono::steady_clock;
    auto start = Clock::now();
    const auto asUs = [](Clock::time_point t) {
        return std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
    };
    const auto frameStart = asUs(start);
    auto elapsedUs = [&] {
        const auto now = Clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - start);
        start = now;
        return elapsed.count();
    };
    auto status = vaSyncSurface(s.va, id);
    if (timings) {
        timings->dri3 = false;
        timings->linearChroma = false;
        timings->vaSyncUs = elapsedUs();
    }
    const bool synced = status == VA_STATUS_SUCCESS;
    bool drew = false;
    const auto* pool = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
    if (synced && s.tryDri && !s.stalled && pool && pool->sw_format == AV_PIX_FMT_NV12 &&
        pool->device_ctx == reinterpret_cast<AVHWDeviceContext*>(s.ref->data) &&
        width == frame->width && height == frame->height) {
        const bool cold = !s.dri;
        if (cold) {
            s.releaseBacking();
            s.dri = std::make_unique<allplay::Dri3Video>();
            if (!s.dri->open(s.x, s.va, s.root, s.width, s.height, s.doubleBuffer)) s.dri.reset();
        }
        // Both phone layouts start at (0,0). Don't shade the invisible
        // margins, even if the decoder continues sending full-HD frames.
        const int w = split ? CARPLAY_NARROW : width;
        const int h = split ? CARPLAY_HEIGHT : height;
        const auto before = Clock::now();
        using Result = allplay::Dri3Video::Result;
        const bool linear = s.enhanceChroma && frame->chroma_location > AVCHROMA_LOC_UNSPECIFIED &&
                            frame->chroma_location < AVCHROMA_LOC_NB && s.chromaBudget.active(frameStart);
        const auto result = s.dri ? s.dri->present(*frame, s.pixmap, w, h, linear) : Result::ImportFailed;
        drew = result == Result::Presented;
        if (timings) {
            timings->dri3 = drew;
            timings->linearChroma = drew && linear;
        }
        // Ignore context startup and heartbeat redraws. Under pressure shed
        // only the optional filter before considering the existing VA fallback.
        if (drew && linear && fresh && !cold) s.chromaBudget.begin(frameStart);
        if (drew && !cold && Clock::now() - before > std::chrono::microseconds(33333))
            ++s.slowFrames;
        else
            s.slowFrames = 0;
        if (!drew || s.slowFrames >= 3) {
            // On a lost fence the decoder must not recycle a surface that
            // the GPU may still be sampling. At most one until session end.
            if (result == Result::FenceFailed) s.stalled = av_frame_clone(frame);
            const char* reason = !s.dri ? "unavailable" : drew ? "over budget" :
                                 result == Result::FenceFailed ? "fence failed" :
                                 result == Result::CopyFailed ? "copy failed" : "NV12 import failed";
            std::fprintf(stderr, "AllPlay DRI3 %s, reverting to VAAPI for this viewer\n", reason);
            s.dri.reset();
            // Only retry performance fallback, never re-use a lost fence.
            if (drew) s.retry.backoff(nowUs());
            s.tryDri = false;
            s.reported = false;
        }
    }
    if (synced && !drew) {
        s.dri.reset();
        auto put = [&]() -> VAStatus {
            if (!s.viewerTarget && !s.ensureBacking(s.root)) return VA_STATUS_ERROR_ALLOCATION_FAILED;
            return vaPutSurface(s.va, id, s.viewerTarget ? s.pixmap : s.backing,
                                0, 0, frame->width, frame->height,
                                0, 0, width, height, nullptr, 0, flags);
        };
        status = put();
        if (s.viewerTarget && status != VA_STATUS_SUCCESS && status != VA_STATUS_ERROR_UNIMPLEMENTED) {
            s.viewerTarget = false;
            status = put();
        }
        for (int attempt = 0; attempt < 4 && status == VA_STATUS_ERROR_SURFACE_BUSY; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            status = put();
        }
        if (status == VA_STATUS_SUCCESS && !s.viewerTarget)
            XCopyArea(s.x, s.backing, s.pixmap, s.copy, 0, 0, width, height, 0, 0);
    }
    if (timings) timings->vaPutUs = elapsedUs();
    // Finish the pixmap update before the other client's XRenderComposite.
    if (!drew) XSync(s.x, False); // DRI3 copy was already checked on its own connection.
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
    if (drew) s.chromaBudget.finish(asUs(timings ? start : Clock::now()), 33333);
    if (!sent || errors != xErrors.load()) {
        std::fprintf(stderr, "AllPlay VAAPI pixmap unavailable (stage=%s status=%d), using raw output\n",
                     !synced ? "sync" : status != VA_STATUS_SUCCESS ? "put" : "notify", status);
        if (s.retry.due && synced && status != VA_STATUS_SUCCESS && errors == xErrors.load()) {
            s.raw = true;
            s.releaseBacking();
        } else detach();
        return false;
    }
    releaseReadback();
    if (!drew && !s.reported) {
        std::fprintf(stderr, "AllPlay VAAPI direct source=%dx%d content=%dx%d pixmap=%lu backing=%lu\n",
                     frame->width, frame->height, width, height, s.pixmap, s.viewerTarget ? None : s.backing);
        s.reported = true;
    }
    return true;
}

void NativeVideo::releaseReadback() {
    auto& s = *state;
    if (!s.mapped) return;
    vaUnmapBuffer(s.va, s.readImage.buf);
    vaDestroyImage(s.va, s.readImage.image_id);
    s.mapped = nullptr;
    s.readImage = {};
}

bool NativeVideo::readback(const AVFrame* frame, int width, int height, AVFrame& nv12) {
    auto& s = *state;
    if (!s.va || !frame || frame->format != AV_PIX_FMT_VAAPI ||
        !frame->hw_frames_ctx || !frame->hw_frames_ctx->data ||
        width <= 0 || height <= 0 || width > frame->width || height > frame->height ||
        (width & 1) || (height & 1)) return false;
    const auto* frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
    if (!frames->device_ctx || !frames->device_ctx->hwctx || frames->sw_format != AV_PIX_FMT_NV12 ||
        static_cast<const AVVAAPIDeviceContext*>(frames->device_ctx->hwctx)->display != s.va)
        return false;

    auto& image = s.readImage;
    if (s.mapped && (image.width != width || image.height != height)) releaseReadback();
    if (!s.mapped) {
        VAImageFormat format{};
        format.fourcc = VA_FOURCC_NV12;
        format.bits_per_pixel = 8;
        if (vaCreateImage(s.va, &format, width, height, &image) != VA_STATUS_SUCCESS) return false;
        const auto fits = [&](int plane, int rows) {
            return image.pitches[plane] >= unsigned(width) &&
                   image.pitches[plane] <= INT_MAX &&
                   image.offsets[plane] + uint64_t(rows - 1) * image.pitches[plane] + width <= image.data_size;
        };
        void* mapped = nullptr;
        if (image.format.fourcc != VA_FOURCC_NV12 || image.num_planes < 2 ||
            image.width != width || image.height != height ||
            !fits(0, height) || !fits(1, height / 2) ||
            vaMapBuffer(s.va, image.buf, &mapped) != VA_STATUS_SUCCESS || !mapped) {
            vaDestroyImage(s.va, image.image_id);
            image = {};
            return false;
        }
        s.mapped = mapped;
    }
    const auto id = VASurfaceID(reinterpret_cast<uintptr_t>(frame->data[3]));
    if (vaGetImage(s.va, id, 0, 0, width, height, image.image_id) != VA_STATUS_SUCCESS) {
        releaseReadback();
        return false;
    }
    flushCpuCache(s.mapped, image.data_size);
    nv12.format = AV_PIX_FMT_NV12;
    nv12.width = width;
    nv12.height = height;
    nv12.colorspace = frame->colorspace;
    nv12.color_range = frame->color_range;
    for (int i = 0; i < 2; ++i) {
        nv12.data[i] = static_cast<uint8_t*>(s.mapped) + image.offsets[i];
        nv12.linesize[i] = int(image.pitches[i]);
    }
    return true;
}

std::shared_ptr<AVFrame> NativeVideo::download(const AVFrame* frame) {
    std::shared_ptr<AVFrame> copy(av_frame_alloc(), [](AVFrame* p){ av_frame_free(&p); });
    if (!copy || av_hwframe_transfer_data(copy.get(), frame, 0) < 0) return {};
    av_frame_copy_props(copy.get(), frame);
    return copy;
}
