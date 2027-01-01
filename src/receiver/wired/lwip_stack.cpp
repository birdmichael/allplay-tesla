#include "lwip_stack.h"
#include "wired_compat.h"

#include <arpa/inet.h>
#include <cstring>

extern "C" {
#include "lwip/ethip6.h"
#include "lwip/init.h"
#include "lwip/ip6_addr.h"
#include "lwip/mld6.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"
#include "netif/ethernet.h"

u32_t sys_now(void) {
    return static_cast<u32_t>(carplay::now_ms());
}
}

namespace carplay {

namespace {
constexpr const char* kTag = "lwip";

Ip6Endpoint from_lwip_addr(const ip_addr_t* addr, u16_t port) {
    Ip6Endpoint ep;
    ep.port = port;
    if (addr && IP_IS_V6(addr)) {
        const ip6_addr_t* a6 = ip_2_ip6(addr);
        std::memcpy(ep.addr.data(), a6->addr, 16);
    }
    return ep;
}

ip_addr_t to_lwip_addr(const Ip6Endpoint& ep, struct netif* nf) {
    ip_addr_t a;
    IP_SET_TYPE_VAL(a, IPADDR_TYPE_V6);
    std::memcpy(ip_2_ip6(&a)->addr, ep.addr.data(), 16);
    ip6_addr_clear_zone(ip_2_ip6(&a));
    if (nf && ip6_addr_lacks_zone(ip_2_ip6(&a), IP6_UNICAST)) {
        ip6_addr_assign_zone(ip_2_ip6(&a), IP6_UNICAST, nf);
    }
    return a;
}
} // namespace

// --- LwipTcpConn ---

LwipTcpConn::~LwipTcpConn() {
    close_now();
}

void LwipTcpConn::set_callbacks(DataCb on_data, CloseCb on_close) {
    on_data_ = std::move(on_data);
    on_close_ = std::move(on_close);
}

bool LwipTcpConn::send_now(const uint8_t* data, size_t len) {
    if (closed_ || !pcb_) return false;
    if (len == 0) return true;
    if (len>1024*1024-tx_buf_.size()) { close_now(); return false; }
    tx_buf_.insert(tx_buf_.end(), data, data + len);
    flush_tx();
    return true;
}

void LwipTcpConn::flush_tx() {
    if (closed_ || !pcb_ || tx_buf_.empty()) return;
    while (!tx_buf_.empty()) {
        u16_t avail = tcp_sndbuf(pcb_);
        if (avail == 0) break;
        u16_t chunk = static_cast<u16_t>(std::min<size_t>(avail, tx_buf_.size()));
        err_t err = tcp_write(pcb_, tx_buf_.data(), chunk, TCP_WRITE_FLAG_COPY);
        if (err == ERR_OK) {
            tx_buf_.erase(tx_buf_.begin(), tx_buf_.begin() + chunk);
        } else if (err == ERR_MEM) {
            break;
        } else {
            LOGW(kTag, "tcp_write failed err=%d", static_cast<int>(err));
            close_now();
            return;
        }
    }
    if (pcb_) tcp_output(pcb_);
}

void LwipTcpConn::close_now() {
    if (closed_) return;
    closed_ = true;
    auto hold = std::move(self_hold_);
    if (pcb_) {
        struct tcp_pcb* p = pcb_;
        pcb_ = nullptr;
        tcp_arg(p, nullptr);
        tcp_recv(p, nullptr);
        tcp_sent(p, nullptr);
        tcp_err(p, nullptr);
        tcp_poll(p, nullptr, 0);
        if (tcp_close(p) != ERR_OK) {
            tcp_abort(p);
        }
    }
    tx_buf_.clear();
    if (on_close_) {
        auto cb = std::move(on_close_);
        on_close_ = nullptr;
        cb();
    }
}

void LwipTcpConn::handle_recv(const uint8_t* data, size_t len) {
    if (closed_) return;
    if (on_data_) on_data_(data, len);
}

void LwipTcpConn::handle_err() {
    pcb_ = nullptr; // lwIP already freed pcb before calling err callback
    close_now();
}

// --- LwipTcpServer ---

LwipTcpServer::~LwipTcpServer() {
    close_now();
}

void LwipTcpServer::close_now() {
    auto hold = std::move(self_hold_);
    if (pcb_) {
        struct tcp_pcb* p = pcb_;
        pcb_ = nullptr;
        tcp_arg(p, nullptr);
        tcp_accept(p, nullptr);
        tcp_close(p);
    }
}

// --- LwipUdpSocket ---

LwipUdpSocket::~LwipUdpSocket() {
    close_now();
}

bool LwipUdpSocket::send_to_now(const Ip6Endpoint& dst, const uint8_t* data, size_t len) {
    if (!pcb_ || len > 65500) return false;
    struct pbuf* p = pbuf_alloc(PBUF_TRANSPORT, static_cast<u16_t>(len), PBUF_RAM);
    if (!p) return false;
    std::memcpy(p->payload, data, len);
    ip_addr_t ip = to_lwip_addr(dst, netif_default);
    err_t err = udp_sendto(pcb_, p, &ip, dst.port);
    pbuf_free(p);
    return err == ERR_OK;
}

void LwipUdpSocket::close_now() {
    auto hold = std::move(self_hold_);
    if (pcb_) {
        struct udp_pcb* p = pcb_;
        pcb_ = nullptr;
        udp_recv(p, nullptr, nullptr);
        udp_remove(p);
    }
}

// --- LwipStack ---

bool LwipStack::initialized_ = false;

LwipStack::LwipStack() {
    if (!initialized_) {
        lwip_init();
        initialized_ = true;
    }
}

LwipStack::~LwipStack() {
    bring_down();
}

void LwipStack::set_io(EthTxCb eth_tx, WakeCb wake_cb) {
    eth_tx_ = std::move(eth_tx);
    wake_cb_ = std::move(wake_cb);
}

err_t LwipStack::netif_init_cb(struct netif* nf) {
    nf->name[0] = 'c';
    nf->name[1] = 'p';
    nf->mtu = 1500;
    nf->hwaddr_len = 6;
    nf->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHERNET | NETIF_FLAG_LINK_UP | NETIF_FLAG_MLD6;
    nf->output_ip6 = ethip6_output;
    nf->linkoutput = link_output_cb;
    return ERR_OK;
}

err_t LwipStack::link_output_cb(struct netif* nf, struct pbuf* p) {
    auto* self = static_cast<LwipStack*>(nf->state);
    if (!self || !self->eth_tx_ || p->tot_len > 1600) return ERR_IF;
    uint8_t buf[1600];
    pbuf_copy_partial(p, buf, p->tot_len, 0);
    return self->eth_tx_(buf, p->tot_len) ? ERR_OK : ERR_MEM;
}

bool LwipStack::bring_up(const std::array<uint8_t, 6>& mac) {
    bring_down();
    netif_ = std::make_unique<struct netif>();
    std::memset(netif_.get(), 0, sizeof(struct netif));
    std::memcpy(netif_->hwaddr, mac.data(), 6);

    if (!netif_add_noaddr(netif_.get(), this, netif_init_cb, ethernet_input)) {
        netif_.reset();
        return false;
    }
    netif_set_default(netif_.get());
    netif_set_link_up(netif_.get());
    netif_set_up(netif_.get());

    // Static link-local fe80::2 (same convention as other CarPlay receivers on wired NCM)
    ip6_addr_t ll;
    IP6_ADDR(&ll, PP_HTONL(0xfe800000UL), 0, 0, PP_HTONL(2UL));
    netif_ip6_addr_set(netif_.get(), 0, &ll);
    netif_ip6_addr_set_state(netif_.get(), 0, IP6_ADDR_PREFERRED);

    // Join solicited-node multicast ff02::1:ff00:2 and all-nodes ff02::1
    ip6_addr_t snm;
    ip6_addr_set_solicitednode(&snm, ll.addr[3]);
    mld6_joingroup_netif(netif_.get(), &snm);

    up_ = true;
    LOGI(kTag, "netif cp0 UP: fe80::2/64");
    return true;
}

void LwipStack::bring_down() {
    if (up_ && netif_) {
        poll(); // Drain posted closes on the USB thread before removing the netif.
        netif_set_down(netif_.get());
        netif_remove(netif_.get());
    }
    netif_.reset();
    up_ = false;
}

void LwipStack::input_ethernet(const uint8_t* frame, size_t len) {
    if (!up_ || !netif_ || len < 14 || len > 1600) return;
    struct pbuf* p = pbuf_alloc(PBUF_RAW, static_cast<u16_t>(len), PBUF_POOL);
    if (!p) return;
    if (pbuf_take(p, frame, static_cast<u16_t>(len)) != ERR_OK) {
        pbuf_free(p);
        return;
    }
    if (netif_->input(p, netif_.get()) != ERR_OK) {
        pbuf_free(p);
    }
}

void LwipStack::poll() {
    std::queue<std::function<void()>> local;
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        std::swap(local, tasks_);
    }
    while (!local.empty()) {
        auto fn = std::move(local.front());
        local.pop();
        if (fn) fn();
    }
    sys_check_timeouts();
}

void LwipStack::post(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        tasks_.push(std::move(fn));
    }
    if (wake_cb_) wake_cb_();
}

uint16_t LwipStack::alloc_ephemeral_port() {
    uint16_t p = next_ephemeral_++;
    if (next_ephemeral_ < 49152 || next_ephemeral_ > 64000) next_ephemeral_ = 49152;
    return p;
}

std::shared_ptr<ITcpServer> LwipStack::listen_tcp(uint16_t port, ITcpServer::AcceptCb on_accept) {
    struct tcp_pcb* pcb = tcp_new_ip_type(IPADDR_TYPE_V6);
    if (!pcb) return nullptr;

    uint16_t bind_port = port;
    err_t err = ERR_USE;
    if (bind_port != 0) {
        err = tcp_bind(pcb, IP6_ADDR_ANY, bind_port);
    } else {
        for (int tries = 0; tries < 64; ++tries) {
            bind_port = alloc_ephemeral_port();
            err = tcp_bind(pcb, IP6_ADDR_ANY, bind_port);
            if (err == ERR_OK) break;
        }
    }
    if (err != ERR_OK) {
        tcp_close(pcb);
        LOGE(kTag, "tcp_bind(%u) failed err=%d", bind_port, static_cast<int>(err));
        return nullptr;
    }

    struct tcp_pcb* lpcb = tcp_listen_with_backlog(pcb, 8);
    if (!lpcb) {
        tcp_close(pcb);
        return nullptr;
    }

    auto srv = std::make_shared<LwipTcpServer>();
    srv->pcb_ = lpcb;
    srv->local_port_ = bind_port;
    srv->on_accept_ = std::move(on_accept);
    srv->self_hold_ = srv;

    tcp_arg(lpcb, srv.get());
    tcp_accept(lpcb, [](void* arg, struct tcp_pcb* newpcb, err_t aerr) -> err_t {
        if (aerr != ERR_OK || !newpcb || !arg) return ERR_VAL;
        auto* s = static_cast<LwipTcpServer*>(arg);
        tcp_nagle_disable(newpcb);

        auto conn = std::make_shared<LwipTcpConn>();
        conn->pcb_ = newpcb;
        conn->remote_ = from_lwip_addr(&newpcb->remote_ip, newpcb->remote_port);
        conn->self_hold_ = conn;

        tcp_arg(newpcb, conn.get());
        tcp_recv(newpcb, [](void* carg, struct tcp_pcb* tpcb, struct pbuf* p, err_t rerr) -> err_t {
            auto* c = static_cast<LwipTcpConn*>(carg);
            if (!c) {
                if (p) pbuf_free(p);
                return ERR_OK;
            }
            if (!p) {
                c->close_now();
                return ERR_OK;
            }
            if (rerr != ERR_OK) {
                pbuf_free(p);
                c->close_now();
                return rerr;
            }
            Bytes buf(p->tot_len);
            pbuf_copy_partial(p, buf.data(), p->tot_len, 0);
            tcp_recved(tpcb, p->tot_len);
            pbuf_free(p);
            c->handle_recv(buf.data(), buf.size());
            return ERR_OK;
        });
        tcp_sent(newpcb, [](void* carg, struct tcp_pcb*, u16_t) -> err_t {
            auto* c = static_cast<LwipTcpConn*>(carg);
            if (c) c->flush_tx();
            return ERR_OK;
        });
        tcp_err(newpcb, [](void* carg, err_t) {
            auto* c = static_cast<LwipTcpConn*>(carg);
            if (c) c->handle_err();
        });

        if (s->on_accept_) s->on_accept_(conn);
        return ERR_OK;
    });

    LOGI(kTag, "TCP listening on [::]:%u", bind_port);
    return srv;
}

std::shared_ptr<IUdpSocket> LwipStack::bind_udp(uint16_t port, IUdpSocket::RecvCb on_recv) {
    struct udp_pcb* pcb = udp_new_ip_type(IPADDR_TYPE_V6);
    if (!pcb) return nullptr;

    uint16_t bind_port = port;
    err_t err = ERR_USE;
    if (bind_port != 0) {
        err = udp_bind(pcb, IP6_ADDR_ANY, bind_port);
    } else {
        for (int tries = 0; tries < 64; ++tries) {
            bind_port = alloc_ephemeral_port();
            err = udp_bind(pcb, IP6_ADDR_ANY, bind_port);
            if (err == ERR_OK) break;
        }
    }
    if (err != ERR_OK) {
        udp_remove(pcb);
        LOGE(kTag, "udp_bind(%u) failed err=%d", bind_port, static_cast<int>(err));
        return nullptr;
    }

    auto sock = std::make_shared<LwipUdpSocket>();
    sock->pcb_ = pcb;
    sock->local_port_ = bind_port;
    sock->on_recv_ = std::move(on_recv);
    sock->self_hold_ = sock;

    udp_recv(pcb, [](void* arg, struct udp_pcb*, struct pbuf* p,
                     const ip_addr_t* addr, u16_t rport) {
        if (!p) return;
        auto* s = static_cast<LwipUdpSocket*>(arg);
        if (s && s->on_recv_) {
            Bytes buf(p->tot_len);
            pbuf_copy_partial(p, buf.data(), p->tot_len, 0);
            Ip6Endpoint ep = from_lwip_addr(addr, rport);
            s->on_recv_(ep, buf.data(), buf.size());
        }
        pbuf_free(p);
    }, sock.get());

    LOGD(kTag, "UDP bound on [::]:%u", bind_port);
    return sock;
}

} // namespace carplay
