#include "media_route.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <system_error>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// Same line protocol as audioctl. Only fixed local commands are accepted.
// Bound I/O so a stalled audio service cannot hold up a session teardown.
bool MediaRoute::request(const char* command, std::string& reply) const {
    struct Socket {
        int fd = -1;
        ~Socket() { if (fd >= 0) close(fd); }
        bool open(int domain) {
            fd = socket(domain, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0) return false;
            timeval limit{0, 150000};
            if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)) ||
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit))) {
                close(fd);
                fd = -1;
            }
            return fd >= 0;
        }
    } sock;
    bool connected = false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() < sizeof(addr.sun_path)) {
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        if (sock.open(AF_UNIX) &&
            connect(sock.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
            connected = true;
    }
    if (!connected) {
        // Legacy Intel firmware keeps audiod commands on TCP/18466 (same
        // endpoint as /usr/bin/audioctl) instead of the Unix socket.
        if (sock.fd >= 0) {
            close(sock.fd);
            sock.fd = -1;
        }
        sockaddr_in tcp{};
        tcp.sin_family = AF_INET;
        tcp.sin_port = htons(18466);
        tcp.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (sock.open(AF_INET) &&
            connect(sock.fd, reinterpret_cast<sockaddr*>(&tcp), sizeof(tcp)) == 0)
            connected = true;
    }
    const int fd = sock.fd;
    const auto size = std::strlen(command);
    if (!connected || send(fd, command, size, MSG_NOSIGNAL) != ssize_t(size)) return false;

    reply.clear();
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    while (reply.size() < 65536 && std::chrono::steady_clock::now() < deadline) {
        char buf[4096];
        auto n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        reply.append(buf, size_t(n));
        if (reply == "ok\n" || (reply.size() >= 4 &&
            reply.compare(reply.size() - 4, 4, "\nok\n") == 0)) return true;
        if (reply.rfind("error ", 0) == 0) return false;
    }
    return false;
}

MediaRoute::Snapshot MediaRoute::status() const {
    std::string reply;
    if (!request("stream-dump\n", reply)) return {};
    std::istringstream lines(reply);
    Snapshot result{State::absent, {}, false};
    std::string line, name, owner, sink, pcm, role, sinkDevice;
    int enabled = -1;
    bool list = false, state = false, nativeMusic = false, bluetooth = false;
    bool web = false, otherMusic = false, priority = false;
    unsigned callFlags = 0;
    int musicActive = -1, bluetoothActive = -1;
    // The state block follows the stream list. Never return early on seeing
    // our name: a native call or Bluetooth source may now own cabin playback.
    auto finish = [&] {
        if (name.empty()) return;
        if (owner.empty() || pcm.empty() || enabled < 0 || sink.empty()) {
            result.state = State::error;
        } else if (name == "mediaserver" || pcm == "mediaserver") {
            if (result.state != State::absent || pcm != "mediaserver" ||
                enabled != 1 || sink != "SINK_CABIN" || owner == "master-source-controller") {
                result.state = State::busy;
            } else {
                result.state = name == "mediaserver" && owner == "allplay" ? State::owned : State::shared;
                result.owner = owner;
            }
        } else if (enabled == 1 && sink == "SINK_CABIN") {
            if (name == "a2dp" || pcm == "a2dp") bluetooth = true;
            else if (owner == "master-source-controller" &&
                     (role == "ROLE_MUSIC" || name == "chromium-app")) {
                nativeMusic = true;
                if (name == "chromium-app" && pcm == name && role == "ROLE_MUSIC" &&
                    sinkDevice == "SINK_DEV_MEDIA0" && !web) web = true;
                else otherMusic = true;
            }
        }
        name.clear();
        owner.clear();
        sink.clear();
        pcm.clear();
        role.clear();
        sinkDevice.clear();
        enabled = -1;
    };
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        std::string key, value;
        fields >> key;
        // Atom pads short keys but emits e.g. "bt_headset_active:1"
        // without whitespace when the key fills the entire column.
        const auto colon = key.find(':');
        if (colon != std::string::npos && colon + 1 < key.size()) {
            value = key.substr(colon + 1);
            key.resize(colon + 1);
        } else fields >> value;
        if (key.empty()) continue;
        if (key == "stream" && value == "list:") {
            if (list) return {};
            list = true;
        } else if (!list) {
            return {};
        } else if (key == "ok") {
            if (!value.empty() || lines.peek() != std::char_traits<char>::eof()) return {};
            finish();
            // A paired phone or an idle registered input alone is not an
            // active source. Older dumps may only have the stream list.
            result.priorityBusy = priority;
            result.priorityKnown = callFlags == 15 && bluetoothActive >= 0;
            result.bluetoothPlaying = !priority && callFlags == 15 && bluetooth && bluetoothActive == 1 &&
                                      musicActive == 1 && result.state == State::absent;
            result.takeover = !priority && (bluetoothActive == 1 ||
                              (bluetooth && bluetoothActive != 0) || (otherMusic && musicActive == 1));
            result.native = priority || result.takeover || (nativeMusic && musicActive != 0);
            if (readPlayback && !atomMixer && nativeMusic && !priority && bluetoothActive == 0) {
                // Legacy audiod can retain a selected music stream too. It
                // uses mediaserver, never the Atom-specific ALSA device.
                const auto playback = readPlayback();
                result.takeover = playback == Playback::playing || playback == Playback::transitioning;
                result.native = result.takeover || playback == Playback::unknown;
            } else if (readPlayback && atomMixer) {
                // Without a web mixer use the normal verified cabin route.
                // Never enable a second path alongside an existing web mixer.
                result.takeover = result.bluetoothPlaying;
                if (priority || bluetoothActive != 0 || (!web && !result.priorityKnown) ||
                    (web && result.state != State::absent)) {
                    result.native = true;
                } else {
                    const auto playback = readPlayback();
                    result.playerUnknown = playback == Playback::unknown;
                    result.native = playback != Playback::paused;
                    result.takeover = result.native && !result.playerUnknown;
                    result.canPause = web && !otherMusic && playback == Playback::playing &&
                                      musicActive == 1 && callFlags == 15;
                    if (web && !result.native) result.state = State::web;
                }
            }
            return result;
        } else if (key == "state:") {
            if (state) return {};
            finish();
            state = true;
        } else if (key == "stream:") {
            if (state || value.empty()) return {};
            finish();
            name = value;
        } else if (state) {
            if (key == "music_active:" || key == "a2dp_active:" || key == "call_active:" || key == "ecall_active:" ||
                key == "soc_call_active:" || key == "bt_headset_active:") {
                if (value != "0" && value != "1") return {};
                if (key == "music_active:") musicActive = value == "1";
                else if (key == "a2dp_active:") bluetoothActive = value == "1";
                else {
                    if (value == "1") priority = true;
                    if (key == "call_active:") callFlags |= 1;
                    if (key == "ecall_active:") callFlags |= 2;
                    if (key == "soc_call_active:") callFlags |= 4;
                    if (key == "bt_headset_active:") callFlags |= 8;
                }
            }
        } else if (!name.empty()) {
            if (key == "owner:") owner = value;
            else if (key == "pcm:") pcm = value;
            else if (key == "sink:") sink = value;
            else if (key == "role:") role = value;
            else if (key == "sink_dev:") sinkDevice = value;
            else if (key == "enabled:") {
                if (value != "0" && value != "1") return {};
                enabled = value == "1";
            }
        } else return {};
    }
    return {};
}

bool MediaRoute::acquire(const char** device, const MusicStart& start, bool* retryStart) {
    if (retryStart) *retryStart = false;
    std::lock_guard<std::mutex> lock(mutex);
    if (fault.load()) return false;
    if (users) {
        if (!valid()) return false;
        if (active.state == State::web) {
            if (!device) return false;
            *device = "chromium_app";
        }
        ++users;
        return true;
    }
    // Back off passive retries only. A new play action may arrive immediately.
    const bool intent = atomMixer && device && pauseNative && start && start();
    if (!intent && Clock::now() < retryAfter) {
        if (retryStart && start && waiting) *retryStart = true;
        return false;
    }
    auto route = status();
    // A player switching between loading and playing may briefly disagree
    // with the UI. Repeat reads only, never the actual pause command.
    for (int i = 0; intent && route.playerUnknown && i < 2 && start(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        route = status();
    }
    // The web player can detach well before the factory enables A2DP.
    // Reuse the regular passive check, without polling the old player or
    // sending any audiod command. Only the original stream can own this pause.
    if (atomMixer) {
        std::lock_guard<std::mutex> guard(musicMutex);
        if (route.bluetoothPlaying || route.canPause) wheelCar = true;
        if (deferredGeneration && (route.bluetoothPlaying || route.canPause) && !fault.load()) {
            pauseGeneration = deferredGeneration;
            deferredGeneration = 0;
            std::fprintf(stderr, "media takeover confirmed after detach bluetooth=%d\n",
                         int(route.bluetoothPlaying));
        }
        if (route.priorityBusy) deferredGeneration = 0;
    }
    bool attempted = false;
    if (intent && route.canPause && start() && !fault.load()) {
        attempted = true;
        const auto begin = Clock::now();
        const bool accepted = pauseNative();
        const auto deadline = begin + std::chrono::milliseconds(500);
        while (accepted && start() && Clock::now() < deadline) {
            const auto playback = readPlayback();
            if (playback == Playback::paused) {
                route = status(); // verify mixer, priority flags and both player fields again
                if (!route.playerUnknown) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        const bool confirmed = route.state == State::web && !route.native && !fault.load() &&
                               Clock::now() < deadline && start();
        std::fprintf(stderr, "native media pause accepted=%d confirmed=%d elapsed_ms=%lld\n",
                     int(accepted), int(confirmed), (long long)std::chrono::duration_cast<
                         std::chrono::milliseconds>(Clock::now() - begin).count());
        if (!confirmed) route = {};
    }
    if (route.native || route.state == State::busy || route.state == State::error ||
        (route.state == State::web && !device)) {
        const bool notReady = atomMixer && !route.priorityBusy && !route.takeover &&
            (route.playerUnknown || route.state == State::error || route.state == State::absent);
        const bool early = atomMixer && start && !attempted && (!intent && route.canPause);
        if (retryStart && start && !attempted && (notReady || early)) *retryStart = true;
        const auto now = Clock::now();
        if (!held || now >= nextHoldLog || waiting != notReady) {
            const char* reason = attempted ? "pause-unconfirmed" :
                route.priorityBusy ? "call-or-headset" : route.playerUnknown ? "player-unknown" :
                route.state == State::error ? "route-unavailable" : early ? "controls-pending" :
                route.takeover ? "native-active" : notReady ? "mixer-missing" : "busy";
            std::fprintf(stderr, "media output held reason=%s start=%d eligible=%d\n",
                         reason, int(bool(start)), int(intent));
            nextHoldLog = now + std::chrono::seconds(10);
        }
        unavailable = atomMixer && route.playerUnknown && !route.priorityBusy && !route.takeover;
        waiting = notReady;
        held = true;
        // Keep actual takeovers on the old backoff. A transient read error
        // must not turn into a full second of discarded music.
        if ((notReady || early) && pendingReads < 3) {
            ++pendingReads;
            transient = true;
            retryAfter = now + std::chrono::milliseconds(120);
        } else {
            // A prolonged QtCar restart must not discard another full
            // second of new audio once fresh state becomes available.
            retryAfter = now + (unavailable ? std::chrono::milliseconds(350) : std::chrono::seconds(1));
        }
        return false;
    }
    if (!startMonitor()) {
        fail();
        return false;
    }
    if (route.state == State::absent) {
        std::string reply;
        const bool accepted = request("stream allplay enable mediaserver cabin\n", reply);
        route = status();
        // A positive command reply is not proof that the route is usable.
        if (!accepted || route.state != State::owned || route.native) {
            if (route.state == State::owned) disableIfOwned();
            // Never feed a cycle where our enable itself makes a competing
            // source active, and our disable makes it look available again.
            fail();
            std::fputs("audiod cabin activation unconfirmed, withholding PCM\n", stderr);
            return false;
        }
    }
    active = route;
    if (route.state == State::web) *device = "chromium_app";
    held = false;
    unavailable = false;
    waiting = false;
    transient = false;
    retryAfter = {};
    pendingReads = 0;
    {
        std::lock_guard<std::mutex> guard(musicMutex);
        musicGeneration = pauseGeneration = deferredGeneration = 0;
        revoked = false;
    }
    ++users;
    changed.notify_one();
    std::fprintf(stderr, "audiod %s cabin %s\n", active.state == State::web ? "chromium_app" : "mediaserver",
                 active.state == State::owned ? "acquired" : "shared");
    return true;
}

uint64_t MediaRoute::beginMusic() {
    std::lock_guard<std::mutex> guard(musicMutex);
    musicGeneration = pauseGeneration = deferredGeneration = 0;
    currentStream = ++sequence;
    return currentStream;
}

void MediaRoute::endMusic(uint64_t stream) {
    std::lock_guard<std::mutex> guard(musicMutex);
    if (stream == currentStream) currentStream = musicGeneration = pauseGeneration = deferredGeneration = 0;
}

void MediaRoute::musicWritten(uint64_t stream, uint64_t generation) {
    std::lock_guard<std::mutex> guard(musicMutex);
    if (stream && stream == currentStream && generation && valid()) {
        musicGeneration = generation;
        if (generation == wheelSession) wheelCar = false;
    }
}

bool MediaRoute::nativeWheel(uint64_t generation) {
    std::lock_guard<std::mutex> guard(musicMutex);
    if (wheelSession != generation) {
        wheelSession = generation;
        wheelCar = false;
    }
    return generation && wheelCar;
}

bool MediaRoute::takePause(uint64_t generation) {
    std::lock_guard<std::mutex> guard(musicMutex);
    const bool send = generation && generation == pauseGeneration && !fault.load();
    pauseGeneration = 0;
    return send;
}

namespace {
constexpr auto recheckBudget = std::chrono::milliseconds(65);
}

bool MediaRoute::waitWritable(const std::atomic<bool>& stop) {
    if (checking.load()) {
        // Do not take the route mutex: the monitor may be in a blocking IPC
        // call. On timeout leave the normal close/reacquire path in charge.
        std::unique_lock<std::mutex> guard(checkMutex);
        if (!checked.wait_for(guard, recheckBudget, [&] {
                return !checking.load() || !valid() || stop.load();
            })) return false;
    }
    return valid() && !stop.load();
}

void MediaRoute::finishCheck() {
    {
        std::lock_guard<std::mutex> guard(checkMutex);
        checking = false;
    }
    checked.notify_all();
}

void MediaRoute::confirmUnknown(std::unique_lock<std::mutex>& lock) {
    // Called only for an unreadable player on the already borrowed mixer.
    // Never debounce a confirmed source change, headset, or call. Require a
    // fresh, complete paused snapshot before releasing the writer.
    const auto begin = Clock::now();
    checking = true;
    const auto live = status();
    const auto elapsed = Clock::now() - begin;
    const bool resume = elapsed < recheckBudget && valid() && live.priorityKnown &&
                        !live.priorityBusy && !live.native && live.state == State::web &&
                        live.owner == active.owner;
    if (resume) finishCheck();
    std::fprintf(stderr, "native media verify resumed=%d elapsed_ms=%lld priority=%d takeover=%d\n",
                 int(resume), (long long)std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
                 int(live.priorityBusy), int(live.takeover));
    if (!resume) revoke(lock, live.takeover, !live.takeover && !live.priorityBusy);
}

void MediaRoute::revoke(std::unique_lock<std::mutex>& lock, bool takeover, bool recheck) {
    uint64_t stream, generation;
    {
        std::lock_guard<std::mutex> guard(musicMutex);
        unavailable = recheck && !takeover;
        waiting = recheck && !takeover;
        transient = waiting && musicGeneration;
        held = true;
        revoked = true;
        stream = currentStream;
        generation = musicGeneration;
        musicGeneration = 0;
        deferredGeneration = recheck && !takeover ? generation : 0;
        if (takeover && (!generation || generation == wheelSession)) wheelCar = true;
        if (takeover && generation && !fault.load()) pauseGeneration = generation;
    }
    if (checking.load()) finishCheck();
    std::fprintf(stderr, "audiod yielding PCM takeover=%d unknown=%d active_music=%d\n",
                 int(takeover), int(recheck), int(generation != 0));
    if (!generation || takeover || !recheck) return;

    // Playback fields can disappear before the first Playing snapshot.
    // Release PCM immediately, but keep the previous session's pause eligible
    // briefly. Never infer a takeover from an unavailable player or call.
    bool priority = false;
    for (int i = 0; i < 3; ++i) {
        if (changed.wait_for(lock, std::chrono::milliseconds(100),
                             [&] { return stopping || fault.load() || valid(); })) return;
        const auto live = status();
        if (live.playerUnknown) continue;
        priority = live.priorityBusy;
        takeover = live.takeover;
        break;
    }
    std::lock_guard<std::mutex> guard(musicMutex);
    if (stream == currentStream && deferredGeneration == generation && (takeover || priority)) {
        waiting = false;
        unavailable = false;
        transient = false;
        deferredGeneration = 0;
        if (takeover && !fault.load() && !valid()) {
            if (generation == wheelSession) wheelCar = true;
            pauseGeneration = generation;
        }
    }
    std::fprintf(stderr, "native media recheck takeover=%d current=%d\n",
                 int(takeover), int(stream == currentStream));
}

bool MediaRoute::startMonitor() {
    if (monitor.joinable()) return true;
    try {
        monitor = std::thread(&MediaRoute::watch, this);
        return true;
    } catch (const std::system_error&) {
        std::fputs("audiod monitor unavailable\n", stderr);
        return false;
    }
}

// One monitor checks the factory player while borrowing its mixer. In
// steady state read the full dump once a second, off the PCM thread.
void MediaRoute::watch() {
    std::unique_lock<std::mutex> lock(mutex);
    Clock::time_point nextDump{};
    while (!stopping) {
        const auto activeRoute = [&] { return stopping || (users && valid()); };
        if (!idlePlaying) {
            changed.wait(lock, activeRoute);
        } else if (!changed.wait_for(lock, std::chrono::milliseconds(400), activeRoute)) {
            // No extra D-Bus calls during playback, after native takeover,
            // or while disconnected. Do not block PCM acquisition on a read.
            if (users) continue;
            uint64_t session, serial;
            {
                std::lock_guard<std::mutex> guard(musicMutex);
                if (!wheelSession || wheelCar) continue;
                session = wheelSession;
                serial = sequence;
            }
            lock.unlock();
            const bool playing = idlePlaying();
            lock.lock();
            std::lock_guard<std::mutex> guard(musicMutex);
            if (playing && !users && session == wheelSession && serial == sequence) wheelCar = true;
            continue;
        }
        if (stopping) break;
        const bool sharedWeb = active.state == State::web;
        if (changed.wait_for(lock, std::chrono::milliseconds(sharedWeb ? 250 : 1000)) != std::cv_status::timeout ||
            !users || !valid()) continue;
        if (sharedWeb && Clock::now() < nextDump) {
            const auto playback = readPlayback();
            if (playback == Playback::unknown) confirmUnknown(lock);
            else if (playback != Playback::paused) revoke(lock, true, false);
            continue;
        }
        auto live = status();
        nextDump = Clock::now() + std::chrono::seconds(1);
        if (!live.native && live.state == active.state && live.owner == active.owner) continue;
        if (sharedWeb && live.playerUnknown && !live.priorityBusy && !live.takeover)
            confirmUnknown(lock);
        else
            revoke(lock, live.takeover, false);
    }
}

MediaRoute::~MediaRoute() {
    {
        std::lock_guard<std::mutex> lock(mutex);
        stopping = true;
        changed.notify_one();
    }
    if (monitor.joinable()) monitor.join();
}

void MediaRoute::disableIfOwned() {
    // Always re-read after closing ALSA. Never disable a borrowed, replaced
    // or ambiguous stream, even when the previous snapshot said "owned".
    auto route = status();
    if (route.state == State::owned) {
        std::string reply;
        const bool ok = request("stream allplay disable mediaserver\n", reply);
        if (!ok) fail();
        std::fprintf(stderr, "audiod mediaserver cabin %s\n", ok ? "released" : "release failed");
    } else if (route.state == State::error) {
        std::fputs("audiod route status unavailable\n", stderr);
    }
}

void MediaRoute::release() {
    std::lock_guard<std::mutex> lock(mutex);
    if (users && !--users) {
        revoked = true;
        changed.notify_one();
        if (active.state == State::owned) disableIfOwned();
        active = {};
    }
}

void MediaRoute::repair() {
    std::lock_guard<std::mutex> guard(mutex);
    retryAfter = {};
    pendingReads = 0;
    transient = false;
    fault = false;
}

void MediaRoute::recover() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!users) disableIfOwned();
    if (idlePlaying) startMonitor();
}
