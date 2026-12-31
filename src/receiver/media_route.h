#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

// A single receiver may play music and Siri at the same time. Keep one cabin
// route until the last PCM closes. A route provided by another app is borrowed.
class MediaRoute {
public:
    explicit MediaRoute(const char* socketPath) : path(socketPath) {}
    ~MediaRoute();
    bool acquire();
    bool valid() const { return !revoked.load() && !fault.load(); }
    // A hard PCM failure affects all users of the cabin route. Only a
    // deliberate repair can rearm it, never a new audio packet or SETUP.
    void fail() { revoked.store(true); fault.store(true); }
    void repair() { fault.store(false); }
    void release();
    void recover();
private:
    enum class State { error, absent, owned, shared, busy };
    struct Snapshot {
        State state = State::error;
        std::string owner;
        bool native = false;
    };
    using Clock = std::chrono::steady_clock;
    const std::string path;
    std::mutex mutex;
    unsigned users = 0;
    Snapshot active;
    Clock::time_point retryAfter{};
    std::atomic<bool> fault{false}, revoked{true};
    std::thread monitor;
    std::condition_variable changed;
    bool stopping = false;

    bool request(const char* command, std::string& reply) const;
    Snapshot status() const;
    void watch();
    void disableIfOwned();
};
