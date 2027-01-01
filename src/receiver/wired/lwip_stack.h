#pragma once

#include "wired_compat.h"
#include "net_stack.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>

struct netif;
struct pbuf;
struct tcp_pcb;
struct udp_pcb;

namespace carplay {

class LwipTcpConn : public ITcpConn {
public:
    using DataCb = ITcpConn::DataCb;
    using CloseCb = ITcpConn::CloseCb;

    LwipTcpConn() = default;
    ~LwipTcpConn() override;

    void set_callbacks(DataCb on_data, CloseCb on_close) override;
    // Must be called on lwIP thread (or via LwipStack::post)
    bool send_now(const uint8_t* data, size_t len) override;
    void close_now() override;
    bool is_closed() const override { return closed_; }
    Ip6Endpoint remote_endpoint() const override { return remote_; }

private:
    friend class LwipStack;
    struct tcp_pcb* pcb_ = nullptr;
    Ip6Endpoint remote_;
    DataCb on_data_;
    CloseCb on_close_;
    Bytes tx_buf_;
    bool closed_ = false;
    std::shared_ptr<LwipTcpConn> self_hold_;

    void flush_tx();
    void handle_recv(const uint8_t* data, size_t len);
    void handle_err();
};

class LwipTcpServer : public ITcpServer {
public:
    using AcceptCb = ITcpServer::AcceptCb;

    LwipTcpServer() = default;
    ~LwipTcpServer() override;

    uint16_t local_port() const override { return local_port_; }
    void close_now() override;

private:
    friend class LwipStack;
    struct tcp_pcb* pcb_ = nullptr;
    uint16_t local_port_ = 0;
    AcceptCb on_accept_;
    std::shared_ptr<LwipTcpServer> self_hold_;
};

class LwipUdpSocket : public IUdpSocket {
public:
    using RecvCb = IUdpSocket::RecvCb;

    LwipUdpSocket() = default;
    ~LwipUdpSocket() override;

    uint16_t local_port() const override { return local_port_; }
    // Must be called on lwIP thread (or via LwipStack::post)
    bool send_to_now(const Ip6Endpoint& dst, const uint8_t* data, size_t len) override;
    void close_now() override;

private:
    friend class LwipStack;
    struct udp_pcb* pcb_ = nullptr;
    uint16_t local_port_ = 0;
    RecvCb on_recv_;
    std::shared_ptr<LwipUdpSocket> self_hold_;
};

class LwipStack : public INetStack {
public:
    using EthTxCb = std::function<bool(const uint8_t* frame, size_t len)>;
    using WakeCb = std::function<void()>;

    LwipStack();
    ~LwipStack() override;

    void set_io(EthTxCb eth_tx, WakeCb wake_cb);

    // Must be called on the lwIP/USB thread
    bool bring_up(const std::array<uint8_t, 6>& mac);
    void bring_down();
    void input_ethernet(const uint8_t* frame, size_t len);
    void poll();

    // Thread-safe task posting onto the lwIP/USB thread
    void post(std::function<void()> fn) override;

    // Create TCP listener / UDP socket (must be called on lwIP thread!)
    // If port == 0, picks an ephemeral port automatically.
    std::shared_ptr<ITcpServer> listen_tcp(uint16_t port, ITcpServer::AcceptCb on_accept) override;
    std::shared_ptr<IUdpSocket> bind_udp(uint16_t port, IUdpSocket::RecvCb on_recv) override;

    std::string local_ipv6() const { return "fe80::2"; }
    std::string local_address() const override { return local_ipv6(); }

private:
    static bool initialized_;
    EthTxCb eth_tx_;
    WakeCb wake_cb_;
    std::unique_ptr<struct netif> netif_;
    bool up_ = false;
    uint16_t next_ephemeral_ = 49152;

    std::mutex q_mu_;
    std::queue<std::function<void()>> tasks_;

    uint16_t alloc_ephemeral_port();
    static int8_t netif_init_cb(struct netif* nf);
    static int8_t link_output_cb(struct netif* nf, struct pbuf* p);
};

} // namespace carplay
