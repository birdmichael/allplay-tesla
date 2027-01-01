#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <strings.h>
#include <thread>

// A single receiver may play music and Siri at the same time. Keep one cabin
// route until the last PCM closes. A route provided by another app is borrowed.
class MediaRoute {
public:
    enum class Playback { unknown, paused, playing, transitioning, otherSource };
    using ReadPlayback = Playback (*)();
    using PauseNative = bool (*)();
    using IdlePlaying = bool (*)();
    using MusicStart = std::function<bool()>;
    explicit MediaRoute(const char* socketPath, ReadPlayback read = nullptr, bool mixerOnly = false,
                        PauseNative pause = nullptr, IdlePlaying idle = nullptr)
        : path(socketPath), readPlayback(read), nativeMixerOnly(mixerOnly), pauseNative(pause),
          idlePlaying(idle) {}
    ~MediaRoute();
    // retryStart is only for a pending first audible block. Once a native
    // pause was attempted, the same play action cannot send it again.
    bool acquire(const char** device = nullptr, const MusicStart& start = {},
                 bool* retryStart = nullptr);
    bool waitingForPlayer() const { return waiting.load(); }
    bool playerUnavailable() const { return unavailable.load() && !fault.load(); }
    // Stream identity is independent of the phone connection. One phone
    // can stop and restart AAC without reconnecting the control channel.
    uint64_t beginMusic();
    void endMusic(uint64_t stream);
    void musicWritten(uint64_t stream, uint64_t generation);
    bool takePause(uint64_t generation);
    // Auto keeps the last confirmed player while paused. Reading the target
    // never waits for a route query on the audio worker.
    bool nativeWheel(uint64_t generation);
    bool blocked() const { return held.load(); }
    // A hint to shorten one retry, never permission to write PCM.
    bool transientLoss() { return transient.exchange(false) && !fault.load(); }
    bool failed() const { return fault.load(); }
    bool valid() const { return !revoked.load() && !fault.load(); }
    // An unconfirmed player read freezes PCM writes, not the decoder.
    bool waitWritable(const std::atomic<bool>& stop);
    // A hard PCM failure affects all users of the cabin route. Only a
    // deliberate repair can rearm it, never a new audio packet or SETUP.
    void fail() { revoked.store(true); fault.store(true); }
    void repair();
    void release();
    void recover();
private:
    enum class State { error, absent, owned, shared, web, busy };
    struct Snapshot {
        State state = State::error;
        std::string owner;
        bool native = false;
        bool takeover = false;
        bool canPause = false;
        bool playerUnknown = false;
        bool bluetoothPlaying = false;
        bool priorityBusy = false;
        bool priorityKnown = false;
    };
    using Clock = std::chrono::steady_clock;
    const std::string path;
    const ReadPlayback readPlayback;
    const bool nativeMixerOnly;
    const PauseNative pauseNative;
    const IdlePlaying idlePlaying;
    std::mutex mutex;
    unsigned users = 0;
    Snapshot active;
    Clock::time_point retryAfter{};
    std::atomic<bool> fault{false}, revoked{true};
    std::atomic<bool> held{false}, transient{false}, waiting{false}, unavailable{false};
    unsigned pendingReads = 0;
    Clock::time_point nextHoldLog{};
    // Never take the route lock or perform I/O under this lock.
    std::mutex musicMutex;
    uint64_t sequence = 0, currentStream = 0, musicGeneration = 0, pauseGeneration = 0;
    uint64_t deferredGeneration = 0;
    uint64_t wheelSession = 0;
    bool wheelCar = false;
    std::thread monitor;
    std::condition_variable changed;
    std::atomic<bool> checking{false};
    std::mutex checkMutex;
    std::condition_variable checked;
    bool stopping = false;

    bool request(const char* command, std::string& reply) const;
    Snapshot status() const;
    void finishCheck();
    void confirmUnknown(std::unique_lock<std::mutex>& lock);
    void revoke(std::unique_lock<std::mutex>& lock, bool takeover, bool recheck);
    bool startMonitor();
    void watch();
    void disableIfOwned();
};

inline MediaRoute::Playback classifyNativePlayback(
    std::string_view source, std::string_view music, std::string_view gui,
    const char** reason = nullptr) {
    using Playback = MediaRoute::Playback;
    auto eq = [](std::string_view a, std::string_view b) {
        return a.size() == b.size() && strncasecmp(a.data(), b.data(), a.size()) == 0;
    };
    if (source == "1") return Playback::otherSource;
    if (source != "0") {
        if (reason) *reason = "source-state";
        return Playback::unknown;
    }
    const bool mediaPlaying = eq(music, "playing");
    const bool guiPlaying = eq(gui, "playing");
    if (mediaPlaying && guiPlaying) return Playback::playing;
    if (mediaPlaying || guiPlaying) return Playback::transitioning;
    // After a QtCar restart or web player idle detach on Atom, the persistent
    // chromium-app stream stays open while MUSIC_playbackState is "detach" and
    // GUI_mediaPlaybackStatus is "<invalid>". Only treat "<invalid>" GUI state
    // as idle when MUSIC_playbackState explicitly reports an idle state.
    const bool musicIdle = eq(music, "paused") || eq(music, "stopped") || eq(music, "detach");
    if (!musicIdle) {
        if (reason) *reason = "music-state";
        return Playback::unknown;
    }
    const bool guiIdle = eq(gui, "paused") || eq(gui, "stopped") || eq(gui, "<invalid>");
    if (!guiIdle) {
        if (reason) *reason = "gui-state";
        return Playback::unknown;
    }
    return Playback::paused;
}

bool nativeMixerAvailable();
MediaRoute::Playback nativePlayback();
bool pauseNativePlayback();
bool nativePlayerRunning();
