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
    std::string line, name, owner, sink, pcm, role;
    int enabled = -1;
    bool list = false, state = false, nativeMusic = false, bluetooth = false;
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
                     (role == "ROLE_MUSIC" || name == "chromium-app")) nativeMusic = true;
        }
        name.clear();
        owner.clear();
        sink.clear();
        pcm.clear();
        role.clear();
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
            if ((nativeMusic && musicActive != 0) || (bluetooth && bluetoothActive != 0))
                result.native = true;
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
                else {
                    if (key == "a2dp_active:") bluetoothActive = value == "1";
                    if (value == "1") result.native = true;
                }
            }
        } else if (!name.empty()) {
            if (key == "owner:") owner = value;
            else if (key == "pcm:") pcm = value;
            else if (key == "sink:") sink = value;
            else if (key == "role:") role = value;
            else if (key == "enabled:") {
                if (value != "0" && value != "1") return {};
                enabled = value == "1";
            }
        } else return {};
    }
    return {};
}

bool MediaRoute::acquire() {
    std::lock_guard<std::mutex> lock(mutex);
    if (fault.load()) return false;
    if (users) {
        if (!valid()) return false;
        ++users;
        return true;
    }
    if (Clock::now() < retryAfter) return false;
    auto route = status();
    if (route.native || route.state == State::busy || route.state == State::error) {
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
    revoked = false;
    ++users;
    changed.notify_one();
    std::fprintf(stderr, "audiod mediaserver cabin %s\n",
                 active.state == State::owned ? "acquired" : "shared");
    return true;
}

// A stream-dump can take longer than the entire audio buffer. Never run
// periodic I/O on the PCM, RTP or display thread. One monitor per route
// sleeps while idle, and publishes revocation to all current writers.
void MediaRoute::watch() {
    std::unique_lock<std::mutex> lock(mutex);
    while (!stopping) {
        changed.wait(lock, [&] { return stopping || (users && valid()); });
        if (stopping) break;
        if (changed.wait_for(lock, std::chrono::seconds(1)) != std::cv_status::timeout ||
            !users || !valid()) continue;
        auto live = status();
        if (!live.native && live.state == active.state && live.owner == active.owner) continue;
        revoked = true;
        retryAfter = Clock::now() + std::chrono::seconds(2);
        std::fputs("audiod cabin route changed or unavailable, yielding PCM\n", stderr);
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
    if (!users) disableIfOwned();
}
