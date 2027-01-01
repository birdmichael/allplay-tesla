#include "lwip_ports.h"
#include "wired_compat.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <future>

namespace allplay::wired {

// ---------------------------------------------------------------------------
// MuxByteStream
// ---------------------------------------------------------------------------
void MuxByteStream::pushRx(const uint8_t* data, size_t len) {
    if (!data || !len) return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) return;
        if (len>1024*1024-rx_.size()) closed_=true;
        else rx_.insert(rx_.end(), data, data + len);
    }
    cv_.notify_one();
}

void MuxByteStream::markClosed() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        closed_ = true;
    }
    cv_.notify_all();
}

int MuxByteStream::read(uint8_t* buf, size_t n, int timeoutMs) {
    if (!buf || n == 0) return 0;
    std::unique_lock<std::mutex> lock(mu_);
    auto ready = [&] { return !rx_.empty() || closed_; };
    if (!ready()) {
        if (timeoutMs <= 0) {
            cv_.wait(lock, ready);
        } else {
            if (!cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), ready)) {
                return 0;
            }
        }
    }
    if (rx_.empty()) return -1;
    const size_t take = std::min(n, rx_.size());
    for (size_t i = 0; i < take; ++i) {
        buf[i] = rx_.front();
        rx_.pop_front();
    }
    return static_cast<int>(take);
}

bool MuxByteStream::writeAll(const uint8_t* buf, size_t n) {
    if (!buf || n == 0) return true;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) return false;
    }
    return tx_ ? tx_(buf, n) : false;
}

void MuxByteStream::close() {
    markClosed();
}

namespace {

// ---------------------------------------------------------------------------
// LwipTcpStreamAdapter
// ---------------------------------------------------------------------------
class LwipTcpStreamAdapter final : public core::ITcpStream {
public:
    LwipTcpStreamAdapter(carplay::LwipStack& stack,
                         const std::atomic<bool>& alive,
                         std::shared_ptr<carplay::ITcpConn> conn)
        : stack_(stack), alive_(alive), conn_(std::move(conn)),
          state_(std::make_shared<Shared>()) {
        if (conn_) {
            const auto ep = conn_->remote_endpoint();
            peer_.address = ep.addr;
            peer_.scope = 0;
            peer_.valid = true;
            auto st = state_;
            conn_->set_callbacks(
                [st](const uint8_t* data, size_t len) {
                    if (!data || !len) return;
                    {
                        std::lock_guard<std::mutex> lock(st->mu);
                        if (st->closed) return;
                        if (len>4*1024*1024-st->rx.size()) st->closed=true;
                        else st->rx.insert(st->rx.end(), data, data + len);
                    }
                    st->cv.notify_one();
                },
                [st]() {
                    {
                        std::lock_guard<std::mutex> lock(st->mu);
                        st->closed = true;
                    }
                    st->cv.notify_all();
                });
        } else {
            state_->closed = true;
        }
    }

    ~LwipTcpStreamAdapter() override { close(); }

    core::UdpPeer peerAddress() const override { return peer_; }

    int read(uint8_t* buf, size_t n, int timeoutMs) override {
        if (!buf || n == 0) return 0;
        std::unique_lock<std::mutex> lock(state_->mu);
        auto ready = [&] {
            return !state_->rx.empty() || state_->closed || state_->interrupted || !alive_.load();
        };
        if (!ready()) {
            if (timeoutMs <= 0) {
                state_->cv.wait(lock, ready);
            } else if (!state_->cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), ready)) {
                return 0;
            }
        }
        if (!state_->rx.empty()) {
            const size_t take = std::min(n, state_->rx.size());
            for (size_t i = 0; i < take; ++i) {
                buf[i] = state_->rx.front();
                state_->rx.pop_front();
            }
            return static_cast<int>(take);
        }
        if (state_->interrupted) {
            state_->interrupted = false;
            return 0;
        }
        return -1;
    }

    bool writeAll(const uint8_t* buf, size_t n) override {
        if (!buf || n == 0) return true;
        if (!alive_.load()) return false;
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            if (state_->closed) return false;
        }
        auto c = conn_;
        if (!c) return false;
        carplay::Bytes copy(buf, buf + n);
        stack_.post([c = std::move(c), data = std::move(copy)]() {
            if (!c->is_closed()) c->send_now(data.data(), data.size());
        });
        return true;
    }

    void interruptIo() override {
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            state_->interrupted = true;
        }
        state_->cv.notify_all();
    }

    void close() override {
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            state_->closed = true;
        }
        state_->cv.notify_all();
        auto c = std::move(conn_);
        if (c) {
            stack_.post([c = std::move(c)]() {
                c->set_callbacks(nullptr, nullptr);
                c->close_now();
            });
        }
    }

private:
    struct Shared {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<uint8_t> rx;
        bool closed = false;
        bool interrupted = false;
    };

    carplay::LwipStack& stack_;
    const std::atomic<bool>& alive_;
    std::shared_ptr<carplay::ITcpConn> conn_;
    std::shared_ptr<Shared> state_;
    core::UdpPeer peer_;
};

// ---------------------------------------------------------------------------
// LwipTcpListenerAdapter
// ---------------------------------------------------------------------------
class LwipTcpListenerAdapter final : public core::ITcpListener {
public:
    LwipTcpListenerAdapter(carplay::LwipStack& stack, const std::atomic<bool>& alive)
        : stack_(stack), alive_(alive), state_(std::make_shared<Shared>()) {}

    ~LwipTcpListenerAdapter() override { stop(); }

    bool start(const std::string&, uint16_t port, std::string* err) override {
        if (!alive_.load()) {
            if (err) *err = "lwIP stack not running";
            return false;
        }
        auto prom = std::make_shared<std::promise<std::shared_ptr<carplay::ITcpServer>>>();
        auto fut = prom->get_future();
        auto st = state_;
        stack_.post([stack=&stack_, live=&alive_, port, prom, st]() {
            auto srv = stack->listen_tcp(port, [st,stack,live](std::shared_ptr<carplay::ITcpConn> conn) {
                {
                    std::lock_guard<std::mutex> lock(st->mu);
                    if (st->stopped || st->accepted.size()>=2) {
                        conn->close_now();
                        return;
                    }
                    // Install callbacks on the stack thread before the first
                    // TCP payload can arrive, even if accept() is delayed.
                    st->accepted.push_back(std::make_unique<LwipTcpStreamAdapter>(*stack,*live,std::move(conn)));
                }
                st->cv.notify_one();
            });
            prom->set_value(std::move(srv));
        });
        if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
            if (err) *err = "lwIP listen_tcp timeout";
            return false;
        }
        server_ = fut.get();
        if (!server_) {
            if (err) *err = "lwIP listen_tcp failed";
            return false;
        }
        port_ = server_->local_port();
        return true;
    }

    std::unique_ptr<core::ITcpStream> accept(int timeoutMs) override {
        std::unique_lock<std::mutex> lock(state_->mu);
        auto ready = [&] {
            return !state_->accepted.empty() || state_->stopped || !alive_.load();
        };
        if (!ready()) {
            if (timeoutMs <= 0) {
                state_->cv.wait(lock, ready);
            } else if (!state_->cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), ready)) {
                return nullptr;
            }
        }
        if (state_->accepted.empty()) return nullptr;
        auto conn = std::move(state_->accepted.front());
        state_->accepted.pop_front();
        return conn;
    }

    uint16_t port() const override { return port_; }

    void stop() override {
        std::deque<std::unique_ptr<core::ITcpStream>> leftover;
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            state_->stopped = true;
            leftover.swap(state_->accepted);
        }
        state_->cv.notify_all();
        auto srv = std::move(server_);
        leftover.clear();
        if (srv) stack_.post([srv] { srv->close_now(); });
    }

private:
    struct Shared {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::unique_ptr<core::ITcpStream>> accepted;
        bool stopped = false;
    };

    carplay::LwipStack& stack_;
    const std::atomic<bool>& alive_;
    std::shared_ptr<carplay::ITcpServer> server_;
    std::shared_ptr<Shared> state_;
    uint16_t port_ = 0;
};

// ---------------------------------------------------------------------------
// LwipUdpSocketAdapter
// ---------------------------------------------------------------------------
class LwipUdpSocketAdapter final : public core::IUdpSocket {
public:
    LwipUdpSocketAdapter(carplay::LwipStack& stack, const std::atomic<bool>& alive)
        : stack_(stack), alive_(alive), state_(std::make_shared<Shared>()) {}

    ~LwipUdpSocketAdapter() override { close(); }

    bool bind(uint16_t port, std::string* err) override {
        if (!alive_.load()) {
            if (err) *err = "lwIP stack not running";
            return false;
        }
        auto prom = std::make_shared<std::promise<std::shared_ptr<carplay::IUdpSocket>>>();
        auto fut = prom->get_future();
        auto st = state_;
        stack_.post([stack=&stack_, port, prom, st]() {
            auto sock = stack->bind_udp(port, [st](const carplay::Ip6Endpoint& from,
                                                   const uint8_t* data, size_t len) {
                if (!data || !len) return;
                {
                    std::lock_guard<std::mutex> lock(st->mu);
                    if (st->closed) return;
                    if (st->rx.size() >= 256) st->rx.pop_front();
                    st->rx.push_back({from, carplay::Bytes(data, data + len)});
                }
                st->cv.notify_one();
            });
            prom->set_value(std::move(sock));
        });
        if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
            if (err) *err = "lwIP bind_udp timeout";
            return false;
        }
        sock_ = fut.get();
        if (!sock_) {
            if (err) *err = "lwIP bind_udp failed";
            return false;
        }
        port_ = sock_->local_port();
        return true;
    }

    int recv(uint8_t* buf, size_t n, int timeoutMs) override {
        if (!buf || n == 0) return 0;
        std::unique_lock<std::mutex> lock(state_->mu);
        auto ready = [&] {
            return !state_->rx.empty() || state_->closed || !alive_.load();
        };
        if (!timeoutMs && !ready()) return 0;
        if (!ready()) {
            if (timeoutMs < 0) {
                state_->cv.wait(lock, ready);
            } else if (!state_->cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), ready)) {
                return 0;
            }
        }
        if (state_->rx.empty()) return -1;
        auto pkt = std::move(state_->rx.front());
        state_->rx.pop_front();
        lastFrom_ = pkt.from;
        hasLastFrom_ = true;
        const size_t take = std::min(n, pkt.data.size());
        std::memcpy(buf, pkt.data.data(), take);
        return static_cast<int>(take);
    }

    bool send(const uint8_t* buf, size_t n) override {
        if (!buf || n == 0 || !alive_.load()) return false;
        carplay::Ip6Endpoint dst;
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            if (state_->closed || !hasLastFrom_) return false;
            dst = lastFrom_;
        }
        return sendRaw(dst, buf, n);
    }

    bool sendTo(const core::UdpPeer& peer, uint16_t port, const uint8_t* buf, size_t n) override {
        if (!peer.valid || !port || !buf || n == 0 || !alive_.load()) return false;
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            if (state_->closed) return false;
        }
        carplay::Ip6Endpoint dst;
        dst.addr = peer.address;
        dst.port = port;
        return sendRaw(dst, buf, n);
    }

    uint16_t port() const override { return port_; }

    void close() override {
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            state_->closed = true;
        }
        state_->cv.notify_all();
        auto s = std::move(sock_);
        if (s) {
            stack_.post([s = std::move(s)]() { s->close_now(); });
        }
    }

private:
    bool sendRaw(const carplay::Ip6Endpoint& dst, const uint8_t* buf, size_t n) {
        auto s = sock_;
        if (!s) return false;
        carplay::Bytes copy(buf, buf + n);
        stack_.post([s = std::move(s), dst, data = std::move(copy)]() {
            s->send_to_now(dst, data.data(), data.size());
        });
        return true;
    }

    struct Packet {
        carplay::Ip6Endpoint from;
        carplay::Bytes data;
    };
    struct Shared {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<Packet> rx;
        bool closed = false;
    };

    carplay::LwipStack& stack_;
    const std::atomic<bool>& alive_;
    std::shared_ptr<carplay::IUdpSocket> sock_;
    std::shared_ptr<Shared> state_;
    carplay::Ip6Endpoint lastFrom_{};
    bool hasLastFrom_ = false;
    uint16_t port_ = 0;
};

} // namespace

core::PlatformServices makeLwipPlatformServices(carplay::LwipStack& stack,
                                                LwipNetworkInfo& netInfo,
                                                const std::atomic<bool>& stackAlive) {
    core::PlatformServices s;
    s.network = &netInfo;
    s.makeTcpListener = [&stack, &stackAlive]() -> std::unique_ptr<core::ITcpListener> {
        return std::make_unique<LwipTcpListenerAdapter>(stack, stackAlive);
    };
    s.makeMdnsAdvertiser = []() -> std::unique_ptr<core::IMdnsAdvertiser> {
        return {};
    };
    s.makeUdpSocket = [&stack, &stackAlive]() -> std::unique_ptr<core::IUdpSocket> {
        return std::make_unique<LwipUdpSocketAdapter>(stack, stackAlive);
    };
    return s;
}

} // namespace allplay::wired
