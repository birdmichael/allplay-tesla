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
            result.takeover = !priority && (bluetoothActive == 1 ||
                              (bluetooth && bluetoothActive != 0) || (otherMusic && musicActive == 1));
            result.native = priority || result.takeover || (nativeMusic && musicActive != 0);
            if (web && readPlayback) {
                // Only borrow an existing named mixer. Never create a second
                // mediaserver route alongside it or claim the native stream.
                if (priority || bluetooth || otherMusic || result.state != State::absent ||
                    bluetoothActive != 0) {
                    result.native = true;
                } else {
                    const auto playback = readPlayback();
                    result.playerUnknown = playback == Playback::unknown;
                    result.native = playback != Playback::paused;
                    result.takeover = playback == Playback::playing || playback == Playback::transitioning ||
                                      playback == Playback::otherSource;
                    result.canPause = playback == Playback::playing && musicActive == 1 && callFlags == 15;
                    if (!result.native) result.state = State::web;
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

bool MediaRoute::acquire(const char** device, const MusicStart& start) {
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
    if (Clock::now() < retryAfter) return false;
    auto route = status();
    // Only a fresh main AAC stream may interrupt the native web player.
    // The worker offers this intent once. Retries can only observe state.
    if (nativeMixerOnly && device && route.canPause && pauseNative && start &&
        Clock::now() >= nextPause && start()) {
        const auto begin = Clock::now();
        nextPause = begin + std::chrono::seconds(2);
        const bool accepted = pauseNative();
        const auto deadline = begin + std::chrono::milliseconds(500);
        while (accepted && start() && Clock::now() < deadline) {
            const auto playback = readPlayback();
            if (playback == Playback::paused) {
                route = status(); // verify mixer, priority flags and both player fields again
                break;
            }
            if (playback != Playback::playing && playback != Playback::transitioning) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        const bool confirmed = route.state == State::web && !route.native && !fault.load() &&
                               Clock::now() < deadline && start();
        std::fprintf(stderr, "native media pause accepted=%d confirmed=%d elapsed_ms=%lld\n",
                     int(accepted), int(confirmed), (long long)std::chrono::duration_cast<
                         std::chrono::milliseconds>(Clock::now() - begin).count());
        if (!confirmed) route = {};
    }
    // A disappearing factory stream is normal during a source transition.
    // On the Atom mixer never treat that gap as permission to enable media.
    if ((nativeMixerOnly && route.state != State::web) ||
        route.native || route.state == State::busy || route.state == State::error ||
        (route.state == State::web && !device)) {
        held = true;
        retryAfter = Clock::now() + std::chrono::seconds(1);
        return false;
    }
    if (!monitor.joinable()) {
        try {
            monitor = std::thread(&MediaRoute::watch, this);
        } catch (const std::system_error&) {
            fail();
            std::fputs("audiod monitor unavailable, withholding PCM\n", stderr);
            return false;
        }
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
            retryAfter = Clock::now() + std::chrono::seconds(2);
            std::fputs("audiod cabin activation unconfirmed, withholding PCM\n", stderr);
            return false;
        }
    }
    active = route;
    if (route.state == State::web) *device = "chromium_app";
    held = false;
    musicGeneration = 0;
    revoked = false;
    ++users;
    changed.notify_one();
    std::fprintf(stderr, "audiod %s cabin %s\n", active.state == State::web ? "chromium_app" : "mediaserver",
                 active.state == State::owned ? "acquired" : "shared");
    return true;
}

static int64_t elapsedMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void MediaRoute::musicWritten(uint64_t generation) {
    if (!generation || !valid()) return;
    lastMusic = elapsedMs();
    musicGeneration = generation;
}

bool MediaRoute::takePause(uint64_t generation) {
    const auto pending = pauseGeneration.exchange(0);
    return pending && pending == generation && elapsedMs() <= pauseDeadline.load();
}

void MediaRoute::revoke(std::unique_lock<std::mutex>& lock, bool takeover, bool recheck) {
    revoked = true;
    held = true;
    const auto generation = musicGeneration.exchange(0);
    const auto started = elapsedMs();
    retryAfter = Clock::now() + std::chrono::seconds(2);
    std::fprintf(stderr, "audiod yielding PCM takeover=%d unknown=%d recent_music=%d\n",
                 int(takeover), int(recheck), int(generation && started - lastMusic.load() < 1250));
    if (!generation || started - lastMusic.load() >= 1250) return;

    // Playback fields can disappear before the first Playing snapshot.
    // Release PCM immediately, but keep the previous session's pause eligible
    // briefly. Never infer a takeover from an unavailable player or call.
    if (recheck) {
        for (int i = 0; i < 3; ++i) {
            if (changed.wait_for(lock, std::chrono::milliseconds(100),
                                 [&] { return stopping || fault.load(); })) return;
            const auto live = status();
            if (live.playerUnknown && elapsedMs() - started < 500) continue;
            takeover = live.takeover;
            break;
        }
        std::fprintf(stderr, "native media recheck takeover=%d\n", int(takeover));
    }
    const auto now = elapsedMs();
    if (takeover && now - started < 750 && now - lastMusic.load() < 1250 && !fault.load()) {
        pauseDeadline = started + 1000;
        pauseGeneration = generation;
    }
}

// One monitor checks the factory player while borrowing its mixer. In
// steady state read the full dump once a second, off the PCM thread.
void MediaRoute::watch() {
    std::unique_lock<std::mutex> lock(mutex);
    Clock::time_point nextDump{};
    while (!stopping) {
        changed.wait(lock, [&] { return stopping || (users && valid()); });
        if (stopping) break;
        const bool sharedWeb = active.state == State::web;
        if (changed.wait_for(lock, std::chrono::milliseconds(sharedWeb ? 250 : 1000)) != std::cv_status::timeout ||
            !users || !valid()) continue;
        if (sharedWeb && Clock::now() < nextDump) {
            const auto playback = readPlayback();
            if (playback != Playback::paused)
                revoke(lock, playback != Playback::unknown, playback == Playback::unknown);
            continue;
        }
        auto live = status();
        nextDump = Clock::now() + std::chrono::seconds(1);
        if (!live.native && live.state == active.state && live.owner == active.owner) continue;
        revoke(lock, live.takeover, sharedWeb && live.playerUnknown);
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

void MediaRoute::recover() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!nativeMixerOnly && !users) disableIfOwned();
}
