#include "media_route.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>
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

MediaRoute::State MediaRoute::status() const {
    std::string reply;
    if (!request("stream-dump\n", reply) || reply.find("stream list:") == std::string::npos)
        return State::error;
    std::istringstream lines(reply);
    std::string line, name, owner, sink, pcm;
    bool enabled = false;
    State result = State::absent;
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        std::string key, value;
        fields >> key >> value;
        if (key == "stream:" || key.empty() || key == "ok") {
            if (name == "mediaserver" || pcm == "mediaserver") {
                if (owner.empty() || pcm.empty() || sink.empty()) return State::error;
                if (name == "mediaserver" && owner == "allplay") return State::owned;
                if (enabled && sink == "SINK_CABIN") result = State::shared;
                else if (name == "mediaserver") return State::busy;
            }
            name = key == "stream:" ? value : "";
            owner.clear();
            pcm.clear();
            sink.clear();
            enabled = false;
        } else if (key == "owner:") owner = value;
        else if (key == "pcm:") pcm = value;
        else if (key == "sink:") sink = value;
        else if (key == "enabled:") enabled = value == "1";
    }
    return result;
}

bool MediaRoute::acquire() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!users) {
        auto state = status();
        if (state == State::absent) {
            std::string reply;
            if (!request("stream allplay enable mediaserver cabin\n", reply)) {
                disableIfOwned();
                return false;
            }
            state = State::owned;
        }
        if (state != State::owned && state != State::shared) return false;
        owned = state == State::owned;
        std::fprintf(stderr, "audiod mediaserver cabin %s\n", owned ? "acquired" : "shared");
    }
    ++users;
    return true;
}

void MediaRoute::disableIfOwned() {
    // Native source changes can take ownership during playback. Never disable
    // that stream, or any other stream using the same underlying PCM.
    auto state = status();
    if (state == State::owned) {
        std::string reply;
        const bool ok = request("stream allplay disable mediaserver\n", reply);
        std::fprintf(stderr, "audiod mediaserver cabin %s\n", ok ? "released" : "release failed");
    } else if (state == State::error) {
        std::fputs("audiod route status unavailable\n", stderr);
    }
}

void MediaRoute::release() {
    std::lock_guard<std::mutex> lock(mutex);
    if (users && !--users && owned) {
        disableIfOwned();
        owned = false;
    }
}

void MediaRoute::recover() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!users) disableIfOwned();
}
