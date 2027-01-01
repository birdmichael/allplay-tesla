// Offline test of the media route protocol. No audio device or system daemon.
#include "media_route.h"
#include "music_onset.h"
#include "audio_output.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "car_audio.h"
#include "park_audio.h"
#include <alsa/asoundlib.h>
#include <opus/opus.h>

// Run the real PCM workers against a private daemon and null output only.
// Never connect to a factory bus, even when this test is run on Atom.
bool nativePlayerRunning() { std::abort(); }
bool pauseNativePlayback() { std::abort(); }
bool nativeMixerAvailable() { return false; }
MediaRoute::Playback nativePlayback() { std::abort(); }
static sockaddr_un endpoint{};
static std::atomic<int> writes{0}, writeError{0}, framesWritten{0};
extern "C" int __real_connect(int, const sockaddr*, socklen_t);
extern "C" int __wrap_connect(int fd, const sockaddr* addr, socklen_t size) {
    if (addr->sa_family != AF_UNIX) { errno = ECONNREFUSED; return -1; }
    if (!std::strcmp(reinterpret_cast<const sockaddr_un*>(addr)->sun_path, "/var/run/audiod/audiod.sock"))
        return __real_connect(fd, reinterpret_cast<const sockaddr*>(&endpoint), sizeof endpoint);
    return __real_connect(fd, addr, size);
}
extern "C" snd_pcm_sframes_t __real_snd_pcm_writei(snd_pcm_t*, const void*, snd_pcm_uframes_t);
extern "C" snd_pcm_sframes_t __wrap_snd_pcm_writei(snd_pcm_t* pcm, const void* data, snd_pcm_uframes_t n) {
    ++writes;
    framesWritten += int(n);
    int error = writeError.load();
    return error ? -error : __real_snd_pcm_writei(pcm, data, n);
}

namespace {
#define CHECK(test) do { if (!(test)) { \
    std::fprintf(stderr, "media route test failed at line %d: %s\n", __LINE__, #test); \
    std::exit(1); } } while (0)

void promptActivity(const char *dir) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Role = core::IAudioOutput::Role;
    PromptActivity activity;
    const auto start = Clock::now();
    CHECK(!activity.active(start));
    activity.written(start);
    CHECK(activity.active(start + 399ms) && !activity.active(start + 400ms));
    activity.written(start + 300ms);
    CHECK(activity.active(start + 600ms));
    activity.clear();

    // Isolated null PCMs only. Silent samples on the test page still count.
    const std::string path = std::string(dir) + "/asound.conf";
    auto *config = std::fopen(path.c_str(), "w");
    CHECK(config);
    std::fputs("pcm.music { type null }\npcm.guidance { type null }\npcm.mediaserver { type null }\n", config);
    CHECK(std::fclose(config) == 0 && setenv("ALSA_CONFIG_PATH", path.c_str(), 1) == 0);
    auto audio = makeAudioOutput("music", "guidance", false, &activity);
    auto main = audio->makeStream(Role::Main);
    auto prompt = audio->makeStream(Role::Alternate);
    auto write = [](core::IAudioOutput &stream) {
        const uint8_t data[960 * 2]{};
        stream.configure(core::AudioCodec::LPCM, 48000, 1);
        for (int i = 0; i < 4; ++i) stream.feed(data, sizeof data, i * 960);
    };
    auto stereo=audio->makeStream(Role::MediaPCM);
    const uint8_t music[960*4]={};
    stereo->configure(core::AudioCodec::LPCM,48000,2);
    for (unsigned i=0;i<12;i++) stereo->feed(music,sizeof music,i*960);
    stereo->reset();
    write(*main);
    std::this_thread::sleep_for(100ms);
    CHECK(!activity.active());
    write(*prompt);
    auto deadline = Clock::now() + 2s;
    while (!activity.active() && Clock::now() < deadline) std::this_thread::sleep_for(2ms);
    CHECK(activity.active());
    main->reset();
    prompt->reset();
    CHECK(activity.active()); // gap while a new 101 stream is set up
    auto fallback = makeAudioOutput("music", "missing", false, &activity)->makeStream(Role::Alternate);
    write(*fallback);
    deadline = Clock::now() + 200ms;
    while (activity.active() && Clock::now() < deadline) std::this_thread::sleep_for(2ms);
    CHECK(!activity.active());
    fallback->reset();
    std::puts("OK: wheel focus follows navigation PCM writes, short gaps, expiry and media fallback");
}

// Use the null music device created above. A 20 ms gap may add exactly
// one block, with or without in-band FEC. A different duration must add none.
void opusGap(bool fec) {
    using namespace std::chrono_literals;
    int error = 0;
    auto* enc = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &error);
    CHECK(error == OPUS_OK && enc);
    CHECK(opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(int(fec))) == OPUS_OK);
    CHECK(opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(15)) == OPUS_OK);
    auto out = makeAudioOutput("music", "");
    out->configure(core::AudioCodec::OPUS, 48000, 1);
    framesWritten = 0;
    for (int i = 0; i < 5; ++i) {
        int16_t samples[960];
        for (int j = 0; j < 960; ++j) samples[j] = (j % 80 - 40) * 200;
        uint8_t packet[1400];
        const int length = opus_encode(enc, samples, i == 4 ? 480 : 960, packet, sizeof packet);
        CHECK(length > 0);
        if (i == 1) continue;
        if (i == 0 || i == 2 || i == 4) out->concealOpusBefore(packet, length);
        out->feed(packet, length, 960*i);
    }
    opus_encoder_destroy(enc);
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (framesWritten < 4320 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(2ms);
    out->reset();
    CHECK(framesWritten == 4320);
    std::puts("OK: Opus gap adds one 20 ms block, no startup or duration change padding");
}

struct Daemon {
    std::atomic<const char*> owner{nullptr};
    std::atomic<bool> truncate{false}, acknowledgeOnly{false}, disabled{false}, wrongSink{false};
    std::atomic<const char*> extra{""}, flags{""};
    std::atomic<int> dumps{0}, enables{0}, disables{0};

    std::string reply(const std::string& line) {
        if (line == "stream-dump\n") {
            ++dumps;
            std::string text = "\nstream list:\n\n";
            const char* who = owner.load();
            const std::string name = who ? "mediaserver" : "chromium-app";
            text += "stream: " + name + "\n\towner: " + (who ? who : "chromium") +
                    "\n\trole: ROLE_MUSIC\n\tenabled: " + (disabled ? "0" : "1") + "\n\tpersist: 1\n\tpcm: " + name +
                    "\n\tsink: " + (wrongSink ? "SINK_OTHER" : "SINK_CABIN") + "\n\tvolume: 1.000000\n\tsink_dev: SINK_DEV_MEDIA0\n\n";
            text += extra.load();
            text += "state:\n";
            text += flags.load();
            if (!truncate) text += "ok\n";
            return text;
        }
        if (line == "stream allplay enable mediaserver cabin\n") {
            CHECK(!owner.load() && !truncate);
            if (!acknowledgeOnly) owner = "allplay";
            ++enables;
        } else {
            CHECK(line == "stream allplay disable mediaserver\n");
            CHECK(owner.load() && !std::strcmp(owner.load(), "allplay") && !truncate);
            owner = nullptr;
            ++disables;
        }
        return "ok\n";
    }

    void serve(int listener) {
        for (;;) {
            int fd = accept(listener, nullptr, nullptr);
            if (fd < 0) return;  // listener shutdown
            std::string line;
            char ch;
            while (recv(fd, &ch, 1, 0) == 1) {
                line += ch;
                CHECK(line.size() < 128);
                if (ch != '\n') continue;
                auto text = reply(line);
                CHECK(send(fd, text.data(), text.size(), MSG_NOSIGNAL) == ssize_t(text.size()));
                line.clear();
                if (truncate) break;  // EOF before the final acknowledgement
            }
            CHECK(line.empty());
            close(fd);
        }
    }
};

void routeChanges(Daemon& daemon) {
    using namespace std::chrono_literals;
    const int starts = daemon.enables, stops = daemon.disables;
    for (auto flag : {"a2dp_active: 1\n", "call_active: 1\n", "ecall_active: 1\n",
                      "soc_call_active: 1\n", "bt_headset_active: 1\n", "bt_headset_active:1\n",
                      "a2dp_active:1\n", "a2dp_active: ?\n"}) {
        daemon.flags = flag;
        CHECK(!MediaRoute(endpoint.sun_path).acquire());
    }
    daemon.flags = "a2dp_active: 0\nbt_headset_active:0\nmusic_active: 1\n";
    daemon.extra = "stream: chromium-app\nowner: master-source-controller\n"
                   "role: ROLE_MUSIC\nenabled: 1\npcm: chromium-app\nsink: SINK_CABIN\n"
                   "sink_dev: SINK_DEV_MEDIA0\n";
    CHECK(!MediaRoute(endpoint.sun_path).acquire());
    daemon.owner = "allplay";
    CHECK(!MediaRoute(endpoint.sun_path).acquire());
    daemon.extra = "";
    daemon.owner = "allplay";
    daemon.disabled = true;
    CHECK(!MediaRoute(endpoint.sun_path).acquire());
    daemon.disabled = false;
    daemon.wrongSink = true;
    CHECK(!MediaRoute(endpoint.sun_path).acquire());
    daemon.wrongSink = false;
    CHECK(daemon.enables == starts && daemon.disables == stops);
    daemon.owner = "master-source-controller";
    CHECK(!MediaRoute(endpoint.sun_path).acquire());
    daemon.owner = "usb";
    daemon.extra = "stream: a2dp\nowner: master-source-controller\n"
                   "enabled: 1\npcm: a2dp\nsink: SINK_CABIN\n";
    daemon.flags = "a2dp_active: 0\nmusic_active: 1\n";
    {
        MediaRoute idleBluetooth(endpoint.sun_path);
        CHECK(idleBluetooth.acquire());
        idleBluetooth.release();
        CHECK(daemon.enables == starts && daemon.disables == stops);
    }
    daemon.extra = "";
    daemon.owner = nullptr;
    daemon.acknowledgeOnly = true;
    MediaRoute unconfirmed(endpoint.sun_path);
    CHECK(!unconfirmed.acquire() && !unconfirmed.valid());
    CHECK(daemon.enables == starts + 1);
    daemon.acknowledgeOnly = false;
    MediaRoute route(endpoint.sun_path);
    CHECK(route.acquire() && route.acquire());
    daemon.owner = "master-source-controller";
    for (int i = 0; i < 150 && route.valid(); ++i) std::this_thread::sleep_for(20ms);
    CHECK(!route.valid() && !route.acquire());
    route.release();
    route.release();
    CHECK(daemon.disables == stops);
    daemon.owner = nullptr;
}

void webPlayback(Daemon& daemon) {
    using namespace std::chrono_literals;
    using Playback = MediaRoute::Playback;
    static std::atomic<Playback> player{Playback::paused};
    auto sample = [] { return player.load(); };
    // No subscription / no web stream. Selection alone must not hold PCM.
    daemon.flags = "music_active:1\na2dp_active:0\ncall_active:0\necall_active:0\nsoc_call_active:0\nbt_headset_active:0\n";
    for (auto state : {Playback::playing, Playback::transitioning, Playback::paused}) {
        player = state;
        MediaRoute route(endpoint.sun_path, sample, true);
        const char *device = "mediaserver";
        CHECK(route.acquire(&device) == (state == Playback::paused));
        if (state == Playback::paused) {
            CHECK(!std::strcmp(device, "mediaserver") && daemon.owner.load());
            route.release();
            CHECK(!daemon.owner.load());
        }
    }
    daemon.flags = "a2dp_active: 0\n";
    const int starts = daemon.enables, stops = daemon.disables;
    const char *missing = "mediaserver";
    CHECK(!MediaRoute(endpoint.sun_path, sample, true).acquire(&missing));
    daemon.flags = "a2dp_active: 0\nmusic_active: 1\nbt_headset_active:0\n";
    daemon.extra = "stream: chromium-app\nowner: master-source-controller\n"
                   "role: ROLE_MUSIC\nenabled: 1\npcm: chromium-app\nsink: SINK_CABIN\n"
                   "sink_dev: SINK_DEV_MEDIA0\n";
    daemon.owner = "usb";
    for (auto state : {Playback::paused, Playback::playing, Playback::transitioning}) {
        player = state;
        MediaRoute legacy(endpoint.sun_path, sample);
        const char *device = "mediaserver";
        CHECK(legacy.acquire(&device) == (state == Playback::paused));
        CHECK(!std::strcmp(device, "mediaserver"));
        legacy.release();
    }
    daemon.owner = nullptr;
    for (auto state : {Playback::unknown, Playback::playing, Playback::transitioning}) {
        player = state;
        MediaRoute route(endpoint.sun_path, sample, true);
        const char *pcm = "mediaserver";
        CHECK(!route.acquire(&pcm) && route.blocked() && !route.takePause(7));
    }
    for (auto state : {Playback::playing, Playback::transitioning, Playback::unknown}) {
        player = Playback::paused;
        MediaRoute route(endpoint.sun_path, sample, true);
        const char *pcm = "mediaserver";
        CHECK(route.acquire(&pcm) && !std::strcmp(pcm,"chromium_app"));
        CHECK(!route.acquire()); // caller must support the borrowed PCM
        route.musicWritten(route.beginMusic(), 7);
        player = state;
        for (int i=0; i<100 && route.valid(); ++i) std::this_thread::sleep_for(10ms);
        CHECK(!route.valid() && route.blocked());
        CHECK(route.transientLoss() == (state == Playback::unknown));
        CHECK(!route.transientLoss()); // only one expedited retry
        CHECK(route.takePause(7) == (state != Playback::unknown));
        CHECK(!route.takePause(7));
        route.release();
    }
    // A transient missing player field must stop PCM immediately. Only a
    // subsequent positive takeover may pause the phone, even after close.
    for (auto next : {Playback::playing, Playback::paused, Playback::unknown}) {
        player = Playback::paused;
        MediaRoute route(endpoint.sun_path, sample, true);
        const char *pcm = "mediaserver";
        CHECK(route.acquire(&pcm));
        route.musicWritten(route.beginMusic(), 12);
        player = Playback::unknown;
        for (int i=0; i<100 && route.valid(); ++i) std::this_thread::sleep_for(10ms);
        CHECK(!route.valid() && !route.takePause(12));
        route.release();
        player = next;
        bool paused = false;
        for (int i=0; i<55 && !paused; ++i) {
            std::this_thread::sleep_for(10ms);
            paused = route.takePause(12);
        }
        CHECK(paused == (next == Playback::playing) && !route.takePause(12));
        // The retry hint by itself must never grant playback or issue a
        // pause. Re-read the mixer state even if the player recovered.
        CHECK(!route.valid());
        CHECK(route.transientLoss() == (next != Playback::playing)); // confirmed takeover cancels retry
        CHECK(route.acquire(&pcm) == (next == Playback::paused));
        if (next == Playback::paused) {
            CHECK(route.valid() && !route.blocked());
            route.release();
        } else {
            CHECK(!route.valid());
        }
    }
    for (bool stale : {false,true}) {
        player = Playback::paused;
        MediaRoute route(endpoint.sun_path, sample, true);
        const char *pcm = "mediaserver";
        CHECK(route.acquire(&pcm));
        if (stale) route.musicWritten(route.beginMusic(), 7);
        player = Playback::transitioning;
        for (int i=0; i<100 && route.valid(); ++i) std::this_thread::sleep_for(10ms);
        CHECK(!route.valid() && !route.takePause(8) && !route.takePause(7));
        route.release();
    }
    player = Playback::paused;
    for (auto flag : {"a2dp_active: 1\n", "a2dp_active: 0\ncall_active: 1\n",
                      "a2dp_active: 0\necall_active: 1\n", "music_active: 1\n"}) {
        daemon.flags = flag;
        const char *pcm = "mediaserver";
        CHECK(!MediaRoute(endpoint.sun_path,sample,true).acquire(&pcm));
    }
    // Native music can start before the first AAC SETUP. The last player
    // retains the buttons on pause, never across a phone session change.
    {
        static std::atomic<bool> nativeRunning{false};
        MediaRoute route(endpoint.sun_path, sample, true, nullptr, [] {return nativeRunning.load();});
        route.recover();
        CHECK(!route.nativeWheel(20));
        nativeRunning = true;
        for (int i=0; i<150 && !route.nativeWheel(20); ++i) std::this_thread::sleep_for(10ms);
        CHECK(route.nativeWheel(20));
        nativeRunning = false;
        player = Playback::paused;
        daemon.flags = "a2dp_active:0\nmusic_active:1\n";
        const char *device = "mediaserver";
        CHECK(route.acquire(&device));
        CHECK(route.nativeWheel(20)); // open or a prompt alone never takes the keys
        const auto stream = route.beginMusic();
        route.musicWritten(stream, 20);
        CHECK(!route.nativeWheel(20));
        route.endMusic(stream);
        route.release();
        CHECK(!route.nativeWheel(20));
        CHECK(route.acquire(&device));
        route.musicWritten(route.beginMusic(), 20);
        player = Playback::playing;
        for (int i=0; i<120 && !route.nativeWheel(20); ++i) std::this_thread::sleep_for(10ms);
        CHECK(route.nativeWheel(20) && route.takePause(20));
        route.release();
        CHECK(route.nativeWheel(20) && !route.nativeWheel(21) && !route.nativeWheel(0));
    }
    static int pauses = 0;
    static Playback afterPause = Playback::paused;
    auto pause = [] { ++pauses; player = afterPause; return true; };
    const auto start = [] { return true; };
    const char *pcm = "mediaserver";
    constexpr auto safe = "music_active: 1\na2dp_active:0\ncall_active:0\necall_active:0\n"
                          "soc_call_active:0\nbt_headset_active:0\n";
    // A single missing snapshot may keep the existing PCM only after a
    // second complete check on the same mixer. No pause or re-open needed.
    daemon.flags = safe;
    static std::atomic<int> reads{0};
    static std::atomic<bool> verifying{false};
    static std::atomic<Playback> second{Playback::paused};
    static std::atomic<bool> slow{false};
    const auto intermittent = [] {
        int n = ++reads;
        if (n == 2) return Playback::unknown;
        if (n == 3) {
            verifying = true;
            std::this_thread::sleep_for(slow ? 110ms : 20ms);
            return second.load();
        }
        return Playback::paused;
    };
    for (int mode : {0, 1, 2, 3, 4}) {
        reads = 0;
        verifying = false;
        slow = mode == 3;
        second = mode == 1 ? Playback::playing : Playback::paused;
        daemon.flags = safe;
        MediaRoute route(endpoint.sun_path, intermittent, true);
        CHECK(route.acquire(&pcm));
        route.musicWritten(route.beginMusic(), 444);
        if (mode == 2) daemon.flags = "music_active:1\na2dp_active:0\ncall_active:1\n";
        if (mode == 4) daemon.flags = "music_active:1\na2dp_active:0\n";
        std::atomic<bool> stop{false};
        for (int n=0; n<1200 && !verifying && route.valid(); ++n) std::this_thread::sleep_for(1ms);
        CHECK(verifying || !route.valid());
        CHECK(route.waitWritable(stop) == (mode == 0));
        for (int n=0; n<150 && mode && route.valid(); ++n) std::this_thread::sleep_for(1ms);
        CHECK(route.valid() == (mode == 0));
        CHECK(route.takePause(444) == (mode == 1));
        CHECK(!route.takePause(444));
        route.release();
    }
    daemon.flags = safe;
    // Reproduce a missing QtCar status provider across several attempts.
    // A fresh paused snapshot can resume audio without sending a pause.
    {
        MediaRoute route(endpoint.sun_path, sample, true, pause);
        const int before = pauses;
        player = Playback::unknown;
        for (int i=0; i<4; ++i) {
            CHECK(!route.acquire(&pcm));
            CHECK(route.playerUnavailable() && !route.valid());
            if (i<3) std::this_thread::sleep_for(140ms);
        }
        player = Playback::paused;
        std::this_thread::sleep_for(400ms);
        CHECK(route.acquire(&pcm));
        CHECK(!route.playerUnavailable() && route.valid() && pauses == before);
        route.release();
    }
    // On Atom the web player detached ~1.5 seconds before A2DP was
    // active, well after all immediate player rechecks had finished.
    const auto web = daemon.extra.load();
    for (int mode : {0, 1, 2, 3}) {
        daemon.flags = safe;
        daemon.extra = web;
        player = Playback::paused;
        MediaRoute route(endpoint.sun_path, sample, true, pause);
        CHECK(route.acquire(&pcm));
        const auto stream = route.beginMusic();
        CHECK(!route.nativeWheel(16));
        route.musicWritten(stream, 16);
        player = Playback::unknown;
        for (int i=0; i<100 && route.valid(); ++i) std::this_thread::sleep_for(10ms);
        CHECK(!route.valid());
        route.release();
        std::this_thread::sleep_for(mode == 0 ? 1550ms : 500ms);
        CHECK(!route.takePause(16));
        if (mode == 1) route.endMusic(stream);
        if (mode == 2) route.beginMusic();
        daemon.extra = "stream: a2dp\nowner: master-source-controller\n"
                       "role: ROLE_MUSIC\nenabled: 1\npcm: a2dp\nsink: SINK_CABIN\n";
        daemon.flags = mode == 3 ?
            "music_active:1\na2dp_active:1\ncall_active:1\necall_active:0\nsoc_call_active:0\nbt_headset_active:0\n" :
            "music_active:1\na2dp_active:1\ncall_active:0\necall_active:0\nsoc_call_active:0\nbt_headset_active:0\n";
        CHECK(!route.acquire(&pcm));
        CHECK(route.takePause(16) == (mode == 0));
        CHECK(route.nativeWheel(16) == (mode != 3));
        CHECK(!route.acquire(&pcm, start) && !route.takePause(16) && !pauses);
    }
    daemon.extra = web;
    player = Playback::playing;
    for (auto flags : {"music_active:1\na2dp_active:0\n", "a2dp_active:1\n",
                       "a2dp_active:0\ncall_active:1\nmusic_active:1\necall_active:0\n"
                       "soc_call_active:0\nbt_headset_active:0\n"}) {
        daemon.flags = flags;
        CHECK(!MediaRoute(endpoint.sun_path, sample, true, pause).acquire(&pcm, start));
    }
    daemon.flags = safe;
    CHECK(!MediaRoute(endpoint.sun_path, sample, true, pause).acquire(&pcm));
    CHECK(!MediaRoute(endpoint.sun_path, sample, true, pause).acquire(&pcm, [] {return false;}));
    for (auto state : {Playback::transitioning, Playback::unknown}) {
        player = state;
        CHECK(!MediaRoute(endpoint.sun_path, sample, true, pause).acquire(&pcm, start));
    }
    CHECK(!pauses);
    // SETUP can precede a usable control channel. Retain only the original
    // play intent while waiting for controls or a consistent player reading.
    for (bool lateControls : {false, true}) {
        const int before = pauses;
        MediaRoute route(endpoint.sun_path, sample, true, pause);
        player = lateControls ? Playback::playing : Playback::unknown;
        bool retry = false;
        CHECK(!route.acquire(&pcm, [=]{return !lateControls;}, &retry));
        CHECK(retry && route.blocked() && !route.valid() && pauses == before);
        CHECK(route.waitingForPlayer() != lateControls);
        CHECK(route.transientLoss() && !route.transientLoss());
        player = Playback::playing;
        afterPause = Playback::paused;
        CHECK(route.acquire(&pcm, start, &retry));
        CHECK(!retry && pauses == before+1 && !route.waitingForPlayer());
        route.release();
    }
    {
        bool retry = true;
        MediaRoute route(endpoint.sun_path, sample, true, pause);
        player = Playback::playing;
        afterPause = Playback::unknown;
        const int before = pauses;
        CHECK(!route.acquire(&pcm, start, &retry));
        CHECK(!retry && pauses == before+1);
        CHECK(!route.acquire(&pcm) && pauses == before+1);
        daemon.flags = "music_active:1\na2dp_active:0\ncall_active:1\necall_active:0\nsoc_call_active:0\nbt_headset_active:0\n";
        CHECK(!route.acquire(&pcm, start, &retry));
        CHECK(!retry && pauses == before+1);
        daemon.flags = safe;
    }
    for (auto next : {Playback::playing, Playback::unknown, Playback::paused}) {
        player = Playback::playing;
        afterPause = next;
        int before = pauses;
        MediaRoute route(endpoint.sun_path, sample, true, pause);
        CHECK(route.acquire(&pcm, start) == (next == Playback::paused));
        CHECK(pauses == before + 1);
        if (next == Playback::paused) {
            CHECK(!std::strcmp(pcm, "chromium_app"));
            route.musicWritten(route.beginMusic(), 9);
            player = Playback::playing;
            for (int i=0; i<100 && route.valid(); ++i) std::this_thread::sleep_for(10ms);
            CHECK(!route.valid() && route.takePause(9) && !route.takePause(9));
            route.release();
        }
        CHECK(!route.acquire(&pcm) && pauses == before + 1); // passive retry cannot issue pause
        if (next == Playback::paused) {
            CHECK(route.acquire(&pcm, start) && pauses == before + 2); // immediate new play
            route.release();
        }
    }
    player = Playback::playing;
    CHECK(!MediaRoute(endpoint.sun_path, sample, true, [] { return false; }).acquire(&pcm, start));
    CHECK(!MediaRoute(endpoint.sun_path, sample, true, pause).acquire(&pcm, [] {
        return player == Playback::playing; // phone stopped during handoff
    }));
    // Retain the live stream across long quiet passages, but discard a
    // queued pause when the stream ends or a newer stream replaces it.
    for (int mode : {0, 1, 2}) {
        player = Playback::paused;
        MediaRoute route(endpoint.sun_path, sample, true, pause);
        const auto stream = route.beginMusic();
        CHECK(route.acquire(&pcm));
        route.musicWritten(stream, 12);
        if (!mode) std::this_thread::sleep_for(1600ms);
        player = Playback::playing;
        for (int i=0; i<100 && route.valid(); ++i) std::this_thread::sleep_for(10ms);
        CHECK(!route.valid());
        if (mode == 1) route.endMusic(stream);
        if (mode == 2) {
            const auto newer = route.beginMusic();
            route.endMusic(stream);
            CHECK(newer != stream);
        }
        CHECK(route.takePause(12) == (mode == 0));
        CHECK(!route.takePause(12));
        route.release();
    }
    MusicOnset onset;
    using Action = MusicOnset::Action;
    for (int i=0; i<400; ++i) CHECK(onset.observe(false, true, false) == Action::prime);
    CHECK(onset.observe(true, false, false) == Action::play);
    CHECK(onset.observe(true, false, true) == Action::continueStream);
    CHECK(onset.observe(false, false, true) == Action::continueStream);
    CHECK(onset.observe(true, false, true) == Action::continueStream);
    CHECK(onset.observe(false, true, true) == Action::prime);
    CHECK(onset.observe(true, false, true) == Action::play);
    CHECK(onset.observe(true, false, true) == Action::continueStream);
    MusicOnset disabled;
    disabled.mute();
    CHECK(disabled.observe(true, false, false) == Action::continueStream);
    std::puts("OK: immediate handoff, late start, same-stream resume, silence and stale stream cancellation");
    CHECK(daemon.enables == starts && daemon.disables == stops);
    daemon.extra = "";
    daemon.flags = "a2dp_active: 0\n";
}

void playbackChanges(Daemon& daemon, const char* dir) {
    using namespace std::chrono_literals;
    auto audio = makeAudioOutput("mediaserver", "guidance", true);
    auto start = [&] { audio->configure(core::AudioCodec::LPCM, 48000, 2); };
    auto feed = [&](int count) {
        const uint8_t samples[3840]{};
        for (int i = 0; i < count; ++i) {
            audio->feed(samples, sizeof samples, i * 960);
            std::this_thread::sleep_for(20ms);
        }
    };
    std::string path = std::string(dir) + "/audio-switch";
    CHECK(!setenv("ALLPLAY_ROOTD_CAR_AUDIO", path.c_str(), 1));
    int enables = daemon.enables;
    writes = 0;
    start();
    feed(10); // missing switch
    CHECK(car_audio_publish(nullptr, false));
    feed(15);
    allplay::ParkAudio parked;
    parked.permitUntil(UINT64_MAX);
    int16_t silence[960 * 2]{};
    CHECK(!parked.write(silence, 960));
    CHECK(!writes && daemon.enables == enables);
    CHECK(car_audio_publish(nullptr, true));
    feed(30);
    CHECK(writes && daemon.enables == ++enables);
    daemon.flags = "a2dp_active: 1\n";
    feed(70);
    int stopped = writes;
    feed(15);
    CHECK(stopped == writes && !daemon.owner.load());
    daemon.flags = "a2dp_active: 0\n";
    feed(150);
    CHECK(writes > stopped && daemon.enables == ++enables);
    writeError = EINVAL;
    feed(75);
    CHECK(!daemon.owner.load() && daemon.enables == enables);
    audio->reset();
    start();
    feed(20);
    CHECK(daemon.enables == enables); // new SETUP cannot loop on hard error
    writeError = 0;
    updateAudioMix({}, true);
    feed(70);
    CHECK(daemon.enables == ++enables && daemon.owner.load());
    const int before = writes;
    writeError = EPIPE;
    feed(65);
    CHECK(writes == before + 2 && !daemon.owner.load() && daemon.enables == enables);
    writeError = 0;
    audio->reset();
    updateAudioMix({}, true);
    CHECK(!daemon.owner.load());
    CHECK(parked.write(silence, 960));
    for (int i = 0; i < 100 && !daemon.owner.load(); ++i) std::this_thread::sleep_for(10ms);
    CHECK(daemon.owner.load());
    CHECK(car_audio_publish(nullptr, false));
    for (int i = 0; i < 100 && daemon.owner.load(); ++i) std::this_thread::sleep_for(10ms);
    CHECK(!daemon.owner.load() && !parked.write(silence, 960));
    CHECK(unlink(path.c_str()) == 0);
}
} // namespace

int main() {
    char dir[] = "/tmp/allplay-route-XXXXXX";
    CHECK(mkdtemp(dir));
    promptActivity(dir);
    opusGap(false);
    opusGap(true);
    auto& addr = endpoint;
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof addr.sun_path, "%s/audiod.sock", dir);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(listener >= 0 && bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    CHECK(listen(listener, 4) == 0);
    Daemon daemon;
    std::thread server([&] { daemon.serve(listener); });
    {
        MediaRoute route(addr.sun_path);
        CHECK(route.acquire() && route.acquire());
        route.release();
        CHECK(daemon.dumps == 2 && daemon.enables == 1 && daemon.disables == 0);
        route.release();
        CHECK(daemon.dumps == 3 && daemon.disables == 1);

        daemon.owner = "usb";
        route.recover();
        CHECK(route.acquire());
        route.release();
        CHECK(daemon.enables == 1 && daemon.disables == 1);

        daemon.owner = nullptr;
        CHECK(route.acquire());
        daemon.owner = "master-source-controller";
        route.release();
        CHECK(daemon.enables == 2 && daemon.disables == 1);

        daemon.owner = nullptr;
        daemon.truncate = true;
        CHECK(!route.acquire());
        daemon.owner = "allplay";
        route.recover();
        CHECK(daemon.enables == 2 && daemon.disables == 1);
        daemon.truncate = false;
        route.recover();
        CHECK(daemon.disables == 2 && !daemon.owner.load());
    }
    routeChanges(daemon);
    webPlayback(daemon);
    playbackChanges(daemon, dir);
    shutdown(listener, SHUT_RDWR);
    server.join();
    close(listener);
    CHECK(unlink((std::string(dir) + "/asound.conf").c_str()) == 0);
    CHECK(unlink(addr.sun_path) == 0 && rmdir(dir) == 0);
    {
        using P = MediaRoute::Playback;
        CHECK(classifyNativePlayback("0", "detach", "<invalid>") == P::paused);
        CHECK(classifyNativePlayback("0", "DETACH", "<invalid>") == P::paused);
        CHECK(classifyNativePlayback("0", "detach", "paused") == P::paused);
        CHECK(classifyNativePlayback("0", "detach", "stopped") == P::paused);
        CHECK(classifyNativePlayback("0", "paused", "<invalid>") == P::paused);
        CHECK(classifyNativePlayback("0", "stopped", "<invalid>") == P::paused);
        CHECK(classifyNativePlayback("0", "paused", "paused") == P::paused);
        CHECK(classifyNativePlayback("0", "stopped", "stopped") == P::paused);
        // Missing, empty, unknown or malformed signals are idle too.
        CHECK(classifyNativePlayback("", "", "") == P::paused);
        CHECK(classifyNativePlayback("0", "", "") == P::paused);
        CHECK(classifyNativePlayback("0", "<invalid>", "<invalid>") == P::paused);
        CHECK(classifyNativePlayback("0", "buffering", "paused") == P::paused);
        CHECK(classifyNativePlayback("0", "detach", "buffering") == P::paused);
        CHECK(classifyNativePlayback("0", "loading", "<invalid>") == P::paused);
        CHECK(classifyNativePlayback("2", "detach", "<invalid>") == P::paused);
        CHECK(classifyNativePlayback("<invalid>", "", "") == P::paused);
        // Active or transitioning native playback must never be treated as paused.
        CHECK(classifyNativePlayback("0", "playing", "playing") == P::playing);
        CHECK(classifyNativePlayback("0", "PLAYING", "Playing") == P::playing);
        CHECK(classifyNativePlayback("0", "playing", "<invalid>") == P::transitioning);
        CHECK(classifyNativePlayback("0", "detach", "playing") == P::transitioning);
        CHECK(classifyNativePlayback("0", "paused", "playing") == P::transitioning);
        CHECK(classifyNativePlayback("", "playing", "") == P::transitioning);
        for (auto source : {"1", "0", "unknown", ""}) {
            CHECK(classifyNativePlayback(source, "detach", "<invalid>") == P::paused);
            CHECK(classifyNativePlayback(source, "paused", "paused") == P::paused);
            CHECK(classifyNativePlayback(source, "playing", "playing") == P::playing);
            CHECK(classifyNativePlayback(source, "", "playing") == P::transitioning);
        }
    }
    std::puts("OK: shared audio route, owner changes, truncated dump, native playback classification and recovery");
}
