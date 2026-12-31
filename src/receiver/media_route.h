#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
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
    bool acquire(const char** device = nullptr, const MusicStart& start = {});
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
    bool failed() const { return fault.load(); }
    bool valid() const { return !revoked.load() && !fault.load(); }
    // A hard PCM failure affects all users of the cabin route. Only a
    // deliberate repair can rearm it, never a new audio packet or SETUP.
    void fail() { revoked.store(true); fault.store(true); }
    void repair() { fault.store(false); }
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
    std::atomic<bool> held{false};
    // Never take the route lock or perform I/O under this lock.
    std::mutex musicMutex;
    uint64_t sequence = 0, currentStream = 0, musicGeneration = 0, pauseGeneration = 0;
    uint64_t deferredGeneration = 0;
    uint64_t wheelSession = 0;
    bool wheelCar = false;
    std::thread monitor;
    std::condition_variable changed;
    bool stopping = false;

    bool request(const char* command, std::string& reply) const;
    Snapshot status() const;
    void revoke(std::unique_lock<std::mutex>& lock, bool takeover, bool recheck);
    bool startMonitor();
    void watch();
    void disableIfOwned();
};

bool nativeMixerAvailable();
MediaRoute::Playback nativePlayback();
bool pauseNativePlayback();
bool nativePlayerRunning();
