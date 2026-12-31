#include "video_pacing.h"
#include "video_quality.h"
#include "carplay_controls.h"
#include <cstdio>
#include <limits>

#define CHECK(check) do { if (!(check)) { \
    std::fprintf(stderr, "video pacing line %d: %s\n", __LINE__, #check); \
    std::abort(); \
} } while (0)

using allplay::VideoPacing;
constexpr int64_t base = 1000000;

static void interaction() {
    VideoPacing p;
    auto run = [&](unsigned n, int64_t t, bool pressed = false) {
        const int64_t pts = (n - 1) * 16667;
        return p.schedule(n, base + pts, pts, base + t, pressed, false);
    };
    CHECK(!run(1, 0));
    const auto due = run(2, 16667);
    CHECK(due == base + 18667);
    CHECK(run(2, 17000) == due); // an unrelated wakeup cannot shift the deadline
    p.touch(base + 17100);
    CHECK(!run(2, 17100)); // touch interrupted an already pending wait
    CHECK(!run(3, 33334));
    CHECK(!run(10, 150003, true)); // still held after the grace period
    p.touch(base + 152000);
    for (unsigned i = 11; i <= 17; ++i) CHECK(!run(i, (i - 1) * 16667));
    CHECK(p.sample.touchFast == 10 && p.sample.totalWait == 433);
    CHECK(run(18, 283339) > base + 283339);
    p.reset();
    CHECK(!run(18, 283340)); // reconfiguration never holds an old frame
}

static void clockAndSpikes() {
    VideoPacing p;
    p.vblank(base + 1, base);
    p.vblank(base - 100000, base);
    CHECK(!p.synced(base));
    p.vblank(base, base + 50);
    CHECK(p.synced(base + 50));
    CHECK(!p.schedule(1, base + 4000, 0, base + 4000, false, false));
    const int64_t due = p.schedule(2, base + 20667, 16667, base + 20667, false, false);
    CHECK(due == base + 25833); // next 60 Hz phase less the render budget
    const auto next = p.schedule(3, base + 21000, 33333, base + 21000, false, false);
    CHECK(next <= due && p.sample.replaced == 1);
    if (next) CHECK(!p.schedule(3, base + 21000, 33333, next, false, false));
    CHECK(!p.schedule(4, base + 49000, 50000, base + 49000, false, false));
    p.submitted(20000);
    CHECK(!p.schedule(5, base + 68000, 66667, base + 68000, false, false));
    CHECK(!p.synced(base + 1000000));
    p.detach();
    CHECK(!p.synced(base + 60000));
    CHECK(!p.schedule(6, base + 80000, 83333, base + 80000, false, false));
    CHECK(!p.schedule(7, base + 300000, 0, base + 300000, false, false));
    // Missing, regressing and discontinuous timestamps never create a long wait.
    int64_t invalid[] = {-1, 50001, 50001, 1, std::numeric_limits<int64_t>::max(), 2};
    int64_t now = base + 300000;
    unsigned n = 7;
    for (auto pts : invalid) {
        now += 16667;
        const auto deadline = p.schedule(++n, now, pts, now, false, false);
        CHECK(deadline <= now + VideoPacing::maxSoftWait);
        if (deadline) CHECK(!p.schedule(n, now, pts, deadline, false, false));
    }
}

// The decoder finishes 4 ms into each refresh. At 10 ms per output, the
// old 7.5 ms lead consistently missed scanout despite ample time to submit.
static void loadedDisplay() {
    VideoPacing p;
    unsigned missed = 0;
    for (int i = 0; i < 600; ++i) {
        const int64_t pts = (i * 1000000LL + 30) / 60;
        const auto blank = base + pts, decoded = blank + 4000;
        if (i % 30 == 0) p.vblank(blank, decoded);
        const auto due = p.schedule(i+1, decoded, pts, decoded, false, false);
        if (due) CHECK(!p.schedule(i+1, decoded, pts, due, false, false));
        const auto start = due ? due : decoded;
        if (start + 10000 > blank + 16667) ++missed;
        p.submitted(10000);
    }
    std::printf("60 Hz simulated 10 ms output: missed %u/600, max hold %lld us\n",
                missed, (long long)p.sample.maxWait);
    CHECK(!missed && p.sample.maxWait <= 667);
    // A spike bypasses pacing. Once the cost decays, normal smoothing resumes.
    p.submitted(16000);
    p.vblank(base + 10000000, base + 10004000);
    CHECK(!p.schedule(601, base + 10004000, 10000000, base + 10004000, false, false));
    for (int i = 0; i < 10; ++i) p.submitted(3000);
    CHECK(p.schedule(602, base + 10020667, 10016667, base + 10020667, false, false)
          == base + 10025833);

    // Repeated overload is a poor time to rephase the output. Return to
    // adaptive lead only after a stable run inside the frame budget.
    p.reset();
    CHECK(!p.schedule(1, base + 10004000, 0, base + 10004000, false, false));
    p.submitted(18000);
    for (int i = 1; i <= 15; ++i) {
        p.submitted(10000);
        const int64_t pts = (i * 1000000LL + 30) / 60;
        const auto decoded = base + 10004000 + pts;
        const auto due = p.schedule(i+1, decoded, pts, decoded, false, false);
        if (i == 14) CHECK(due - decoded == 4666);
        if (i == 15) CHECK(due - decoded == 667);
        if (due) CHECK(!p.schedule(i+1, decoded, pts, due, false, false));
    }
}

static void replay(bool present) {
    VideoPacing p;
    int64_t previous = 0, before = 0, after = 0;
    for (int i = 0; i < 600; ++i) {
        const auto pts = (i * 1000000LL + 30) / 60;
        const int noise[] = {0, 1200, -1300, 900, -700, 300, 0, -1400};
        const auto decoded = base + pts + 5000 + noise[i % 8];
        if (present && i % 30 == 0) p.vblank(base + pts, decoded);
        const auto due = p.schedule(i+1, decoded, pts, decoded, false, false);
        CHECK(due <= decoded + (present ? VideoPacing::maxSyncWait : VideoPacing::maxSoftWait));
        if (due) CHECK(!p.schedule(i+1, decoded, pts, due, false, false));
        const auto sent = due ? due : decoded;
        if (i > 1) {
            before += std::abs(noise[i%8] - noise[(i-1)%8]);
            after += std::abs(sent - previous - 16667);
        }
        previous = sent;
    }
    CHECK(after * 4 < before && !p.sample.replaced);
    std::printf("60 Hz %s simulated interval error %.3f -> %.3f ms, mean hold %.3f ms\n",
                present ? "present" : "software", before / 598000., after / 598000.,
                p.sample.totalWait / 600000.);
}

static void colorBudget() {
    VideoPacing p;
    p.vblank(base, base + 50);
    CHECK(!p.schedule(1, base + 4000, 0, base + 4000, false, false, true));
    CHECK(p.schedule(2, base + 20667, 16667, base + 20667, false, false, true) == base + 22667);
    CHECK(!p.schedule(2, base + 20667, 16667, base + 20700, true, false, true));
    CHECK(p.synced(base + 20700));
    allplay::VideoQuality q;
    int64_t now = base;
    auto upload = [&](int us) {
        CHECK(q.active(now));
        q.begin(now);
        CHECK(!q.active(now));
        now += us;
        q.finish(now);
    };
    upload(24000);
    upload(4000);
    upload(20000);
    upload(19000);
    upload(20000);
    CHECK(!q.active(now) && !q.active(now + 9999999));
    now += 10000000;
    upload(52000);
    CHECK(!q.active(now));
    const auto pause = now;
    auto nearest = [&](int us) {
        q.unfiltered(now, now + us);
        now += 16667;
    };
    for (int i = 0; i < 12; ++i) nearest(11000);
    CHECK(!q.active(now));
    now = pause + 1000000;
    nearest(12001);
    for (int i = 0; i < 11; ++i) nearest(11000);
    CHECK(!q.active(now));
    nearest(12000);
    CHECK(q.active(now));
}

static void detailBudget() {
    allplay::DetailBudget b;
    int64_t now = base, pts = 0;
    auto frame = [&](int interval, int local, int cost = 5000) {
        pts += interval;
        now += local;
        bool edge = b.motion(pts, now);
        b.measured(now, now + cost);
        return edge;
    };
    for (int i = 0; i < 100; ++i) CHECK(!frame(16667, 16667));
    for (int i = 0; i < 6; ++i) CHECK(!frame(16667, 33333));
    for (int i = 0; i < 6; ++i) CHECK(!frame(33333, 16667));
    CHECK(!frame(33333, 33333));
    CHECK(!frame(33333, 33333));
    CHECK(frame(33333, 33333, 18000));
    for (int i = 0; i < 30; ++i) CHECK(!frame(33333, 33333));
    CHECK(frame(33333, 33333));
    CHECK(!frame(16667, 16667));
    CHECK(!b.motion(-1, now));
}

int main() {
    detailBudget();
    colorBudget();
    interaction();
    clockAndSpikes();
    loadedDisplay();
    replay(false);
    replay(true);
    const auto tag = carplay_raw_timing(true, 8191000) | CARPLAY_SPLIT_FRAME | CARPLAY_WIDE;
    CHECK((tag & 0x1ffffu) == (CARPLAY_WIDE | CARPLAY_SPLIT_FRAME));
    CHECK(carplay_raw_received_us(tag, 8210222) == 8191000);
    CHECK(carplay_raw_decoder(tag) == CARPLAY_DECODE_UNKNOWN);
    CHECK(carplay_raw_decoder(CARPLAY_STATUS_FRAME | CARPLAY_WIDE) == CARPLAY_DECODE_UNKNOWN);
    CHECK(carplay_frame_codec(tag) == CARPLAY_CODEC_UNKNOWN);
    CHECK(carplay_frame_codec(CARPLAY_STATUS_FRAME | CARPLAY_WIDE) == CARPLAY_CODEC_UNKNOWN);
    const auto invalid = CARPLAY_CODEC_H264 | CARPLAY_CODEC_HEVC | CARPLAY_WIDE;
    CHECK(carplay_frame_codec(invalid) == CARPLAY_CODEC_UNKNOWN);
    CHECK((invalid & ~carplay_frame_codec(invalid)) != CARPLAY_WIDE);
    for (auto decoder : {CARPLAY_DECODE_HARDWARE, CARPLAY_DECODE_SOFTWARE}) {
        for (auto codec : {CARPLAY_CODEC_UNKNOWN, CARPLAY_CODEC_H264, CARPLAY_CODEC_HEVC}) {
            const auto marked = tag | decoder | codec;
            CHECK(carplay_raw_decoder(marked) == decoder);
            CHECK(carplay_frame_codec(marked) == codec);
            CHECK(carplay_frame_codec(CARPLAY_DIRECT_CLOCK | codec) == codec);
            CHECK((marked & ~(carplay_raw_decoder(marked) | carplay_frame_codec(marked))) == tag);
            CHECK(carplay_raw_received_us(marked, 8210222) == 8191000);
        }
    }
    CHECK(!carplay_raw_received_us(tag, 10222000));
    CHECK(!carplay_raw_received_us(carplay_raw_timing(false, 8191000), 8210000));
    CHECK(carplay_raw_timing(true, 0) == 0);
    std::puts("PASS pacing, HID priority, budget, burst replacement, clock expiry and raw timing");
}
