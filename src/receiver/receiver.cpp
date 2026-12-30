// Native receiver for the CarPlayView dynamic frame protocol.
// AllPlay owns the network/decoder threads. Only the pump writes stdout.
#define CARPLAY_CONTROLS_CAIRO
#include "carplay_controls.h"
#include "airplay/server.h"
#include "receiver_touch.h"
#include "adapter_address.h"
#include "app_icon.h"
#include "receiver_status.h"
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
#include "video_pacing.h"
#include "video_metrics.h"
#include "media/ffmpeg_decoder.h"
#include "posix/posix.h"
extern "C" {
#include <libswscale/swscale.h>
}
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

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

static void statusPage(cairo_t *c, Page page, int x, int y) {
    cairo_set_source_rgb(c, 1, 1, 1);
    cairo_paint(c);
    if (page == Page::Waiting) y -= 65;
    appMark(c, x, y - 106);
    cairo_set_source_rgb(c, .12, .14, .16);
    carplay_label(c, page == Page::Error ? "无法显示 CarPlay 画面" :
                     page == Page::Connecting ? "正在连接 iPhone" : "等待 iPhone 连接",
                  x, y + 54, 64, true);
    cairo_set_source_rgb(c, .35, .39, .43);
    carplay_label(c, page == Page::Error ? "请断开后重新连接" :
                     page == Page::Connecting ? "请保持蓝牙和无线局域网开启" :
                     "已配对的 iPhone 会自动连接", x, y + 137, 36, false);
    if (page != Page::Waiting) return;
    cairo_set_source_rgb(c, .86, .89, .91);
    cairo_rectangle(c, x - 420, y + 206, 840, 2);
    cairo_fill(c);
    cairo_set_source_rgb(c, .02, .47, .35);
    carplay_label(c, "首次配对", x, y + 270, 33, true);
    cairo_set_source_rgb(c, .23, .26, .30);
    carplay_label(c, "先打开 iPhone 的蓝牙设置，再到 AllPlay 设置中选择「配对新手机」",
                  x, y + 334, 34, false);
}

static void nv12_to_rgb565(uint8_t* dst, int dstStride,
                           const uint8_t* ySrc, int yStride,
                           const uint8_t* uvSrc, int uvStride, int w, int h) {
    // 16x16 per-channel ordered dithering tables recovered from the vehicle binary
    // (carplay-allplay SHA-256 f19e15d7..., .rodata dR/dG/dB).
    alignas(16) static constexpr int16_t dR[16][16] = {
        {136,  16,  50, 110, 175,  11, 193,  69, 232, 154,  97, 168, 254,  20, 224, 194},
        { 76, 237, 152, 214, 250,  91, 159, 107, 184,   2,  61, 204, 118,  87, 166,  34},
        {102, 177,  66, 126,  19,  58, 227,  24, 123, 245, 139,  39, 185,  54, 128, 206},
        {230,   3, 197,  42, 169, 140, 203,  46,  83, 195, 101, 220,   7, 240, 155,  26},
        {143, 117,  85, 223, 104, 242,  95, 179, 156,  28,  72, 150, 114,  79, 213,  62},
        { 40, 251, 158, 187,  29,  71,   6, 131, 235, 209,  51, 249, 178,  18,  99, 173},
        {202,  77,  10,  57, 135, 165, 217,  60, 111,  13, 167, 124,  35, 196, 236, 132},
        { 21, 219, 109, 231, 198, 119, 255,  38, 192, 141,  88, 226,  68, 147,  86,  53},
        {120, 171, 149,  89,  47,  17,  98,  81, 174, 241,  27, 106, 215,   0, 161, 190},
        {238,  63,  33, 244, 180, 145, 210, 160,   4,  65, 201,  48, 134, 253,  41, 100},
        {  8, 216, 130,  14,  75, 225,  55, 127, 229, 115, 153, 183,  82, 172, 207,  74},
        {181, 157,  92, 200, 164, 105,  23, 188,  37,  90, 246,  12, 122,  22, 112, 138},
        {228,  52, 113, 252,  43, 137, 239,  70, 208, 142,  56, 221, 199,  64, 243,  36},
        { 84,  25, 189,  67,   1, 182,  93, 162,   9, 176, 103,  31, 163,  94, 151, 212},
        {125, 170, 148, 233, 121, 222,  49, 116, 248,  80, 191, 129, 234,  45, 186,   5},
        {247,  96, 205,  32,  78, 144, 211,  30, 133,  44, 218,  15,  73, 146, 108,  59},
    };
    alignas(16) static constexpr int16_t dG[16][16] = {
        { 68, 202,  82, 221,  57, 235, 159,  26, 116, 168, 205,  47, 222,  59,  14, 144},
        {242, 129,  34, 153,  98, 191, 134, 208,  92,   3, 127,  29, 102, 174, 119, 215},
        {  9,  54, 177, 248,  21,  73,  39, 171, 249,  69, 189, 151, 255, 197,  37,  95},
        {160, 230, 106, 139, 207, 123, 227,  15, 146, 109, 224,  86,  17,  65, 132, 184},
        { 32, 198,  85,   8,  49, 186, 103,  58, 194,  30,  52, 167, 211, 142, 232,  76},
        {113, 148,  63, 219, 165,  75, 154, 241,  83, 137, 238, 115,  42, 101,   1, 206},
        {239,  22, 178, 118, 251,  27, 209,   6, 175, 216,  11,  74, 183, 247, 156,  53},
        {130,  96, 228,  41,  90, 140, 111,  45, 122,  94, 163, 203, 125,  28,  91, 172},
        { 43, 190,   5, 161, 199,  62, 233, 196,  66, 252,  35,  60, 152, 225,  70, 212},
        {253, 145,  72, 218, 131,  12, 180, 149,  24, 135, 223, 104,   7, 193, 112,  16},
        { 84, 121,  50, 105, 246,  36,  78, 100, 210, 173,  80, 187, 245,  46, 136, 164},
        {201, 236, 176,  25, 188, 155, 117, 243,   0,  51, 120,  20, 143,  97, 231,  31},
        { 61,  10, 150,  87, 226,  55, 204, 166,  71, 234, 157, 213,  64, 170,  77, 185},
        {133,  99, 214,  67, 124,  18,  93,  33, 128, 192,  89,  38, 240, 126,   2, 220},
        {158, 250,  40, 195, 141, 254, 181, 217, 147,  13, 107, 179,  23, 200, 110,  44},
        {182,  19, 114, 169,   4, 108,  48,  79, 229,  56, 244, 138,  81, 162, 237,  88},
    };
    alignas(16) static constexpr int16_t dB[16][16] = {
        { 79, 235, 117, 226,  93, 188,  62, 249,  43,  18, 134, 200, 177, 239, 122, 204},
        {186, 140,   8, 157,  26, 208, 105, 159, 180, 233,  70,  34, 114,  49,  17,  96},
        { 59,  39, 251, 174,  55, 237, 138,  11,  85, 111, 150, 211,  87, 230, 170, 220},
        {109, 213,  81, 100, 127,  73,  40, 197, 218,  53, 253,   7, 189, 129,  29, 145},
        {  1, 131, 199,  20, 184, 223, 162, 118,  28, 136, 169,  99,  61, 158,  76, 247},
        {179, 160,  51, 229, 144,   5,  89, 245, 191,  78,  23, 203, 242,  44, 195,  92},
        { 63, 240,  33, 113,  68, 207,  47, 143,  64, 231, 121, 147,  13, 116, 224,  25},
        {209, 123,  86, 173, 255, 103, 181,  15, 108, 172,  46, 219,  84, 176, 139, 104},
        { 16, 149, 194,   9, 135,  31, 161, 238, 210,  30,  97, 187,  58, 234,  35, 167},
        { 52, 216,  75, 228,  56, 201,  77, 126,  57, 151, 252, 132,   6, 156,  72, 250},
        {185, 106,  37, 120, 153,  94, 221,   0, 183,  74,  21, 205, 115, 196,  95, 128},
        {  2, 142, 246, 178,  19, 236,  42, 141, 101, 217, 166,  88,  45, 241,  22, 225},
        { 60, 168,  90,  66, 198, 164, 119, 193, 244,  38, 124, 227,  65, 175, 152,  83},
        {212,  32, 232,  10, 107,  50,  82,  24,  67, 154,  12, 190, 137,  27, 110, 192},
        {130, 102, 155, 206, 133, 243, 215, 171, 202, 112,  54, 248,  98, 214,  41, 254},
        { 14,  48, 182,  71,  36, 146,   4, 125,  91, 222, 165,  80,   3, 148,  69, 163},
    };
#if defined(__SSE2__)
    const __m128i zero = _mm_setzero_si128();
    const __m128i c16 = _mm_set1_epi16(16);
    const __m128i c128 = _mm_set1_epi16(128);
    const __m128i cy = _mm_set1_epi16(75);
    const __m128i crv = _mm_set1_epi16(102);
    const __m128i cgu = _mm_set1_epi16(25);
    const __m128i cgv = _mm_set1_epi16(52);
    const __m128i rnd = _mm_set1_epi16(32);
    const __m128i rnd32 = _mm_set1_epi32(32);
    const __m128i bcoef = _mm_set1_epi32((129 << 16) | 75);
    const __m128i maxv = _mm_set1_epi16(255);
    const __m128i max5 = _mm_set1_epi16(31);
    const __m128i max6 = _mm_set1_epi16(63);
#endif
    for (int row = 0; row + 1 < h; row += 2) {
        const uint8_t* y0 = ySrc + row * yStride;
        const uint8_t* y1 = y0 + yStride;
        const uint8_t* uv = uvSrc + (row / 2) * uvStride;
        uint8_t* d0 = dst + row * dstStride;
        uint8_t* d1 = d0 + dstStride;
        int x = 0;
#if defined(__SSE2__)
        const int ry0 = row & 15;
        const int ry1 = (row + 1) & 15;
        for (; x + 8 <= w; x += 8) {
            const int rx = x & 15;
            __m128i uv8 = _mm_unpacklo_epi8(
                _mm_loadl_epi64(reinterpret_cast<const __m128i*>(uv + x)), zero);
            __m128i u = _mm_shufflehi_epi16(
                _mm_shufflelo_epi16(uv8, _MM_SHUFFLE(2, 2, 0, 0)), _MM_SHUFFLE(2, 2, 0, 0));
            __m128i v = _mm_shufflehi_epi16(
                _mm_shufflelo_epi16(uv8, _MM_SHUFFLE(3, 3, 1, 1)), _MM_SHUFFLE(3, 3, 1, 1));
            __m128i du = _mm_sub_epi16(u, c128);
            __m128i dv = _mm_sub_epi16(v, c128);
            auto convert = [&](const uint8_t* yp, uint8_t* dp, int ry) {
                __m128i Y = _mm_sub_epi16(
                    _mm_unpacklo_epi8(_mm_loadl_epi64(
                        reinterpret_cast<const __m128i*>(yp + x)), zero), c16);
                __m128i yy = _mm_mullo_epi16(cy, Y);
                __m128i R = _mm_srai_epi16(
                    _mm_add_epi16(_mm_add_epi16(yy, _mm_mullo_epi16(crv, dv)), rnd), 6);
                __m128i G = _mm_srai_epi16(
                    _mm_add_epi16(_mm_sub_epi16(_mm_sub_epi16(
                        yy, _mm_mullo_epi16(cgu, du)), _mm_mullo_epi16(cgv, dv)), rnd), 6);
                __m128i B = _mm_packs_epi32(
                    _mm_srai_epi32(_mm_add_epi32(
                        _mm_madd_epi16(_mm_unpacklo_epi16(Y, du), bcoef), rnd32), 6),
                    _mm_srai_epi32(_mm_add_epi32(
                        _mm_madd_epi16(_mm_unpackhi_epi16(Y, du), bcoef), rnd32), 6));
                R = _mm_min_epi16(_mm_max_epi16(R, zero), maxv);
                G = _mm_min_epi16(_mm_max_epi16(G, zero), maxv);
                B = _mm_min_epi16(_mm_max_epi16(B, zero), maxv);
                __m128i tr = _mm_load_si128(reinterpret_cast<const __m128i*>(&dR[ry][rx]));
                __m128i tg = _mm_load_si128(reinterpret_cast<const __m128i*>(&dG[ry][rx]));
                __m128i tb = _mm_load_si128(reinterpret_cast<const __m128i*>(&dB[ry][rx]));
                __m128i r5 = _mm_min_epi16(
                    _mm_srli_epi16(_mm_add_epi16(_mm_slli_epi16(R, 5), tr), 8), max5);
                __m128i g6 = _mm_min_epi16(
                    _mm_srli_epi16(_mm_add_epi16(_mm_slli_epi16(G, 6), tg), 8), max6);
                __m128i b5 = _mm_min_epi16(
                    _mm_srli_epi16(_mm_add_epi16(_mm_slli_epi16(B, 5), tb), 8), max5);
                __m128i rgb = _mm_or_si128(
                    _mm_or_si128(_mm_slli_epi16(r5, 11), _mm_slli_epi16(g6, 5)),
                    b5);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + x * 2), rgb);
            };
            convert(y0, d0, ry0);
            convert(y1, d1, ry1);
        }
#endif
        for (; x < w; ++x) {
            const int rx = x & 15;
            for (int half = 0; half < 2; ++half) {
                const uint8_t* yp = half ? y1 : y0;
                uint8_t* dp = half ? d1 : d0;
                const int ry = (row + half) & 15;
                int du = uv[(x / 2) * 2] - 128;
                int dv = uv[(x / 2) * 2 + 1] - 128;
                int Y = yp[x] - 16;
                int r = (75 * Y + 102 * dv + 32) >> 6;
                int g = (75 * Y - 25 * du - 52 * dv + 32) >> 6;
                int b = (75 * Y + 129 * du + 32) >> 6;
                r = r < 0 ? 0 : (r > 255 ? 255 : r);
                g = g < 0 ? 0 : (g > 255 ? 255 : g);
                b = b < 0 ? 0 : (b > 255 ? 255 : b);
                int r5 = ((r << 5) + dR[ry][rx]) >> 8;
                int g6 = ((g << 6) + dG[ry][rx]) >> 8;
                int b5 = ((b << 5) + dB[ry][rx]) >> 8;
                if (r5 > 31) r5 = 31;
                if (g6 > 63) g6 = 63;
                if (b5 > 31) b5 = 31;
                uint16_t p = uint16_t((r5 << 11) | (g6 << 5) | b5);
                dp[x * 2] = uint8_t(p);
                dp[x * 2 + 1] = uint8_t(p >> 8);
            }
        }
    }
    if (h & 1) {
        int row = h - 1;
        const int ry = row & 15;
        const uint8_t* yp = ySrc + row * yStride;
        const uint8_t* uv = uvSrc + (row / 2) * uvStride;
        uint8_t* dp = dst + row * dstStride;
        for (int x = 0; x < w; ++x) {
            const int rx = x & 15;
            int du = uv[(x / 2) * 2] - 128;
            int dv = uv[(x / 2) * 2 + 1] - 128;
            int Y = yp[x] - 16;
            int r = (75 * Y + 102 * dv + 32) >> 6;
            int g = (75 * Y - 25 * du - 52 * dv + 32) >> 6;
            int b = (75 * Y + 129 * du + 32) >> 6;
            r = r < 0 ? 0 : (r > 255 ? 255 : r);
            g = g < 0 ? 0 : (g > 255 ? 255 : g);
            b = b < 0 ? 0 : (b > 255 ? 255 : b);
            int r5 = ((r << 5) + dR[ry][rx]) >> 8;
            int g6 = ((g << 6) + dG[ry][rx]) >> 8;
            int b5 = ((b << 5) + dB[ry][rx]) >> 8;
            if (r5 > 31) r5 = 31;
            if (g6 > 63) g6 = 63;
            if (b5 > 31) b5 = 31;
            uint16_t p = uint16_t((r5 << 11) | (g6 << 5) | b5);
            dp[x * 2] = uint8_t(p);
            dp[x * 2 + 1] = uint8_t(p >> 8);
        }
    }
}

struct Canvas {
    SwsContext* scaler = nullptr;
    bool fastLogged = false;
    int loggedFastSrcW = 0, loggedFastSrcH = 0, loggedFastOutW = 0, loggedFastOutH = 0;
    std::vector<uint8_t> bytes;
    size_t offset = 0;
    Rect image;
    int sourceWidth = 0, sourceHeight = 0;
    int sourceFormat = AV_PIX_FMT_NONE;
    AVPixelFormat destFormat = AV_PIX_FMT_NONE;
    ~Canvas() { sws_freeContext(scaler); }

    bool render(Page page, const AVFrame* f, bool split, uint32_t flags) {
        const char* compact_pipe = std::getenv("ALLPLAY_COMPACT_PIPE");
        const char* pixel_565 = std::getenv("ALLPLAY_PIXEL_565");
        const bool crop = compact_pipe && !std::strcmp(compact_pipe, "1") &&
                          page == Page::Video && split && f &&
                          f->width >= CARPLAY_NARROW && f->height >= CARPLAY_HEIGHT;
        const bool rgb565 = page == Page::Video && pixel_565 && !std::strcmp(pixel_565, "1");
        const int pixelBytes = rgb565 ? 2 : 4;
        const int width = crop ? CARPLAY_NARROW : nativeContent.w;
        const int height = crop ? CARPLAY_HEIGHT : nativeContent.h;
        bytes.resize(4 + size_t(width)*height*pixelBytes);
        const unsigned tag = nativeContent.w | (split ? CARPLAY_SPLIT_FRAME : 0) | flags;
        for (int i = 0; i < 4; ++i) bytes[i] = uint8_t(tag >> (8*i));
        offset = 0;
        image = {};
        uint8_t* pixels = bytes.data()+4;
        if (page != Page::Video) {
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
        image = crop ? Rect{0, 0, width, height} :
                compactFrame(*f) ? Rect{0, 0, f->width, f->height} : fitPhoneVideo(*f);
        if (image.w != width || image.h != height)
            std::memset(pixels, 0, bytes.size() - 4);
        const int srcW = crop ? CARPLAY_NARROW : f->width;
        const int srcH = crop ? CARPLAY_HEIGHT : f->height;
        if (crop && rgb565 && f->format == AV_PIX_FMT_VAAPI) {
            if (NativeVideo::convertCropRGB565(f, CARPLAY_NARROW, CARPLAY_HEIGHT,
                                               pixels, width * 2)) {
                if (!fastLogged || loggedFastSrcW != f->width || loggedFastSrcH != f->height ||
                    loggedFastOutW != width || loggedFastOutH != height) {
                    std::fprintf(stderr, "AllPlay video source=%dx%d content=%dx%d+0+0 format=nv12-fast crop=1 direct=1\n",
                                 f->width, f->height, width, height);
                    fastLogged = true;
                    loggedFastSrcW = f->width;
                    loggedFastSrcH = f->height;
                    loggedFastOutW = width;
                    loggedFastOutH = height;
                }
                if (split) image = nativeContent;
                return true;
            }
            auto copy = NativeVideo::download(f, CARPLAY_NARROW, CARPLAY_HEIGHT);
            if (copy) return render(page, copy.get(), split, flags);
            return false;
        }
        if (rgb565 && f->format == AV_PIX_FMT_NV12 && image.w == srcW && image.h == srcH &&
            image.x == 0 && image.y == 0 && srcW == f->width && srcH == f->height) {
            nv12_to_rgb565(pixels, width * 2, f->data[0], f->linesize[0],
                           f->data[1], f->linesize[1], width, height);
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
        const AVPixelFormat dstFormat = rgb565 ? AV_PIX_FMT_RGB565LE : AV_PIX_FMT_BGR0;
        if (!scaler || sourceWidth != srcW || sourceHeight != srcH ||
            sourceFormat != f->format || destFormat != dstFormat) {
            sourceWidth = srcW;
            sourceHeight = srcH;
            sourceFormat = f->format;
            destFormat = dstFormat;
            scaler = sws_getCachedContext(scaler, sourceWidth, sourceHeight, AVPixelFormat(sourceFormat),
                                          image.w, image.h, destFormat, SWS_BILINEAR,
                                          nullptr, nullptr, nullptr);
            if (!scaler) return false;
            std::fprintf(stderr, "AllPlay video source=%dx%d content=%dx%d+%d+%d format=%s\n",
                         f->width, f->height, image.w, image.h, image.x, image.y,
                         rgb565 ? "rgb565" : "bgr0");
        }
        uint8_t* out[4] = {pixels + (image.y*width + image.x)*pixelBytes};
        int stride[4] = {width*pixelBytes};
        if (sws_scale(scaler, f->data, f->linesize, 0, srcH, out, stride) != image.h)
            return false;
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
    Receiver& rx;
    Video& video;
    NativeVideo& output;
    allplay::VehicleInputs &inputs;
#ifdef ALLPLAY_PARK_VIDEO
    allplay::ParkDisplay &park;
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

    ~Pump() { touch.reset(rx); }

    // Sample only fully submitted, new decoder frames. Static picture refreshes
    // and layout redraws do not count. The compositor can still merge frames.
    Clock::time_point sampleStart{};
    uint64_t sampleFrame = 0, sampleWritten = 0, sampleProduced = 0;
    long long sampleAge = 0;
    void reportFrame(const NativeVideo::Timings* gpu) {
        const auto now = Clock::now();
        metrics.submit(arrival, micros(decoded), outputStart, micros(now), gpu, pipeStart);
        pacer.submitted(micros(now) - outputStart);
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
                         "dl_avg_ms=%.2f conv_avg_ms=%.2f render_n=%u\n",
                         seconds, (produced - sampleProduced) / seconds, sent / seconds,
                         (unsigned long long)skipped, (age-sampleAge) / (1000.0 * sent),
                         gpu ? "vaapi-pixmap" : "pipe",
                         !pacing ? "off" : pacer.synced(micros(now)) ? "present" : "software",
                         metrics.ptsFrames, stats.pacedFrames, stats.totalWait / (1000.0 * sent),
                         stats.maxWait / 1000.0, stats.touchFast, (long long)(micros(now) / 1000),
                         (unsigned long long)(produced - frame),
                         dbgRenderCount ? dbgDownloadUs / 1000.0 / dbgRenderCount : 0.0,
                         dbgRenderCount ? dbgConvertUs / 1000.0 / dbgRenderCount : 0.0,
                         dbgRenderCount);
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
        if (action == "timing") {
            rawTiming = nativeTags && a == 1 && b == 0;
        } else if (action == "vblank") {
            if (pacing && a >= 0 && b >= 0 && b < 1000000)
                pacer.vblank(int64_t(a) * 1000000 + b, micros(Clock::now()));
        } else if (action == "surface" && a > 0 && b > 0) {
            pacer.detach();
            touch.reset(rx);
            ++layout;
            if (output.attach(a, b)) sampleStart = {};
        } else if ((action == "layout" && (a == CARPLAY_NARROW || a == CARPLAY_WIDE) &&
             (b == 0 || b == 1)) || action == "viewport") {
            touch.reset(rx);
            ++layout; // Also refresh immediately when a replacement view announces itself.
            if (action == "layout") {
                pacer.detach();
                output.detach();
            } else areas.viewport(a, b);
        } else {
            const bool pressed = touch.pressed();
            const auto before = micros(Clock::now());
            touch.input(rx, action, a, b);
            if (pressed || touch.pressed()) {
                const auto now = micros(Clock::now());
                metrics.hidSend.add(now - before);
                pacer.touch(now);
            }
        }
    }

    int run() {
        if (fcntl(1, F_SETFL, fcntl(1, F_GETFL) | O_NONBLOCK) == -1) return 1;
        allplay::ReceiverStatus status;
        std::fprintf(stderr, "AllPlay video pacing=%s maxFPS=%d keyframes=on-demand\n",
                     pacing ? "on" : "off", nativeMaxFps);
        bool active = false;
        uint64_t source = 0;
        while (!stopping) {
            inputs.poll(rx);
#ifdef ALLPLAY_PARK_VIDEO
            const bool parkedVideo = park.update();
#endif
            const bool connected = rx.sessionActive();
            const bool connecting = !connected && rx.connecting();
            status.update(connected, connecting);
            status.inputs(inputs.ready());
            auto pic = video.snapshot();
            if (active && !connected) {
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
            if (canvas.offset == canvas.bytes.size()) {
                const bool fresh = page == Page::Video && frame != pic.number;
                const bool redraw = rendered != page || rendering != layout;
                if (redraw) pacer.reset();
                if (pacing && fresh) {
                    wake = pacer.schedule(pic.number, micros(pic.decoded), pic.frame->pts,
                                          micros(Clock::now()), touch.pressed(), redraw);
                }
                if (!wake && (fresh || redraw || Clock::now() >= refresh)) {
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
                    refresh = Clock::now() + 2s; // Heartbeat on static video and waiting pages.
                    const bool hardware = page == Page::Video && pic.frame->format == AV_PIX_FMT_VAAPI;
                    NativeVideo::Timings timings{};
                    if (hardware && output.present(pic.frame.get(), fresh, split, arrival, &timings, pic.codec)) {
                        touch.image = nativeContent;
                        if (fresh) reportFrame(&timings);
                        measure = false;
                    } else {
                        if (hardware) pacer.detach();
                        // Use a complete raw frame until the viewer publishes its pixmap.
                        if (hardware) {
                            const char* compact_pipe = std::getenv("ALLPLAY_COMPACT_PIPE");
                            const bool crop = compact_pipe && !std::strcmp(compact_pipe, "1") && split &&
                                              pic.frame && pic.frame->width >= CARPLAY_NARROW &&
                                              pic.frame->height >= CARPLAY_HEIGHT;
                            const char* pixel_565 = std::getenv("ALLPLAY_PIXEL_565");
                            const bool direct565 = crop && pixel_565 && !std::strcmp(pixel_565, "1");
                            const auto dlStart = Clock::now();
                            pic.frame = direct565 ? pic.frame
                                                  : (crop ? NativeVideo::download(pic.frame.get(), CARPLAY_NARROW, CARPLAY_HEIGHT)
                                                          : NativeVideo::download(pic.frame.get()));
                            const auto dlDone = Clock::now();
                            dbgDownloadDoneUs = micros(dlDone);
                            dbgDownloadUs += dbgDownloadDoneUs - micros(dlStart);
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
                        if (!canvas.render(page, pic.frame.get(), split, flags)) {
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
            int64_t wait = wake ? std::max<int64_t>(0, wake - micros(Clock::now())) : 50000;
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
    return pump.run();
}
} // namespace

void allplay_nv12_to_rgb565(uint8_t* dst, int dstStride,
                            const uint8_t* ySrc, int yStride,
                            const uint8_t* uvSrc, int uvStride, int w, int h) {
    nv12_to_rgb565(dst, dstStride, ySrc, yStride, uvSrc, uvStride, w, h);
}

int main(int argc, char** argv) {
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
