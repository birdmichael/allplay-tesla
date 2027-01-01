// Native receiver for the CarPlayView dynamic frame protocol.
// AllPlay owns the network/decoder threads. Only the pump writes stdout.
#define CARPLAY_CONTROLS_CAIRO
#include "frame_transport.h"
#include "update_client.h"
#include "session_cards.h"
#ifdef ALLPLAY_WIRED
#include "wired/wired_manager.h"
#include "notices.h"
#include "media_panel/media_panel.h"
#endif
#include "cover_art.h"
#include <ctime>
#include "airplay/server.h"
#include "airplay/video_stream.h"
#include "receiver_touch.h"
#include "adapter_address.h"
#include "app_icon.h"
#include "receiver_status.h"
#include "assist_display.h"
#include "mfi_channel.h"
#include "../rootd/rootd_iap2.h"
#include "vehicle_inputs.h"
#ifdef ALLPLAY_PARK_VIDEO
#include "dlna_service.h"
#include "park_display.h"
#include "park_proxy.h"
#include "park_routes.h"
#endif
#include "audio_output.h"
#include "microphone.h"
#include "native_video.h"
#include "nv12_rgb565.h"
#include "nv12_bgr0.h"
#include "video_pacing.h"
#include "playback_guard.h"
#include "video_quality.h"
#include "video_metrics.h"
#include "media/ffmpeg_decoder.h"
#include "posix/posix.h"
extern "C" {
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef ALLPLAY_RECEIVER_TOUCH_TEST
#include <filesystem>
#endif
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace allplay::posix {
// The POSIX factory table requires this symbol. Discovery is disabled.
std::unique_ptr<core::IMdnsAdvertiser> makeMdnsAdvertiser() { return {}; }
}

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Receiver = core::airplay::Receiver;
using Frame = std::shared_ptr<AVFrame>;
volatile sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }

using Rect = allplay::TouchRect;

// The stream and the HID descriptor share one coordinate system. The
// iPhone can lay out a smaller view inside it without changing the DPI.
constexpr Rect nativeContent{0, 0, CARPLAY_WIDE, CARPLAY_NATIVE_WIDE_HEIGHT};
// The phone lays out an extra eight pixels on the right and bottom. The
// local viewport and its touch range stay at 1180x1020, with no resampling.
constexpr Rect splitContent{0, 0, CARPLAY_SPLIT_WIDTH, CARPLAY_SPLIT_HEIGHT};
static_assert(splitContent.w <= nativeContent.w && splitContent.h <= nativeContent.h);

bool compactFrame(const AVFrame& f) {
    return carplay_split_frame_size(f.width, f.height);
}

struct Picture {
    Frame frame;
    uint64_t number = 0;
    Clock::time_point decoded;
    bool error = false;
    uint64_t source = 0;
    bool split = false;
    CarplayCodec codec = CARPLAY_CODEC_UNKNOWN;
};

class Video final : public core::IVideoOutput {
    using Decoder = allplay::FfmpegVideoDecoder;
    std::mutex decoderMutex, pictureMutex;
    Decoder decoder;
    Picture latest;
    bool splitArea = false; // decoderMutex, applied to the next decoded picture
    unsigned headersLogged = 0;
    bool needKeyFrame = false;

    void notify() {
        // A slow viewer can skip frames but must never block the decoder.
        eventfd_write(ready, 1);
    }
    // A source can be replaced and already have a new frame by the next
    // pump iteration. Do not carry contacts across that boundary.
    void invalidate(bool error = false) {
        latest.frame.reset();
        latest.error = error;
        ++latest.source;
        notify();
    }
public:
    std::atomic<uint64_t> received{0};
    // Never block the UI or audio pump on a wedged decoder. The next
    // input consumes this request on the decoder's own thread.
    std::atomic<bool> rebuildChain{false};
    const int ready = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    explicit Video(const NativeVideo& output) {
        decoder.setHardwareDevice(output.device(), output.supportsHevc());
        std::fprintf(stderr, "AllPlay screen HEVC available=%d\n", int(decoder.canDecodeHevc()));
    }
    ~Video() override { if (ready >= 0) close(ready); }
    HevcStatus hevcStatus() const override { return decoder.hevcStatus(); }

    void requestSoftware(uint64_t source) {
        std::lock_guard<std::mutex> lock(decoderMutex);
        std::lock_guard<std::mutex> publish(pictureMutex);
        if (source != latest.source) return; // A new configuration superseded the failed picture.
        decoder.fallbackToSoftware();
        needKeyFrame = true;
        invalidate();
    }
    void viewArea(float codedWidth, float codedHeight, float x, float y,
                  float width, float height) override {
        std::lock_guard<std::mutex> lock(decoderMutex);
        // The phone can round the reported area by a pixel in either direction.
        auto matches = [&](Rect area) {
            return std::abs(x) < .5f && std::abs(y) < .5f &&
                   std::abs(width - area.w) <= 1.f && std::abs(height - area.h) <= 1.f;
        };
        const bool split = matches(splitContent);
        // Keep the last confirmed endpoint through animation (1764x1067),
        // empty geometry and unrelated rectangles.
        if (!split && !matches(nativeContent)) return;
        if (split != splitArea || headersLogged < 4) {
            ++headersLogged;
            std::fprintf(stderr, "AllPlay viewArea header coded=%.6gx%.6g rect=%.6gx%.6g+%.6g+%.6g\n",
                         codedWidth, codedHeight, width, height, x, y);
        }
        splitArea = split;
    }
    void configure(core::VideoCodec codec, int, int, const std::vector<uint8_t>& data) override {
        std::lock_guard<std::mutex> lock(decoderMutex);
        needKeyFrame = false;
        rebuildChain=false;
        auto action = decoder.configure(codec, data);
        std::lock_guard<std::mutex> publish(pictureMutex);
        if (action == Decoder::Action::Unchanged && !latest.error) return;
        invalidate(action == Decoder::Action::Failed && hevcStatus() != HevcStatus::RetryH264);
    }
    bool feedAnnexB(const uint8_t* bytes, size_t length) override {
        return feedAnnexBTimed(bytes, length, AV_NOPTS_VALUE, 0);
    }
    bool feedAnnexBTimed(const uint8_t* bytes, size_t length, int64_t ptsUs, int64_t arrivalUs) override {
        std::lock_guard<std::mutex> lock(decoderMutex);
        ++received;
        if (rebuildChain.exchange(false)) {
            decoder.reset();
            if (!core::airplay::ScreenStream::isRandomAccess(decoder.codec(), bytes, length))
                return false;
        }
        if (needKeyFrame) {
            needKeyFrame = false;
            return false; // Request an IDR for the new decoder's reference chain.
        }
        bool copied = true;
        bool ok = decoder.decode(bytes, length, [&](const AVFrame* input) {
            Frame ref(av_frame_clone(input), [](AVFrame* f) { av_frame_free(&f); });
            if (!ref) { copied = false; return; }
            const bool split = compactFrame(*ref) || (splitArea &&
                int64_t(ref->width) * nativeContent.h == int64_t(ref->height) * nativeContent.w);
            std::lock_guard<std::mutex> publish(pictureMutex);
            if (latest.frame && (latest.frame->width != ref->width ||
                latest.frame->height != ref->height || latest.frame->format != ref->format ||
                latest.split != split))
                ++latest.source;
            // Keep the codec with this picture, even if a new configuration
            // arrives before the presentation thread submits it.
            latest = {std::move(ref), latest.number + 1, Clock::now(), false, latest.source, split,
                      decoder.codec() == core::VideoCodec::HEVC ? CARPLAY_CODEC_HEVC : CARPLAY_CODEC_H264};
            notify();
        }, ptsUs, arrivalUs);
        return ok && copied;
    }
    void reset() override {
        std::lock_guard<std::mutex> lock(decoderMutex);
        decoder.reset(); // Reference-chain recovery may keep the displayed picture.
    }
    void flush() override {
        std::lock_guard<std::mutex> lock(decoderMutex);
        rebuildChain=false;
        splitArea = false;
        headersLogged = 0;
        needKeyFrame = false;
        decoder.reset();
        std::lock_guard<std::mutex> publish(pictureMutex);
        invalidate();
    }
    Picture snapshot() {
        std::lock_guard<std::mutex> lock(pictureMutex);
        return latest;
    }
};

constexpr int nativeMaxFps = allplay::VideoPacing::hz;

int64_t micros(Clock::time_point time) {
    return std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
}

static bool pacingEnabled() {
    const char* mode = std::getenv("ALLPLAY_PACING");
    return !mode || std::strcmp(mode, "off") != 0;
}

static bool pipeFlagEnabled(const char* name) {
    const char* value = std::getenv(name);
    return value && !std::strcmp(value, "1");
}

static int displayDpi() {
    // Reference display (DisplayPort-0): 1920x1200 in 330x206 mm. Tune the physical
    // dimensions independently of the video resolution and touch descriptor.
    const char* value = std::getenv("ALLPLAY_DISPLAY_DPI");
    if (value) {
        char* end = nullptr;
        long dpi = std::strtol(value, &end, 10);
        if (!*end && dpi >= 100 && dpi <= 240) return int(dpi);
        std::fputs("Ignoring invalid ALLPLAY_DISPLAY_DPI (expected 100..240)\n", stderr);
    }
    return 148;
}

static unsigned millimetres(int pixels, int dpi) {
    return (pixels * 254 + 5 * dpi) / (10 * dpi);
}

// A phone that still sends a previous aspect ratio must not be stretched
// across the wide canvas. Use the same bounds for painting and input.
static Rect fitPhoneVideo(const AVFrame& frame) {
    constexpr int width = nativeContent.w, height = nativeContent.h;
    int w = width, h = height;
    if (int64_t(frame.width) * height > int64_t(frame.height) * width)
        h = std::max(1, int((int64_t(frame.height) * width + frame.width / 2) / frame.width));
    else
        w = std::max(1, int((int64_t(frame.width) * height + frame.height / 2) / frame.height));
    return {(width - w) / 2, (height - h) / 2, w, h};
}

enum class Page { Waiting, Connecting, Video, Error };

// The AllPlay launcher icon, centered on a whole pixel to stay sharp.
static void appMark(cairo_t *c, int x, int y) {
    // cairo only reads the pixels of a source surface.
    auto *data = reinterpret_cast<unsigned char*>(const_cast<uint32_t*>(app_icon));
    auto *icon = cairo_image_surface_create_for_data(data, CAIRO_FORMAT_ARGB32,
                                                     APP_ICON_SIZE, APP_ICON_SIZE, APP_ICON_SIZE * 4);
    cairo_set_source_surface(c, icon, x - APP_ICON_SIZE / 2, y - APP_ICON_SIZE / 2);
    cairo_paint(c);
    cairo_surface_destroy(icon);
}

static bool darkPage = false, pausedPage = false;
static void statusPage(cairo_t *c, Page page, int x, int y) {
    if (darkPage) cairo_set_source_rgb(c, .08,.09,.10);
    else cairo_set_source_rgb(c, 1, 1, 1);
    cairo_paint(c);
    if (page == Page::Waiting) y -= 65;
    appMark(c, x, y - 106);
    if (darkPage) cairo_set_source_rgb(c, .94,.95,.96);
    else cairo_set_source_rgb(c, .12, .14, .16);
    carplay_label(c, pausedPage ? "已暂停自动连接" : page == Page::Error ? "无法显示投屏画面" :
                     page == Page::Connecting ? "正在连接 iPhone" : "等待 iPhone 连接",
                  x, y + 54, 64, true);
    if (darkPage) cairo_set_source_rgb(c, .73,.76,.80);
    else cairo_set_source_rgb(c, .35, .39, .43);
    carplay_label(c, pausedPage ? "在「手机连接」中恢复自动连接" : page == Page::Error ? "请断开后重新连接" :
                     page == Page::Connecting ? "请保持蓝牙和无线局域网开启" :
                     "已配对的 iPhone 会自动连接", x, y + 137, 36, false);
    if (page != Page::Waiting || pausedPage) return;
    cairo_set_source_rgb(c, .86, .89, .91);
    cairo_rectangle(c, x - 420, y + 206, 840, 2);
    cairo_fill(c);
    cairo_set_source_rgb(c, .02, .47, .35);
    carplay_label(c, "首次配对", x, y + 270, 33, true);
    if (darkPage) cairo_set_source_rgb(c, .73,.76,.80);
    else cairo_set_source_rgb(c, .23, .26, .30);
    carplay_label(c, "打开 iPhone 蓝牙设置，再到 " BM_CARPLAY_NAME " 的「手机连接」中配对",
                  x, y + 334, 30, false);
}

struct Canvas {
    SwsContext* scaler = nullptr;
    bool fastLogged = false;
    int loggedFastSrcW = 0, loggedFastSrcH = 0, loggedFastOutW = 0, loggedFastOutH = 0;
    std::vector<uint8_t> bytes, scaled;
    size_t offset = 0;
    uint8_t* shared = carplay_map_frames(true, nullptr);
    int epoch = -1;
    unsigned freeSlots = 0;
    unsigned sharedFrames = 0, colorFrames = 0;
    bool adaptive = false;
    allplay::VideoQuality quality;
    AVColorSpace matrix = AVCOL_SPC_UNSPECIFIED;
    AVColorRange range = AVCOL_RANGE_UNSPECIFIED;

    void slotEvent(int viewer, int slot) {
        if (!shared || viewer < 0 || viewer >= CARPLAY_EPOCHS) return;
        if (slot == CARPLAY_SLOTS_READY || slot == CARPLAY_COLOR_READY) {
            adaptive = slot == CARPLAY_COLOR_READY;
            quality = {};
            epoch = viewer;
            freeSlots = CARPLAY_ALL_SLOTS;
        } else if (epoch == viewer && (slot == CARPLAY_COLOR_DONE || slot == CARPLAY_COLOR_OFF)) {
            quality.finish(micros(Clock::now()));
            if (slot == CARPLAY_COLOR_OFF) adaptive = false;
            freeSlots = CARPLAY_ALL_SLOTS;
        } else if (epoch == viewer && slot == CARPLAY_STATUS_DONE) {
            freeSlots = CARPLAY_ALL_SLOTS;
        } else if (epoch == viewer && slot >= 0 && slot < CARPLAY_SLOT_COUNT) {
            freeSlots |= 1u << slot;
        }
    }
    Rect image;
    int sourceWidth = 0, sourceHeight = 0;
    int sourceFormat = AV_PIX_FMT_NONE;
    AVPixelFormat destFormat = AV_PIX_FMT_NONE;
    ~Canvas() {
        sws_freeContext(scaler);
        if (shared) munmap(shared, CARPLAY_SHARED_BYTES);
    }

    bool render(Page page, const AVFrame* f, bool split, uint32_t flags, int64_t readbackStart = 0) {
        const bool compact = pipeFlagEnabled("ALLPLAY_COMPACT_PIPE");
        const bool crop = compact && page == Page::Video && split;
        const auto now = micros(Clock::now());
        const bool fitsCrop = !crop || (f && f->width >= CARPLAY_NARROW && f->height >= CARPLAY_HEIGHT);
        const bool color = page == Page::Video && adaptive && fitsCrop &&
                           freeSlots == CARPLAY_ALL_SLOTS && quality.active(now);
        const bool rgb565 = page == Page::Video && !color && pipeFlagEnabled("ALLPLAY_PIXEL_565");
        const int pixelBytes = rgb565 ? 2 : 4;
        const int width = crop ? CARPLAY_NARROW : nativeContent.w;
        const int height = crop ? CARPLAY_HEIGHT : nativeContent.h;
        const size_t payload = carplay_payload_bytes(nativeContent.w, true, compact, split,
                                                     rgb565, page != Page::Video);
        // The original pipe remains the fallback under backpressure. Never
        // overwrite a slot while Xlib is still copying it in the viewer.
        const bool sharedStatus = page != Page::Video && flags == CARPLAY_STATUS_FRAME &&
                                  freeSlots == CARPLAY_ALL_SLOTS;
        const int slot = sharedStatus || color ? 0 : (rgb565 && freeSlots ? __builtin_ctz(freeSlots) : -1);
        const unsigned wireWidth = color ? unsigned(epoch + 1) :
                                   slot < 0 ? nativeContent.w : carplay_shared_width(epoch, slot);
        const unsigned tag = wireWidth | (split ? CARPLAY_SPLIT_FRAME : 0) | flags;
        // Retire the initial 8 MiB pipe page on the first shared upload.
        if (slot >= 0 && bytes.capacity() > CARPLAY_SLOT_BYTES + 4)
            std::vector<uint8_t>().swap(bytes);
        bytes.resize(slot < 0 ? 4 + payload : 4);
        for (int i = 0; i < 4; ++i) bytes[i] = uint8_t(tag >> (8*i));
        offset = 0;
        image = {};
        uint8_t* pixels = bytes.data()+4;
        if (slot >= 0) {
            pixels = shared + slot * CARPLAY_SLOT_BYTES;
            if (sharedStatus) freeSlots = 0;
            else {
                if (color) {
                    freeSlots = 0;
                    quality.begin(readbackStart ? readbackStart : now);
                    ++colorFrames;
                } else freeSlots &= ~(1u << slot);
                ++sharedFrames;
            }
        }
        if (page != Page::Video) {
            if (!scaled.empty()) std::vector<uint8_t>().swap(scaled);
            auto* surface = cairo_image_surface_create_for_data(pixels, CAIRO_FORMAT_RGB24,
                                                                 width, height, width*4);
            auto* c = cairo_create(surface);
            statusPage(c, page, width/2, height/2);
            bool ok = cairo_status(c) == CAIRO_STATUS_SUCCESS;
            cairo_destroy(c);
            cairo_surface_flush(surface);
            cairo_surface_destroy(surface);
            return ok;
        }
        if (!f || f->width <= 0 || f->height <= 0) return false;
        // A lower-resolution 16:9 source still uses full-canvas coordinates.
        // Scale it before cropping so the wire length and touch mapping agree.
        const bool sourceCrop = crop && f->width >= width && f->height >= height;
        const bool scaleSplit = crop && !sourceCrop;
        image = sourceCrop ? Rect{0, 0, width, height} :
                compactFrame(*f) ? Rect{0, 0, f->width, f->height} : fitPhoneVideo(*f);
        const int srcW = sourceCrop ? width : f->width;
        const int srcH = sourceCrop ? height : f->height;
        if (!scaleSplit && (image.w != width || image.h != height))
            std::memset(pixels, 0, payload);
        if ((rgb565 || color) && f->format == AV_PIX_FMT_NV12 &&
            image.w == srcW && image.h == srcH && image.x == 0 && image.y == 0 && !scaleSplit) {
            if (color) {
                nv12ToBgr0(pixels, width * 4, f->data[0], f->linesize[0],
                           f->data[1], f->linesize[1], srcW, srcH,
                           f->colorspace == AVCOL_SPC_BT709, f->color_range == AVCOL_RANGE_JPEG);
            } else {
                allplay_nv12_to_rgb565(pixels, width * 2, f->data[0], f->linesize[0],
                                       f->data[1], f->linesize[1], srcW, srcH,
                                       f->colorspace == AVCOL_SPC_BT709, f->color_range == AVCOL_RANGE_JPEG);
            }
            if (!fastLogged || loggedFastSrcW != f->width || loggedFastSrcH != f->height ||
                loggedFastOutW != width || loggedFastOutH != height) {
                std::fprintf(stderr, "AllPlay video source=%dx%d content=%dx%d+0+0 format=nv12-fast crop=%d\n",
                             f->width, f->height, width, height, int(crop));
                fastLogged = true;
                loggedFastSrcW = f->width;
                loggedFastSrcH = f->height;
                loggedFastOutW = width;
                loggedFastOutH = height;
            }
            if (split) image = nativeContent;
            return true;
        }
        uint8_t* target = pixels;
        int strideWidth = width;
        if (scaleSplit) {
            scaled.resize(size_t(nativeContent.w) * nativeContent.h * pixelBytes);
            if (image.w != nativeContent.w || image.h != nativeContent.h)
                std::memset(scaled.data(), 0, scaled.size());
            target = scaled.data();
            strideWidth = nativeContent.w;
        }
        const AVPixelFormat dstFormat = rgb565 ? AV_PIX_FMT_RGB565LE : AV_PIX_FMT_BGR0;
        if (!scaler || sourceWidth != srcW || sourceHeight != srcH ||
            sourceFormat != f->format || destFormat != dstFormat ||
            matrix != f->colorspace || range != f->color_range) {
            matrix = f->colorspace;
            range = f->color_range;
            sourceWidth = srcW;
            sourceHeight = srcH;
            sourceFormat = f->format;
            destFormat = dstFormat;
            scaler = sws_getCachedContext(scaler, sourceWidth, sourceHeight, AVPixelFormat(sourceFormat),
                                          image.w, image.h, destFormat, SWS_BILINEAR,
                                          nullptr, nullptr, nullptr);
            if (!scaler) return false;
            // Preserve explicitly signalled YUV transfer range and matrix.
            const int* coefficients = sws_getCoefficients(matrix == AVCOL_SPC_BT709 ? SWS_CS_ITU709
                                                                                  : SWS_CS_DEFAULT);
            sws_setColorspaceDetails(scaler, coefficients, range == AVCOL_RANGE_JPEG,
                                     coefficients, 1, 0, 1 << 16, 1 << 16);
            std::fprintf(stderr, "AllPlay video source=%dx%d content=%dx%d+%d+%d format=%s\n",
                         f->width, f->height, image.w, image.h, image.x, image.y,
                         rgb565 ? "rgb565" : "bgr0");
        }
        uint8_t* out[4] = {target + (image.y*strideWidth + image.x)*pixelBytes};
        int stride[4] = {strideWidth*pixelBytes};
        if (sws_scale(scaler, f->data, f->linesize, 0, srcH, out, stride) != image.h)
            return false;
        if (scaleSplit) {
            for (int row = 0; row < height; ++row)
                std::memcpy(pixels + row * width * pixelBytes, target + row * stride[0], width * pixelBytes);
        }
        // The viewer already mapped both touch slots into the full HID space.
        if (split) image = nativeContent;
        return true;
    }
};

struct ViewAreas {
    bool requested = false, sent = false;
    bool active = false, sawSplitGeometry = false, ackSplit = false;
    uint64_t generation = 0, atRequest = 0;
    unsigned attempts = 0;
    Clock::time_point lastRequest{};

    void viewport(int w, int h) {
        // Ignore transient widths while QtCar animates the app window.
        if (w == CARPLAY_NARROW && h == CARPLAY_HEIGHT) requested = true;
        if (w == nativeContent.w) requested = false;
    }

    void sync(Receiver& rx, const Picture& pic, bool video) {
        const auto current = rx.controlsGeneration();
        if (generation != current) {
            generation = current;
            sent = false; // initialViewArea = 0 on every new session
            sawSplitGeometry = ackSplit = false;
            lastRequest = {};
            attempts = 0;
        }
        // A temporary decoder gap must not forget the last request. Only
        // video frames carry an area tag, never a waiting or error page.
        if (video && pic.split) sawSplitGeometry = true;
        active = video && (sawSplitGeometry ? pic.split : ackSplit);
        if (!video || !current) return;
        const auto now = Clock::now();
        if (sent == requested) {
            if (active == requested) {
                attempts = 0;
                return;
            }
            if (attempts) {
                const auto elapsed = now - lastRequest;
                if (elapsed < 60ms || attempts > 2) return;
                // Some senders acknowledge and redraw inside the same coded
                // canvas without reporting a matching VideoConfig rectangle.
                // Wait past the animation and for a post-request picture.
                const int reply = rx.viewAreaReply(current);
                const bool capable = rx.phoneSupportsViewAreas();
                if (!sawSplitGeometry && capable && reply == 1 && pic.number > atRequest &&
                    int64_t(pic.frame->width) * nativeContent.h ==
                    int64_t(pic.frame->height) * nativeContent.w) {
                    active = ackSplit = requested;
                    attempts = 0;
                    std::fprintf(stderr, "AllPlay viewArea confirmed by reply index=%d\n", int(sent));
                    return;
                }
                if (elapsed < 1500ms) return;
                if (attempts == 2 || reply < 0) {
                    std::fprintf(stderr, "AllPlay viewArea unconfirmed index=%d support=%d reply=%d\n",
                                 int(sent), int(capable), reply);
                    attempts = 3;
                    return;
                }
            }
        } else {
            attempts = 0;
        }
        if (!rx.updateViewArea(current, requested ? 1 : 0)) return;
        sent = requested;
        atRequest = pic.number;
        lastRequest = now;
        std::fprintf(stderr, "AllPlay viewArea request index=%d attempt=%u\n", int(sent), ++attempts);
    }
};

struct Pump {
    Receiver& wireless;
    Video& video;
    NativeVideo& output;
    allplay::VehicleInputs &inputs;
#ifdef ALLPLAY_PARK_VIDEO
    allplay::ParkDisplay &park;
#endif
    Receiver *current = &wireless;
#ifdef ALLPLAY_WIRED
    allplay::wired::WiredManager *wired = nullptr;
    allplay::media_panel::MediaPanelBridge *panel = nullptr;
    std::atomic<int> *pendingKey = nullptr;
    uint64_t publishedMusic = 0;
    bool wiredFrame = false;
    Clock::time_point wiredDeadline{};
    uint64_t panelGeneration = 0;
#endif
    allplay::TouchInput touch{};
    const bool pacing = pacingEnabled();
    allplay::VideoPacing pacer{};
    allplay::VideoMetrics metrics{};
    const bool nativeTags = pipeFlagEnabled("ALLPLAY_RAW_TIMING");
    // Older supervisors validate all 16 low bits as the frame width.
    const bool decoderTags = nativeTags && pipeFlagEnabled("ALLPLAY_RAW_DECODER");
    const bool codecTags = decoderTags && pipeFlagEnabled("ALLPLAY_RAW_CODEC");
    bool rawTiming = false;
    int64_t arrival = 0, outputStart = 0, pipeStart = 0;
    int64_t dbgDownloadUs = 0, dbgConvertUs = 0, dbgDownloadDoneUs = 0;
    unsigned dbgRenderCount = 0;
    ViewAreas areas{};
    Canvas canvas{};
    std::string input{};
    unsigned layout = 1, rendering = 0;
    Page rendered = Page::Waiting;
    bool renderedSplit = false;
    uint64_t frame = 0, first = 0, written = 0;
    long long age = 0;
    Clock::time_point refresh{}, decoded{};
    bool measure = false;

    static_assert(sizeof(DriveStatus) <= DRIVE_SPEED_OFFSET);
    int dashboard = drive_fd();
    Clock::time_point nextSpeed{};
    allplay::AssistDisplay assist{};
    unsigned artRevision = 0;
    allplay::DisplayPolicy display{};
    allplay::AudioMix mix{};
    int wheelMode = DRIVE_WHEEL_AUTO;
    DriveStatus info{};
    Clock::time_point nextReport{}, reconnect{}, keyframe{}, warmDeadline{};
    int64_t count = 0, longFrames = 0;
    clock_t cpu = std::clock();
    bool warmed = false;
    void publish(Page page, bool idle) {
        if (dashboard < 0) return;
        const auto now = Clock::now();
        int stage = page == Page::Video ? 2 : page == Page::Connecting ? 1 : page == Page::Error ? 3 : 0;
        if (now < nextReport && info.stage == stage) return;
        const auto ms = micros(now)/1000;
        if (stage == 2 && info.stage != 2) info.connected_since = ms;
        if (stage != 2) info.connected_since = info.path = 0;
        info.stage = stage;
        info.night = inputs.nightMode();
        auto elapsed = std::max<int64_t>(1, ms - info.stamp);
        const auto ticks = std::clock();
        if (info.stamp && elapsed >= 200) {
            info.fps = (count * 1000 + elapsed/2)/elapsed;
            info.cpu = (ticks - cpu) * 100000LL / CLOCKS_PER_SEC / elapsed;
        }
        info.slow = longFrames;
        cpu = ticks;
        longFrames = count = 0;
        info.stamp = ms;
        if (FILE *f = fopen("/proc/self/statm", "r")) {
            long pages;
            if (fscanf(f, "%*d %ld", &pages) == 1) info.rss = pages * sysconf(_SC_PAGESIZE)/1048576;
            fclose(f);
        }
        info.wheel_target = stage == 2 ? inputs.wheelTarget() : 0;
        info.capabilities = atomVoiceAvailable() ? DRIVE_CAP_ATOM_VOICE : 0;
        info.music = stage == 2 ? musicOutputState() : DRIVE_MUSIC_IDLE;
        info.cards = stage == 2 ? allplay::sessionCards.read() : DriveCards{};
        std::vector<uint8_t> cover;
        if (allplay::sessionCards.takeCover(artRevision,cover)) {
            uint32_t pixels[DRIVE_ART*DRIVE_ART]{};
            const bool valid = stage==2 && allplay::sessionCards.enabled && allplay::thumbnail(cover,pixels);
            info.art = pwrite(dashboard,pixels,sizeof pixels,4096)==sizeof pixels && valid ? artRevision : 0;
        }
#ifdef ALLPLAY_PARK_VIDEO
        park.diagnostics(info);
#endif
        if (pwrite(dashboard, &info, sizeof info, 0) != sizeof info) dashboard = -1;
        nextReport = now + 1s;
        update_send(idle ? 'I' : 'B');
    }

    ~Pump() { if (current==&wireless) touch.reset(wireless); }

    // Sample only fully submitted, new decoder frames. Static picture refreshes
    // and layout redraws do not count. The compositor can still merge frames.
    Clock::time_point sampleStart{};
    uint64_t sampleFrame = 0, sampleWritten = 0, sampleProduced = 0;
    long long sampleAge = 0;
    void reportFrame(const NativeVideo::Timings* gpu) {
        const auto now = Clock::now();
        metrics.submit(arrival, micros(decoded), outputStart, micros(now), gpu, pipeStart);
        pacer.submitted(micros(now) - outputStart);
        display.submitted(micros(now), micros(now)-outputStart);
        ++count;
        if (micros(now)-outputStart > 33333) ++longFrames;
        info.path = !gpu ? 1 : gpu->dri3 ? 3 : 2;
        ++written;
        age += std::chrono::duration_cast<std::chrono::microseconds>(now-decoded).count();
        const bool sampling = sampleStart != Clock::time_point{};
        if (sampling && now - sampleStart < 2s) return;
        // Frames may arrive while the pipe is blocked. Count those at decode
        // time and account for skips only once a newer picture is submitted.
        const auto produced = video.snapshot().number;
        if (sampling) {
            const double seconds = std::chrono::duration<double>(now-sampleStart).count();
            const auto sent = written - sampleWritten;
            const auto skipped = frame - sampleFrame - sent;
            const auto& stats = pacer.sample;
            std::fprintf(stderr, "AllPlay rates %.2fs decoded_fps=%.1f submitted_fps=%.1f "
                         "skipped=%llu mean_decode_to_submit_ms=%.2f path=%s "
                         "clock=%s pts_frames=%u paced_frames=%u mean_wait_ms=%.2f "
                         "max_wait_ms=%.2f touch_fast=%u mono_ms=%lld decoder_ahead=%llu "
                         "dl_avg_ms=%.2f conv_avg_ms=%.2f render_n=%u shared_frames=%u color_frames=%u\n",
                         seconds, (produced - sampleProduced) / seconds, sent / seconds,
                         (unsigned long long)skipped, (age-sampleAge) / (1000.0 * sent),
                         gpu ? (gpu->dri3 ? "dri3-egl" : "vaapi-pixmap") : canvas.sharedFrames ? "shared" : "pipe",
                         !pacing ? "off" : pacer.synced(micros(now)) ? "present" : "software",
                         metrics.ptsFrames, stats.pacedFrames, stats.totalWait / (1000.0 * sent),
                         stats.maxWait / 1000.0, stats.touchFast, (long long)(micros(now) / 1000),
                         (unsigned long long)(produced - frame),
                         dbgRenderCount ? dbgDownloadUs / 1000.0 / dbgRenderCount : 0.0,
                         dbgRenderCount ? dbgConvertUs / 1000.0 / dbgRenderCount : 0.0,
                         dbgRenderCount, canvas.sharedFrames, canvas.colorFrames);
            canvas.sharedFrames = canvas.colorFrames = 0;
            dbgDownloadUs = dbgConvertUs = 0;
            dbgRenderCount = 0;
            metrics.finish(seconds, micros(now), stats);
        } else {
            metrics.finish(0, micros(now), pacer.sample);
        }
        pacer.sample = {};
        sampleStart = now;
        sampleProduced = produced;
        sampleFrame = frame;
        sampleWritten = written;
        sampleAge = age;
    }

    void event(const std::string& line) {
        auto &rx = *current;
        char command[16], tail;
        int a, b;
        if (std::sscanf(line.c_str(), "%15s %d %d %c", command, &a, &b, &tail) != 3) return;
        const std::string_view action(command);
#ifdef ALLPLAY_PARK_VIDEO
        if (park.action(action, a, b)) return;
#endif
#ifdef ALLPLAY_RECEIVER_TOUCH_TEST
        // Simulate the same failed frame as a VA readback error on loopback.
        if (action == "test-fallback") { video.requestSoftware(video.snapshot().source); return; }
#endif
        if (action == "display" && (a == 0 || a == 1) && b >= 0 && b <= 2) {
            if (display.mode != b) {
                display.mode = b;
                output.idle();
                warmed = false;
                ++layout;
            }
            if (display.visibility(a != 0, micros(Clock::now()))) {
                ++layout;
                pacer.reset();
            }
        } else if (action == "mix" && a >= 0 && a <= 4 && b >= 0 && b / 101 <= 100) {
            mix = {a, b / 101, b % 101};
            updateAudioMix(mix, false);
        } else if (action == "wheel" && a >= DRIVE_WHEEL_AUTO && a < DRIVE_WHEEL_COUNT && !b) {
            wheelMode = a;
        } else if (action == "theme" && darkPage != bool(a)) {
            darkPage = a;
            if (rendered != Page::Video) ++layout;
        } else if (action == "cards" && (a == 0 || a == 1)) {
            allplay::sessionCards.enabled = a != 0;
            if (!a) allplay::sessionCards.reset();
        } else if (action == "speed" && (a == 0 || a == 1) && (b == 0 || b == 1)) {
            const bool speedOn = a != 0;
            const bool assistOn = speedOn && b != 0;
            inputs.showSpeed = speedOn;
            assist.setEnabled(assistOn);
            if (!speedOn && dashboard >= 0) {
                DriveSpeed empty{};
                if (pwrite(dashboard, &empty, sizeof empty, DRIVE_SPEED_OFFSET) != sizeof empty)
                    dashboard = -1;
            }
            nextSpeed = {};
        } else if (action == "voice" && (a == 0 || a == 1) && (b == 0 || b == 1)) {
            core::airplay::setVoiceRecoveryEnabled(a != 0);
            setAtomAecEnabled(b != 0);
        } else if (action == "media" && a >= 0 && a <= 2) {
            auto key = a == 0 ? core::MediaKey::PreviousTrack : a == 1 ?
                core::MediaKey::PlayPause : core::MediaKey::NextTrack;
            auto generation = rx.controlsGeneration();
            if (generation && rx.sendMediaKey(key, true, generation)) rx.sendMediaKey(key, false, generation);
        } else if (action == "repair" && a == 1) {
            rx.requestKeyFrameNow();
            ++layout;
        } else if (action == "repair" && a == 2) {
            updateAudioMix(mix, true);
        } else if (action == "session" && a >= 0 && a <= 2) {
            info.paused = pausedPage = a == 1;
            ++layout;
            wireless.pauseConnections(a != 0);
#ifdef ALLPLAY_WIRED
            if (wired && a) wired->cancel();
#endif
            reconnect = a == 2 ? Clock::now() + 1500ms : Clock::time_point{};
            nextReport = {};
        } else if (action == "slot") {
            canvas.slotEvent(a, b);
            if ((b == CARPLAY_SLOTS_READY || b == CARPLAY_COLOR_READY) && canvas.shared) ++layout;
        } else if (action == "timing") {
            rawTiming = nativeTags && a == 1 && b == 0;
        } else if (action == "vblank") {
            if (pacing && a >= 0 && b >= 0 && b < 1000000)
                pacer.vblank(int64_t(a) * 1000000 + b, micros(Clock::now()));
        } else if (action == "surface2" && a>0 && b>0 && pipeFlagEnabled("ALLPLAY_VA_DOUBLE")) {
            output.attachSecondary(a,b);
        } else if (action == "surface" && a > 0 && b > 0) {
            pacer.detach();
            touch.reset(rx);
            if (rendered == Page::Video) ++layout;
            if (output.attach(a, b)) { sampleStart = {}; warmed = false; }
        } else if ((action == "layout" && (a == CARPLAY_NARROW || a == CARPLAY_WIDE) &&
             (b == 0 || b == 1)) || action == "viewport") {
            touch.reset(rx);
            ++layout; // Also refresh immediately when a replacement view announces itself.
            if (action == "layout") {
                pacer.detach();
                output.detach();
                canvas.adaptive = false;
                canvas.epoch = -1;
                canvas.freeSlots = 0;
            } else areas.viewport(a, b);
        } else {
            const bool pressed = touch.pressed();
            const auto before = micros(Clock::now());
            touch.input(rx, action, a, b);
            if (pressed || touch.pressed()) {
                const auto now = micros(Clock::now());
                metrics.hidSend.add(now - before);
                pacer.touch(now);
                display.boostUntil = now + 350000;
            }
        }
    }

    int run() {
        if (fcntl(1, F_SETFL, fcntl(1, F_GETFL) | O_NONBLOCK) == -1) return 1;
        allplay::ReceiverStatus status;
        std::fprintf(stderr, "AllPlay video pacing=%s maxFPS=%d keyframes=on-demand\n",
                     pacing ? "on" : "off", nativeMaxFps);
        bool active = false, direct = false;
        allplay::PlaybackGuard watch;
        uint64_t source = 0;
        // Let the viewer announce its mapping before allocating two more
        // full-sized pipe buffers. HID and connection events still wake ppoll.
        const auto handshakeUntil = Clock::now() + 250ms;
        Clock::time_point slotDeadline{};
        while (!stopping) {
            Receiver *next = &wireless;
#ifdef ALLPLAY_WIRED
            auto retained = wired ? wired->activeReceiver() : nullptr;
            if (retained) next = retained.get();
            if (current != next) {
                // No old HID, route request or frame may leak into another transport.
                current = next;
                touch = {};
                areas = {};
                ++layout;
                pacer.reset();
                if (pendingKey) pendingKey->store(-1);
                wiredFrame=false;
                wiredDeadline=Clock::now()+20s;
            }
#endif
            auto &rx = *next;
            if (reconnect != Clock::time_point{} && Clock::now() >= reconnect) {
                wireless.pauseConnections(false);
                reconnect = {};
            }
            const auto controls = rx.controlsGeneration();
            const bool native = nativeMusicKeys(controls);
            inputs.poll(rx, wheelMode == DRIVE_WHEEL_CAR || (wheelMode == DRIVE_WHEEL_AUTO && native));
            if (inputs.showSpeed && dashboard>=0 && Clock::now()>=nextSpeed) {
                auto sample = inputs.speedSample();
                if (!rx.sessionActive() || display.hidden || info.paused) sample={};
                sample.assist=assist.sample(sample.stamp && drive_speed_value(sample,micros(Clock::now())/1000)>=0);
                if (pwrite(dashboard,&sample,sizeof sample,DRIVE_SPEED_OFFSET)!=sizeof sample)
                    inputs.showSpeed=false;
                nextSpeed=Clock::now()+150ms;
            }
            const bool musicControls = inputs.canPauseMusic() && rx.sessionActive() && !info.paused;
#ifdef ALLPLAY_WIRED
            if (panel) {
                if (panelGeneration!=controls) {
                    pendingKey->store(-1);
                    panelGeneration=controls;
                }
                const bool playing = musicControls && !native && musicOutputState()==DRIVE_MUSIC_PLAYING;
                const auto stream = lastAudibleStream();
                if (playing && stream && stream!=publishedMusic) {
                    panel->on_media_audio_started();
                    publishedMusic=stream;
                }
                if (publishedMusic && (native || !rx.sessionActive() || info.paused)) {
                    panel->clear();
                    publishedMusic=0;
                }
                int key = pendingKey->exchange(-1);
                if (key >= 0 && musicControls && !native && controls) {
                    auto command = static_cast<core::MediaKey>(key);
                    if (rx.sendMediaKey(command,true,controls)) rx.sendMediaKey(command,false,controls);
                }
            }
#endif
            if (takeMusicPause(controls, musicControls)) {
                const bool pressed = rx.sendMediaKey(core::MediaKey::Pause, true, controls);
                const bool released = pressed && rx.sendMediaKey(core::MediaKey::Pause, false, controls);
                std::fprintf(stderr, "media source takeover: pause queued pressed=%d released=%d\n",
                             int(pressed), int(released));
            }
#ifdef ALLPLAY_PARK_VIDEO
            const bool parkedVideo = park.update();
#endif
            const bool connected = rx.sessionActive();
            const bool connecting = !connected && (current!=&wireless || rx.connecting());
            status.update(connected, connecting, Clock::now(), info.paused);
            status.inputs(inputs.ready());
            auto pic = video.snapshot();
#ifdef ALLPLAY_WIRED
            if (retained && !wiredFrame) {
                wiredFrame=connected && pic.frame && !pic.error;
                if (!wiredFrame && Clock::now()>=wiredDeadline) wired->cancel();
            }
#endif
            if (active && !connected) {
                allplay::sessionCards.reset();
#ifdef ALLPLAY_WIRED
                if (panel) {
                    panel->clear();
                    publishedMusic=0;
                }
#endif
                warmed = false;
                output.releaseSession();
                canvas.quality = {};
                std::fprintf(stderr, "video decoded=%llu written=%llu mean_decode_to_submit_us=%lld\n",
                             (unsigned long long)(pic.number-first), (unsigned long long)written,
                             written ? age / (long long)written : 0);
                first = pic.number;
                written = age = 0;
                sampleStart = {};
                measure = false;
                ++layout;
            }
            active = connected;
            Page page = !active ? (connecting ? Page::Connecting : Page::Waiting) :
                        pic.error ? Page::Error : pic.frame ? Page::Video : Page::Connecting;
            const auto now = Clock::now();
            if (display.releaseDue(micros(now))) {
                output.idle();
                if (canvas.offset == canvas.bytes.size()) {
                    std::vector<uint8_t>().swap(canvas.bytes);
                    std::vector<uint8_t>().swap(canvas.scaled);
                    canvas.offset = 0;
                }
                warmed = false;
            }
            if (!display.hidden && !warmed && (connecting || connected)) {
                output.prewarm(display.mode == 1);
                warmed = true;
                warmDeadline = now + 10s;
            }
            if (!connected && !connecting && warmed && now >= warmDeadline) {
                output.idle();
                warmed = false;
            }
            // Recover only while a session lacks a picture or reports an error.
            const bool visible = page==Page::Video && !display.hidden && !info.paused &&
                                 pic.codec==CARPLAY_CODEC_HEVC &&
                                 canvas.offset==canvas.bytes.size() && rendering==layout
#ifdef ALLPLAY_PARK_VIDEO
                                 && !parkedVideo
#endif
                                 ;
            const auto action=watch.step(micros(now)/1000,video.received.load(),written,visible);
            if (action!=allplay::PlaybackGuard::NoneNeeded) {
                std::fprintf(stderr,"HEVC no progress rx=%llu decoded=%llu submitted=%llu recovery=%s\n",
                    (unsigned long long)video.received.load(),(unsigned long long)pic.number,
                    (unsigned long long)written,action==allplay::PlaybackGuard::Recover?"chain":"keyframe");
                if (action==allplay::PlaybackGuard::Recover) {
                    video.rebuildChain.store(true);
                    pacer.reset();
                } else rx.requestKeyFrameNow();
            }
            // A static navigation screen is a perfectly good picture.
            if (!connected || page == Page::Video) keyframe = {};
            else if (keyframe == Clock::time_point{}) keyframe = now + 3s;
            else if (!display.hidden && now >= keyframe) {
                rx.requestKeyFrameNow();
                keyframe = now + 10s;
            }
            bool updateIdle = page == Page::Waiting && !connected && !connecting && !active;
#ifdef ALLPLAY_PARK_VIDEO
            updateIdle = updateIdle && !parkedVideo;
#endif
            publish(page, updateIdle);
            const bool previousSplit = areas.active;
            areas.sync(rx, pic, page == Page::Video);
            const bool split = areas.active;
            if (source != pic.source || previousSplit != split) {
                source = pic.source;
                touch.reset(rx);
                ++layout;
            }
            if (page != Page::Video) touch.reset(rx);
            int64_t wake = 0;
            const bool needSlot = canvas.shared && canvas.epoch >= 0 &&
                (page == Page::Video ? !canvas.freeSlots : canvas.freeSlots != CARPLAY_ALL_SLOTS);
            if (!needSlot) slotDeadline = {};
            else if (slotDeadline == Clock::time_point{})
                slotDeadline = Clock::now() + (page == Page::Video ? 16ms : 80ms);
            const bool negotiating = canvas.shared && canvas.epoch < 0 && Clock::now() < handshakeUntil;
            if (negotiating || (needSlot && Clock::now() < slotDeadline)) {
                wake = micros(std::min(Clock::now() + 50ms, negotiating ? handshakeUntil : slotDeadline));
            } else if (canvas.offset == canvas.bytes.size()) {
                const bool fresh = page == Page::Video && frame != pic.number;
                const bool redraw = rendered != page || rendering != layout;
                if (redraw) pacer.reset();
                const bool defer = page == Page::Video &&
                    display.defer(micros(Clock::now()), touch.pressed(), redraw);
                if (defer && !display.hidden && fresh)
                    wake = display.last + 31000;
                if (pacing && fresh && !defer) {
                    wake = pacer.schedule(pic.number, micros(pic.decoded), pic.frame->pts,
                                          micros(Clock::now()), touch.pressed(), redraw,
                                          canvas.epoch >= 0 && !direct);
                }
                if (!defer && !wake && (fresh || redraw || Clock::now() >= refresh)) {
                    const auto submitAt = micros(Clock::now());
                    const bool still = direct && display.refineStill(submitAt, fresh, redraw, touch.pressed());
                    display.last = submitAt;
                    if (page == Page::Video && (rendered != page || renderedSplit != split)) {
                        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                            Clock::now() - areas.lastRequest).count();
                        std::fprintf(stderr, "AllPlay viewArea active=%dx%d decoded=%dx%d request_to_frame_ms=%lld\n",
                                     split ? splitContent.w : nativeContent.w,
                                     split ? splitContent.h : nativeContent.h,
                                     pic.frame->width, pic.frame->height,
                                     areas.lastRequest != Clock::time_point{} && areas.sent == split
                                         ? (long long)elapsed : -1LL);
#ifdef ALLPLAY_PARK_VIDEO
                        std::fprintf(stderr, "[ParkVideo] view_area=%s active=%dx%d projection=%dx%d\n",
                                     split ? "split" : "full", split ? splitContent.w : nativeContent.w,
                                     split ? splitContent.h : nativeContent.h, pic.frame->width, pic.frame->height);
#endif
                    }
                    renderedSplit = split;
                    if (fresh) {
                        frame = pic.number;
                        decoded = pic.decoded;
                        arrival = allplay::FfmpegVideoDecoder::arrivalUs(pic.frame.get());
                        if (pic.frame->pts >= 0) ++metrics.ptsFrames;
                        outputStart = micros(Clock::now());
                    }
                    measure = fresh;
                    rendering = layout;
                    rendered = page;
                    // X11 retains the raw frame. Refresh it only as a sparse
                    // heartbeat. A new picture, layout or viewer never waits.
                    refresh = Clock::now() + 8s;
                    const bool hardware = page == Page::Video && pic.frame->format == AV_PIX_FMT_VAAPI;
                    if (direct && !hardware) output.releaseSession();
                    NativeVideo::Timings timings{};
                    direct = hardware && output.present(pic.frame.get(), fresh, split, arrival,
                                                         &timings, pic.codec, still);
                    if (direct) {
                        // A direct pixmap must be re-announced after a remap.
                        refresh = Clock::now() + 2s;
                        touch.image = nativeContent;
                        if (fresh) reportFrame(&timings);
                        measure = false;
                    } else {
                        // Presentation and readback use the same display clock.
                        // Detach only when the viewer changes, not on every frame.
                        // Use a complete raw frame until the viewer publishes its pixmap.
                        AVFrame mapped{};
                        int64_t readbackStart = 0;
                        const AVFrame* sourceFrame = pic.frame.get();
                        if (hardware) {
                            const char* compact_pipe = std::getenv("ALLPLAY_COMPACT_PIPE");
                            const bool crop = compact_pipe && !std::strcmp(compact_pipe, "1") && split &&
                                              pic.frame && pic.frame->width >= CARPLAY_NARROW &&
                                              pic.frame->height >= CARPLAY_HEIGHT;
                            readbackStart = micros(Clock::now());
                            const int w = crop ? CARPLAY_NARROW : nativeContent.w;
                            const int h = crop ? CARPLAY_HEIGHT : nativeContent.h;
                            if ((crop || (pic.frame->width == w && pic.frame->height == h)) &&
                                output.readback(pic.frame.get(), w, h, mapped)) {
                                sourceFrame = &mapped;
                            } else {
                                pic.frame = NativeVideo::download(pic.frame.get());
                                sourceFrame = pic.frame.get();
                            }
                            const auto dlDone = Clock::now();
                            dbgDownloadDoneUs = micros(dlDone);
                            dbgDownloadUs += dbgDownloadDoneUs - readbackStart;
                            if (!pic.frame) {
                                std::fputs("VAAPI readback failed, requesting software decode\n", stderr);
                                video.requestSoftware(pic.source);
                                measure = false;
                                continue;
                            }
                        }
                        uint32_t flags = nativeTags && page != Page::Video ? CARPLAY_STATUS_FRAME :
                                         rawTiming ? carplay_raw_timing(fresh, arrival) : 0;
                        if (decoderTags && page == Page::Video) {
                            flags |= hardware ? CARPLAY_DECODE_HARDWARE : CARPLAY_DECODE_SOFTWARE;
                            if (codecTags) flags |= pic.codec;
                        }
                        if (!canvas.render(page, sourceFrame, split, flags, readbackStart)) {
                            std::fputs("Cannot render AllPlay frame\n", stderr);
                            return 1;
                        }
                        const auto renderDone = Clock::now();
                        if (hardware) {
                            dbgConvertUs += micros(renderDone) - dbgDownloadDoneUs;
                            ++dbgRenderCount;
                        }
                        pipeStart = micros(renderDone);
                    }
                }
            }

            // Never replace a partly written frame. Keep consuming input while the
            // pipe is full, and pick up only the newest AVFrame at the next boundary.
            pollfd fds[] = {{0, POLLIN, 0}, {video.ready, POLLIN, 0},
                            {1, short(canvas.offset < canvas.bytes.size() ? POLLOUT : 0), 0}};
            // A frame deadline only shortens the existing poll. HID always
            // wakes it, and a new decode replaces the pending picture.
            // Frame and touch descriptors wake immediately, even before a phone connects.
            const int64_t idleWait = connected || connecting ? 50000 : 150000;
            int64_t wait = wake ? std::max<int64_t>(0, wake - micros(Clock::now())) : idleWait;
#ifdef ALLPLAY_PARK_VIDEO
            if (parkedVideo) wait = std::min<int64_t>(wait, 8000);
#endif
            const timespec timeout{0, long(wait * 1000)};
            if (ppoll(fds, 3, &timeout, nullptr) < 0) {
                if (errno == EINTR) continue;
                return 1;
            }
            if (fds[0].revents) {
                char buf[1024];
                ssize_t n = read(0, buf, sizeof buf);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                input.append(buf, size_t(n));
                size_t end;
                while ((end = input.find('\n')) != std::string::npos) {
                    event(input.substr(0, end));
                    input.erase(0, end+1);
                }
                if (input.size() > 128) return 1;
            }
            if (fds[1].revents) {
                eventfd_t count;
                eventfd_read(video.ready, &count);
            }
            if (fds[2].revents & (POLLERR | POLLHUP | POLLNVAL)) return 1;
            if (!(fds[2].revents & POLLOUT)) continue;
            ssize_t n = write(1, canvas.bytes.data()+canvas.offset, canvas.bytes.size()-canvas.offset);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (n <= 0) return 1;
            canvas.offset += size_t(n);
            if (canvas.offset == canvas.bytes.size()) {
                if (rendering == layout && rendered == page) touch.image = canvas.image;
                if (measure) reportFrame(nullptr);
            }
        }
        return 0;
    }
};

int receive([[maybe_unused]] const char* state) {
    NativeVideo output(nativeContent.w, nativeContent.h);
    Video video(output);
    if (!output.device()) std::fputs("AllPlay video: using software decoder\n", stderr);
    allplay::VehicleInputs inputs;
    auto audio = makeAudioOutput("mediaserver", "app_out_announcement", true, &inputs.prompt);
    if (video.ready < 0) { perror("eventfd"); return 1; }
    core::airplay::ReceiverConfig cfg;
    cfg.name = ALLPLAY_RECEIVER_NAME;
#ifdef ALLPLAY_RECEIVER_TOUCH_TEST
    cfg.ifname = "lo";
    cfg.bindAddr = "::ffff:127.0.0.1";
    cfg.port = 0;
    cfg.mfiDir.clear();
    cfg.stateDir = state;
#else
    // An explicit wildcard skips the startup IPv4 lookup. The native listener
    // checks each control connection against rootd's current hotspot instead.
    cfg.bindAddr = "::";
    cfg.port = ALLPLAY_AIRPLAY_PORT;
    // Rootd owns both the chip and the optional file identity. Keep the
    // channel alive for the receiver, including the in-session iAP link.
    auto identity = allplay::connectMfiChannel();
    cfg.mfiDir.clear();
    cfg.mfiIdentity = identity.get();
    if (!identity) std::fputs("AllPlay MFi unavailable, CarPlay cannot authenticate\n", stderr);
    cfg.stateDir = "/tmp/allplay-tesla/phone-state";
    // Read rootd's current selection for each /info, including after a radio reset.
    cfg.readBtMac = [] {
        char address[18];
        return allplay_read_address(ADAPTER_ADDRESS_PATH, address) ? std::string(address) : std::string{};
    };
#endif
    cfg.enableAvahi = false;
    cfg.video = &video;
    cfg.audio = audio.get();
    const char* mic = std::getenv("ALLPLAY_MIC");
    if (!mic || !std::strcmp(mic, "on")) cfg.makeInput = makeMicrophone;
    std::fprintf(stderr, "AllPlay microphone=%s\n", cfg.makeInput ? "on-request" : "off");
    cfg.width = nativeContent.w;
    cfg.height = nativeContent.h;
    cfg.splitWidth = splitContent.w;
    cfg.splitHeight = splitContent.h;
    const int dpi = displayDpi();
    cfg.widthMm = millimetres(cfg.width, dpi);
    cfg.heightMm = millimetres(cfg.height, dpi);
    cfg.fps = nativeMaxFps;
#ifdef ALLPLAY_PARK_VIDEO
    auto player = std::make_shared<allplay::ParkPlayer>(output.device(), video.ready);
    player->createProxy = allplay::ParkProxy::create;
    std::fprintf(stderr, "[ParkVideo] v28.2 enabled=1 park_required=1 dlna=1 vaapi_device=%d diagnostics=1 params_diag=1 caps_diag=1 status_diag=1\n",
                 int(output.device() != nullptr));
    cfg.parkVideo = player;
#endif
    inputs.configure(cfg);
    inputs.showSpeed=pipeFlagEnabled("ALLPLAY_SPEED");
#ifdef ALLPLAY_WIRED
    std::atomic<int> pendingKey{-1};
    std::unique_ptr<allplay::media_panel::MediaPanelBridge> panel;
    if (pipeFlagEnabled("ALLPLAY_MEDIA_CARD")) {
        panel = std::make_unique<allplay::media_panel::MediaPanelBridge>();
        panel->set_callback([&](core::MediaKey key) { pendingKey.store(int(key)); });
        if (!panel->start()) {
            std::fputs("Media bridge unavailable, retaining local controls only\n", stderr);
            panel.reset();
        }
        cfg.projectionServices.externalPanel = bool(panel);
    }
    cfg.projectionServices.nowPlaying = [&](const allplay::NowPlayingInfo& n) {
        allplay::sessionCards.update(n);
        if (panel) panel->update_now_playing(n);
    };
    cfg.projectionServices.artwork = [&](const std::vector<uint8_t>& bytes) {
        allplay::sessionCards.cover(bytes);
        if (panel) panel->update_artwork(bytes);
    };
#endif
#ifdef ALLPLAY_PARK_VIDEO
    // Vehicle and display controls operate on the active item of either source.
    allplay::ParkRoutes routes(player);
    cfg.parkVideo = routes.airplay;
#endif
    Receiver rx;
    std::string err;
    if (!rx.start(cfg, allplay::posix::makePlatformServices(), &err)) {
        std::fprintf(stderr, "AllPlay startup failed: %s\n", err.c_str());
        return 1;
    }
    // Upstream retries on higher ports. rootd advertises the configured port.
    if (cfg.port && rx.port() != cfg.port) {
        std::fprintf(stderr, "AllPlay RTSP port %u unavailable\n", unsigned(cfg.port));
        return 1;
    }
    std::fprintf(stderr, "AllPlay display=%dx%d maxFPS=%d physical=%ux%umm dpi=%d split=%dx%d visible=%dx%d\n",
                 cfg.width, cfg.height, cfg.fps, cfg.widthMm, cfg.heightMm, dpi,
                 cfg.splitWidth, cfg.splitHeight, CARPLAY_NARROW, CARPLAY_HEIGHT);
#ifndef ALLPLAY_RECEIVER_TOUCH_TEST
    recoverMediaRoute();
#endif
#ifdef ALLPLAY_PARK_VIDEO
    std::fprintf(stderr, "[ParkVideo] discovery=iap2 bonjour=%d port=%u screen=%dx%d maxFPS=%d "
                 "physical_mm=%ux%u split=%dx%d\n", int(cfg.enableAvahi), unsigned(rx.port()),
                 cfg.width, cfg.height, cfg.fps, cfg.widthMm, cfg.heightMm, cfg.splitWidth, cfg.splitHeight);
    allplay::ParkDisplay park(player, inputs, output);
    allplay::DlnaService dlna(rx, *player, *routes.dlna);
    Pump pump{rx, video, output, inputs, park};
#else
    Pump pump{rx, video, output, inputs};
#endif
#ifdef ALLPLAY_WIRED
    std::unique_ptr<allplay::wired::WiredManager> wired;
    if (panel) {
        pump.pendingKey = &pendingKey;
        pump.panel = panel.get();
    }
    if (pipeFlagEnabled("ALLPLAY_WIRED") && cfg.mfiIdentity) {
        wired = std::make_unique<allplay::wired::WiredManager>(cfg,rx);
        if (wired->start()) pump.wired = wired.get();
    }
#endif
    if (inputs.showSpeed && pipeFlagEnabled("ALLPLAY_ASSIST_LABEL")) pump.assist.start();
    return pump.run();
}
} // namespace

int main(int argc, char** argv) {
#ifdef ALLPLAY_WIRED
    if (argc == 2 && !std::strcmp(argv[1], "--licenses")) {
        std::fputs(projectionNotices, stdout);
        return 0;
    }
#endif
    if (argc == 2 && !std::strcmp(argv[1], "--check-audio")) return checkMediaOutput();
    if (argc == 2 && !std::strcmp(argv[1], "--check")) {
        // No network, display, identity, or audio device access.
        std::printf("avcodec=%u swscale=%u cairo=%s\n", avcodec_version(), swscale_version(),
                    cairo_version_string());
        return avcodec_find_decoder(AV_CODEC_ID_H264) && avcodec_find_decoder(AV_CODEC_ID_AAC) ? 0 : 1;
    }
    if (argc != 1) return 2;
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGTERM, stop);
    std::signal(SIGINT, stop);
#ifdef ALLPLAY_RECEIVER_TOUCH_TEST
    char dir[] = "/tmp/allplay-lab-XXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    int result = receive(dir);
    std::error_code error;
    std::filesystem::remove_all(dir, error);
    if (error) std::fprintf(stderr, "Cannot clean test state: %s\n", error.message().c_str());
    return result;
#else
    return receive(nullptr);
#endif
}
