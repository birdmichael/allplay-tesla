// Exercise the production device and display selection without a GPU or X server.
#include "native_video.h"
#include "dri3_video.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <unistd.h>
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <va/va_x11.h>
}

namespace {
constexpr auto amd = "../../../bus/pci/drivers/amdgpu";
constexpr auto intel = "../../../bus/pci/drivers/i915";
constexpr auto mesa = "Mesa Gallium driver 23.0 for AMD Radeon (radeonsi, ...)";
constexpr auto i965 = "Intel i965 driver for Intel(R) Broxton - 2.4.1";
constexpr auto iHD = "Intel iHD driver for Intel(R) Gen Graphics - 23.4.3";
const char *driver = nullptr, *vendor = nullptr;
int opened = 0, active = 0, presents = 0;
int copies = 0, notices = 0;
int buffers = 0, maps = 0, backingCount = 0;
bool mapFailed = false, downloadFailed = false;
alignas(64) unsigned char planes[4096];
bool acceptViewer = false, acceptBacking = false;
enum class Hevc { Absent, EncodeOnly, Decode };
Hevc hevc = Hevc::Absent;
}

extern "C" {
ssize_t __wrap_readlink(const char *path, char *buf, size_t n) {
    assert(!std::strcmp(path, "/sys/class/drm/renderD128/device/driver"));
    if (!driver) return -1;
    const size_t len = std::strlen(driver);
    assert(len < n);
    std::memcpy(buf, driver, len);
    return len;
}
// Fortified builds may emit the checked call even for a fixed-size buffer.
ssize_t __wrap___readlink_chk(const char *path, char *buf, size_t n, size_t size) {
    assert(n <= size);
    return __wrap_readlink(path, buf, n);
}
int XInitThreads() { return 1; }
Display *XOpenDisplay(const char *) { ++opened; return reinterpret_cast<Display*>(&active); }
int XCloseDisplay(Display *) { return 0; }
XErrorHandler XSetErrorHandler(XErrorHandler) { return nullptr; }
Atom XInternAtom(Display *, const char *, Bool) { return 1; }
int XSync(Display *, Bool) { return 1; }
// The first i965 target should not need a second pixmap.
// Keep the fake Display out of Xlib during both setup and teardown.
Pixmap XCreatePixmap(Display *, Drawable root, unsigned width, unsigned height, unsigned depth) {
    assert(root == 1 && width == 1920 && height == 1080 && depth == 24);
    ++backingCount;
    return 4;
}
GC XCreateGC(Display *, Drawable drawable, unsigned long mask, XGCValues *values) {
    assert(drawable == 4 && (mask & GCGraphicsExposures) && !values->graphics_exposures);
    return reinterpret_cast<GC>(&active);
}
int XFreeGC(Display *, GC gc) {
    assert(gc == reinterpret_cast<GC>(&active));
    return 1;
}
int XFreePixmap(Display *, Pixmap pixmap) {
    assert(pixmap == 4);
    --backingCount;
    return 1;
}
Status XGetWindowAttributes(Display *, Window, XWindowAttributes *attr) {
    attr->width = 1920;
    attr->height = 1180;
    attr->depth = 24;
    attr->root = 1;
    return 1;
}
Status XGetGeometry(Display *, Drawable, Window *root, int *, int *, unsigned *width,
                    unsigned *height, unsigned *border, unsigned *depth) {
    *root = 1;
    *width = 1920;
    *height = 1080;
    *border = 0;
    *depth = 24;
    return 1;
}
VADisplay vaGetDisplay(Display *d) { return d; }
VAStatus vaInitialize(VADisplay, int *major, int *minor) {
    ++active;
    *major = 1;
    *minor = 20;
    return VA_STATUS_SUCCESS;
}
VAStatus vaTerminate(VADisplay) { --active; return VA_STATUS_SUCCESS; }
const char *vaQueryVendorString(VADisplay) { return vendor; }
int av_hwdevice_ctx_init(AVBufferRef *) { return 0; }
int vaMaxNumEntrypoints(VADisplay) { return 4; }
VAStatus vaQueryConfigEntrypoints(VADisplay, VAProfile profile, VAEntrypoint *entries, int *n) {
    assert(profile == VAProfileHEVCMain);
    if (hevc == Hevc::Absent) return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    entries[0] = VAEntrypointEncSlice;
    entries[1] = VAEntrypointVLD;
    *n = hevc == Hevc::Decode ? 2 : 1;
    return VA_STATUS_SUCCESS;
}
VAStatus vaCreateImage(VADisplay, VAImageFormat *fmt, int w, int h, VAImage *image) {
    assert(!buffers && !maps && fmt->fourcc == VA_FOURCC_NV12);
    ++buffers;
    image->format = *fmt;
    image->num_planes = 2;
    image->width = w;
    image->height = h;
    image->pitches[0] = image->pitches[1] = 64;
    image->offsets[0] = 64;
    image->offsets[1] = 64 + h * 64;
    image->data_size = sizeof planes;
    return VA_STATUS_SUCCESS;
}
VAStatus vaDestroyImage(VADisplay, VAImageID) {
    assert(!maps && buffers == 1);
    --buffers;
    return VA_STATUS_SUCCESS;
}
VAStatus vaMapBuffer(VADisplay, VABufferID, void **data) {
    if (mapFailed) return VA_STATUS_ERROR_OPERATION_FAILED;
    assert(!maps && buffers == 1);
    ++maps;
    *data = planes;
    return VA_STATUS_SUCCESS;
}
VAStatus vaUnmapBuffer(VADisplay, VABufferID) {
    assert(maps == 1);
    --maps;
    return VA_STATUS_SUCCESS;
}
VAStatus vaGetImage(VADisplay, VASurfaceID, int, int, unsigned, unsigned, VAImageID) {
    return downloadFailed ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
}
VAStatus vaSyncSurface(VADisplay, VASurfaceID) { return VA_STATUS_SUCCESS; }
VAStatus vaPutSurface(VADisplay, VASurfaceID, Drawable target, short, short, unsigned short,
                      unsigned short, short, short, unsigned short, unsigned short,
                      VARectangle *, unsigned, unsigned) {
    ++presents;
    if (target == 3) return acceptViewer ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNKNOWN;
    assert(target == 4);
    return acceptBacking ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNIMPLEMENTED;
}
int XCopyArea(Display *, Drawable src, Drawable dst, GC, int, int, unsigned, unsigned, int, int) {
    assert(src == 4 && dst == 3);
    ++copies;
    return 1;
}
Status XSendEvent(Display *, Window win, Bool, long, XEvent *event) {
    assert(win == 2 && event->xclient.data.l[0] == 3);
    ++notices;
    return 1;
}
}

// Replace only the GPU backend. Exercise real selection, notification,
// geometry, teardown and same-frame fallback on the mocked VA device.
static int sessions, openedDri, draws, drawWidth, drawHeight;
static bool canOpen = true, canDraw = true, fenceLost = false, slow = false;
static bool filtered, refined;
static unsigned drawDelayUs;
static bool awaiting = false, previousLost = false;
static bool busy = false, pair = false, oldestLost = false;
static int finishes = 0;
namespace allplay {
struct Dri3Video::State {};
Dri3Video::Dri3Video() { ++sessions; }
Dri3Video::~Dri3Video() { assert(!awaiting && !pair); --sessions; }
bool Dri3Video::retireOldest() {
    assert(pair && awaiting);
    pair = false;
    if (oldestLost) awaiting = false;
    return !oldestLost;
}
bool Dri3Video::finish() {
    if (!awaiting) return true;
    pair = false;
    awaiting = false;
    ++finishes;
    return !previousLost;
}
bool Dri3Video::open(Display*, VADisplay, unsigned long root, int w, int h, bool) {
    assert(root == 1 && w == 1920 && h == 1080);
    ++openedDri;
    return canOpen;
}
Dri3Video::Result Dri3Video::present(const AVFrame& f, unsigned long target, int w, int h,
                                    bool linearChroma, bool overlap, VideoDetail detail, bool deferPrevious) {
    assert(!pair);
    pair = awaiting && deferPrevious && busy && canDraw;
    if (!pair && awaiting && !finish()) return Result::FenceFailed;
    assert(target == 3 && f.width >= w && f.height >= h);
    filtered = linearChroma;
    refined = detail == VideoDetail::Still;
    if (drawDelayUs) usleep(drawDelayUs);
    ++draws;
    drawWidth = w;
    drawHeight = h;
    if (fenceLost) return Result::FenceFailed;
    if (slow) usleep(35000);
    if (canDraw && overlap) {
        awaiting = true;
        return pair ? Result::QueuedPair : Result::Queued;
    }
    return canDraw ? Result::Presented : Result::ImportFailed;
}
}

int main() {
    unsetenv("ALLPLAY_COLOR");
    unsetenv("ALLPLAY_DRI3");
    unsetenv("ALLPLAY_CHROMA");
    unsetenv("ALLPLAY_DRI3_OVERLAP");
    auto probe = [](const char *drm, const char *va, bool usable) {
        driver = drm;
        vendor = va;
        NativeVideo output(1920, 1080);
        hevc = Hevc::Absent;
        assert(!output.supportsHevc());
        hevc = Hevc::EncodeOnly;
        assert(!output.supportsHevc());
        hevc = Hevc::Decode;
        assert(output.supportsHevc() == usable);
        assert(bool(output.device()) == usable);
    };
    setenv("ALLPLAY_RENDER", "software", 1);
    probe(intel, iHD, false);
    unsetenv("ALLPLAY_RENDER");
    probe(nullptr, iHD, false);
    probe("../../../bus/virtio/drivers/virtio_gpu", mesa, false);
    probe("../../../bus/pci/drivers/i915-test", i965, false);
    assert(!opened);
    probe(amd, mesa, true);
    probe(amd, iHD, false);
    probe(intel, mesa, false);
    probe(intel, nullptr, false);
    probe(intel, "Intel virtual driver", false);
    probe(intel, i965, true);
    probe(intel, iHD, true);
    assert(!active);

    // Some Intel drivers can decode but cannot present directly to X pixmaps.
    // Keep the device alive for hardware frame downloads after presentation fails.
    NativeVideo output(1920, 1080);
    assert(output.attach(2, 3));
    AVBufferRef frames{};
    AVFrame frame{};
    frame.format = AV_PIX_FMT_VAAPI;
    frame.hw_frames_ctx = &frames;
    frame.width = 1920;
    frame.height = 1080;
    assert(!output.present(&frame, true, false));
    assert(!output.present(&frame, true, false));
    assert(presents == 1 && output.device() && output.supportsHevc());
    assert(backingCount == 0);
    AVHWFramesContext context{};
    context.sw_format = AV_PIX_FMT_NV12;
    context.device_ctx = reinterpret_cast<AVHWDeviceContext*>(output.device()->data);
    frames.data = reinterpret_cast<uint8_t*>(&context);
    AVFrame raw{};
    frame.colorspace = AVCOL_SPC_BT709;
    assert(output.readback(&frame, 32, 16, raw));
    assert(raw.data[0] == planes + 64 && raw.data[1] == planes + 17 * 64);
    assert(raw.colorspace == AVCOL_SPC_BT709 && raw.linesize[0] == 64);
    assert(output.readback(&frame, 32, 16, raw) && maps == 1);
    assert(output.readback(&frame, 16, 8, raw) && raw.width == 16);
    mapFailed = true;
    assert(!output.readback(&frame, 32, 16, raw) && !maps && !buffers);
    mapFailed = false;
    downloadFailed = true;
    assert(!output.readback(&frame, 32, 16, raw) && !maps && !buffers);
    downloadFailed = false;
    assert(output.readback(&frame, 32, 16, raw));
    output.releaseReadback();
    assert(!maps && !buffers);
    vendor = i965;
    acceptViewer = acceptBacking = true;
    NativeVideo direct(1920, 1080);
    assert(direct.attach(2, 3) && direct.present(&frame, true, false));
    assert(presents == 2 && !copies && notices == 1 && !backingCount);
    // A restarted viewer may get the original XIDs. Use the backing drawable.
    assert(direct.attach(2, 3) && direct.present(&frame, true, false));
    assert(presents == 3 && copies == 1 && notices == 2);
    acceptViewer = false;
    NativeVideo fallback(1920, 1080);
    assert(fallback.attach(2, 3) && fallback.present(&frame, true, false));
    assert(presents == 5 && copies == 2 && notices == 3);
    assert(fallback.present(&frame, true, false) && presents == 6 && copies == 3);
    assert(!openedDri); // Other VA devices must not enter the import path.
    acceptViewer = true;
    NativeVideo gpu(1920, 1080);
    context.device_ctx = reinterpret_cast<AVHWDeviceContext*>(gpu.device()->data);
    NativeVideo::Timings time{};
    const int submitted = notices;
    assert(gpu.attach(2, 3) && gpu.present(&frame, true, false, 0, &time));
    assert(time.dri3 && sessions == 1 && openedDri == 1 && draws == 1 && presents == 6);
    assert(!filtered && !time.linearChroma); // Unknown chroma position
    assert(drawWidth == 1920 && drawHeight == 1080 && notices == submitted + 1);
    frame.chroma_location = AVCHROMA_LOC_LEFT;
    assert(gpu.present(&frame, true, true, 0, &time) && filtered && time.linearChroma);
    assert(drawWidth == 1180 && drawHeight == 1020);
    frame.width = 1188;
    frame.height = 1028;
    assert(gpu.present(&frame, true, true));
    assert(drawWidth == 1180 && drawHeight == 1020 && draws == 3 && openedDri == 1);
    gpu.releaseSession();
    assert(!sessions);
    frame.width = 1920;
    frame.height = 1080;
    canDraw = false;
    assert(gpu.present(&frame, true, false, 0, &time));
    assert(!time.dri3 && openedDri == 2 && draws == 4 && !sessions && presents == 7);
    assert(notices == submitted + 4);
    assert(gpu.present(&frame, true, false) && openedDri == 2 && presents == 8);
    canOpen = false;
    assert(gpu.attach(2, 3) && gpu.present(&frame, true, false));
    assert(!sessions && openedDri == 3 && draws == 4 && presents == 9);
    canDraw = canOpen = true;
    setenv("ALLPLAY_DRI3", "0", 1);
    assert(gpu.attach(2, 3) && gpu.present(&frame, true, false));
    unsetenv("ALLPLAY_DRI3");
    setenv("ALLPLAY_COLOR", "565", 1);
    assert(gpu.attach(2, 3) && gpu.present(&frame, true, false));
    unsetenv("ALLPLAY_COLOR");
    assert(openedDri == 3 && presents == 11);
    assert(gpu.attach(2, 3) && gpu.present(&frame, true, false) && sessions == 1);
    // Simulate a fence timeout with an actual refcounted FFmpeg frame.
    AVFrame* pending = av_frame_alloc();
    assert(pending);
    pending->format = frame.format;
    pending->width = frame.width;
    pending->height = frame.height;
    pending->hw_frames_ctx = av_buffer_alloc(sizeof context);
    pending->buf[0] = av_buffer_alloc(1);
    assert(pending->hw_frames_ctx && pending->buf[0]);
    std::memcpy(pending->hw_frames_ctx->data, &context, sizeof context);
    fenceLost = true;
    assert(gpu.present(pending, true, false) && !sessions);
    assert(av_buffer_get_ref_count(pending->buf[0]) == 2);
    gpu.detach();
    assert(av_buffer_get_ref_count(pending->buf[0]) == 2);
    gpu.releaseSession();
    assert(av_buffer_get_ref_count(pending->buf[0]) == 1);
    // Only a fixed pool and an already primed, single-output renderer
    // may hand off one outstanding draw. Retain its exact input on failure.
    fenceLost = false;
    auto* pool = reinterpret_cast<AVHWFramesContext*>(pending->hw_frames_ctx->data);
    pool->initial_pool_size = 8;
    setenv("ALLPLAY_DRI3_OVERLAP", "0", 1);
    assert(gpu.attach(2, 3));
    assert(gpu.present(pending, true, false) && gpu.present(pending, true, false) && !awaiting);
    unsetenv("ALLPLAY_DRI3_OVERLAP"); // Default automatic mode
    assert(gpu.attach(2, 3));
    gpu.prewarm(false);
    pending->chroma_location = AVCHROMA_LOC_LEFT;
    drawDelayUs = 35000; // Lazy driver initialization even after prewarm.
    assert(gpu.present(pending, true, false, 0, &time) && time.dri3 && !time.queued && filtered);
    drawDelayUs = 0;
    assert(gpu.present(pending, false, false, 0, &time) && !time.queued && filtered);
    pool->initial_pool_size = 0;
    assert(gpu.present(pending, true, false, 0, &time) && !time.queued);
    pool->initial_pool_size = 8;
    assert(gpu.present(pending, true, false, 0, &time) && time.queued && awaiting);
    assert(av_buffer_get_ref_count(pending->buf[0]) == 2);
    assert(gpu.present(pending, true, true, 0, &time) && time.queued && finishes == 1);
    assert(av_buffer_get_ref_count(pending->buf[0]) == 2);
    gpu.idle();
    assert(finishes == 2 && av_buffer_get_ref_count(pending->buf[0]) == 1);
    gpu.prewarm(true);
    auto heartbeat = [&] {
        return gpu.present(pending, false, false, 0, &time, CARPLAY_CODEC_HEVC, true);
    };
    assert(heartbeat() && !refined);
    assert(heartbeat() && refined && awaiting);
    const int cached = draws;
    assert(heartbeat() && draws == cached && !awaiting && finishes == 3);
    assert(heartbeat() && draws == cached && !awaiting && finishes == 3);
    assert(gpu.present(pending, true, false, 0, &time, CARPLAY_CODEC_HEVC, true));
    assert(!refined && time.queued && draws == cached+1);
    assert(gpu.present(pending, false, false) && !refined && !awaiting);
    gpu.idle();
    gpu.prewarm(true);
    assert(gpu.present(pending, true, false) && gpu.present(pending, true, false) && awaiting);
    AVFrame* current = av_frame_clone(pending);
    assert(current);
    av_buffer_unref(&current->buf[0]);
    current->buf[0] = av_buffer_alloc(1);
    assert(current->buf[0]);
    previousLost = true;
    assert(gpu.present(current, true, false, 0, &time) && !time.dri3 && !time.queued);
    assert(finishes == 5 && av_buffer_get_ref_count(pending->buf[0]) == 2);
    assert(av_buffer_get_ref_count(current->buf[0]) == 2);
    gpu.detach();
    assert(gpu.attach(2, 3) && gpu.present(&frame, true, false, 0, &time) && !time.dri3);
    assert(av_buffer_get_ref_count(pending->buf[0]) == 2);
    assert(av_buffer_get_ref_count(current->buf[0]) == 2);
    gpu.releaseSession();
    assert(av_buffer_get_ref_count(current->buf[0]) == 1);
    assert(av_buffer_get_ref_count(pending->buf[0]) == 1);
    previousLost = false;
    assert(gpu.present(pending, true, false) && gpu.present(pending, true, false) && awaiting);
    gpu.detach();
    assert(finishes == 6 && av_buffer_get_ref_count(pending->buf[0]) == 1);
    // A slow HEVC render may hold two *different* inputs, but only until
    // their own target is needed. H.264 keeps the old one-fence behavior.
    auto submit = [&](AVFrame* f, CarplayCodec codec = CARPLAY_CODEC_HEVC) {
        return gpu.present(f, true, false, 0, &time, codec);
    };
    auto refs = [](AVFrame* f) { return av_buffer_get_ref_count(f->buf[0]); };
    busy = true;
    assert(gpu.attach(2, 3));
    gpu.prewarm(true);
    assert(submit(pending) && !time.queued);
    assert(submit(pending) && time.queued && !time.deferred);
    assert(submit(current) && time.deferred && pair && refs(pending)==2 && refs(current)==2);
    assert(submit(pending) && time.deferred && refs(pending)==2 && refs(current)==2);
    assert(submit(current, CARPLAY_CODEC_H264) && !time.deferred && !pair);
    assert(refs(pending)==1 && refs(current)==2);
    assert(submit(pending) && time.deferred && pair);
    gpu.idle();
    assert(!pair && refs(pending)==1 && refs(current)==1);
    gpu.prewarm(false);
    assert(submit(pending) && submit(current) && submit(pending) && !time.deferred);
    gpu.idle();
    gpu.prewarm(true);
    assert(submit(pending) && submit(current) && submit(pending) && pair);
    oldestLost = true;
    const int beforeTimeout = draws;
    assert(submit(current) && !time.dri3 && !time.deferred && draws==beforeTimeout);
    gpu.detach();
    assert(refs(pending)==2 && refs(current)==2);
    gpu.releaseSession();
    assert(refs(pending)==1 && refs(current)==1);
    oldestLost = false;
    assert(gpu.attach(2,3) && submit(pending) && submit(current) && submit(pending) && pair);
    previousLost = true;
    gpu.detach();
    assert(refs(pending)==2 && refs(current)==2);
    gpu.releaseSession();
    assert(refs(pending)==1 && refs(current)==1);
    previousLost = busy = false;
    av_frame_free(&current);
    unsetenv("ALLPLAY_DRI3_OVERLAP");
    av_frame_free(&pending);
    assert(!sessions);
    // Three consecutive slow submissions switch the *next* frame. A fast
    // submission in between must cancel the previous streak.
    fenceLost = false;
    assert(gpu.attach(2, 3) && gpu.present(&frame, true, false));
    for (bool late : {true, true, false, true, true, true}) {
        slow = late;
        assert(gpu.present(&frame, true, false, 0, &time) && time.dri3);
    }
    assert(!sessions && gpu.present(&frame, true, false, 0, &time) && !time.dri3);
    // An expensive filter first drops to native point sampling on the same
    // GPU. No VA fallback, lost frame or extra context is needed.
    slow = false;
    assert(gpu.attach(2, 3) && gpu.present(&frame, true, false) && filtered);
    drawDelayUs = 35000;
    assert(gpu.present(&frame, true, false, 0, &time) && filtered);
    drawDelayUs = 0;
    const auto previous = openedDri;
    assert(gpu.present(&frame, true, false, 0, &time) && time.dri3 && !time.linearChroma);
    assert(!filtered && openedDri == previous);
    assert(gpu.present(&frame, true, true, 0, &time) && time.linearChroma && filtered);
    assert(gpu.present(&frame, true, false, 0, &time) && !time.linearChroma && !filtered);
    gpu.releaseSession();
    assert(gpu.present(&frame, true, false) && filtered);
    setenv("ALLPLAY_CHROMA", "nearest", 1);
    assert(gpu.attach(2, 3) && gpu.present(&frame, true, false) && !filtered);
    setenv("ALLPLAY_RENDER", "download", 1);
    NativeVideo download(1920, 1080);
    assert(download.device() && download.supportsHevc() && !download.attach(2, 3));
}
