#pragma once

// Transport abstraction for the AirPlay/CarPlay session.
//
// The session logic (RTSP, pair-setup/verify, screen/audio/HID streams) is
// transport-agnostic: it only needs to listen for TCP, open UDP sockets, and
// marshal work onto a single I/O thread. Two implementations provide that:
//   - LwipStack   (net/lwip_stack.h)  — userspace lwIP over USB NCM, WIRED CarPlay (IPv6 link-local).
//   - PosixNetStack (net/posix_stack.h) — real BSD sockets on a Wi-Fi interface, WIRELESS CarPlay (IPv4).
//
// Both run every callback on one I/O thread (lwIP thread / posix io thread), so
// the session code stays lock-free; external threads use post() to marshal.
//
// IPv4 peers (wireless) are represented as IPv4-mapped IPv6 (::ffff:a.b.c.d) in
// Ip6Endpoint so the session code needs no address-family branching.

#include "wired_compat.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace carplay {

struct Ip6Endpoint {
    std::array<uint8_t, 16> addr{};
    uint16_t port = 0;

    std::string str() const;

    // True when this holds an IPv4-mapped address (::ffff:a.b.c.d).
    bool is_v4_mapped() const {
        for (int i = 0; i < 10; ++i) if (addr[i] != 0) return false;
        return addr[10] == 0xff && addr[11] == 0xff;
    }
};

// A connected TCP stream. All methods run on (or are marshalled onto) the I/O thread.
class ITcpConn {
public:
    using DataCb = std::function<void(const uint8_t* data, size_t len)>;
    using CloseCb = std::function<void()>;

    virtual ~ITcpConn() = default;

    // on_close fires exactly once when the connection ends, whoever ends it: the peer, an error or
    // our own close_now(). Pass null callbacks first to close silently.
    virtual void set_callbacks(DataCb on_data, CloseCb on_close) = 0;
    virtual bool send_now(const uint8_t* data, size_t len) = 0;
    virtual void close_now() = 0;
    virtual bool is_closed() const = 0;
    virtual Ip6Endpoint remote_endpoint() const = 0;
};

// A listening TCP server.
class ITcpServer {
public:
    using AcceptCb = std::function<void(std::shared_ptr<ITcpConn>)>;

    virtual ~ITcpServer() = default;

    virtual uint16_t local_port() const = 0;
    virtual void close_now() = 0;
};

// A bound UDP socket.
class IUdpSocket {
public:
    using RecvCb = std::function<void(const Ip6Endpoint& from, const uint8_t* data, size_t len)>;

    virtual ~IUdpSocket() = default;

    virtual uint16_t local_port() const = 0;
    virtual bool send_to_now(const Ip6Endpoint& dst, const uint8_t* data, size_t len) = 0;
    virtual void close_now() = 0;
};

// The network stack the session runs on.
class INetStack {
public:
    virtual ~INetStack() = default;

    // Marshal a task onto the I/O thread (thread-safe).
    virtual void post(std::function<void()> fn) = 0;

    // Create a TCP listener / UDP socket. MUST be called on the I/O thread.
    // port == 0 picks an ephemeral port.
    virtual std::shared_ptr<ITcpServer> listen_tcp(uint16_t port, ITcpServer::AcceptCb on_accept) = 0;
    virtual std::shared_ptr<IUdpSocket> bind_udp(uint16_t port, IUdpSocket::RecvCb on_recv) = 0;

    // The address the phone reaches this stack at (for logs and invitations).
    virtual std::string local_address() const = 0;
};

} // namespace carplay
