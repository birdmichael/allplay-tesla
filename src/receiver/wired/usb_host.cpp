#include "usb_host.h"
#include "wired_compat.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace carplay {

namespace {

constexpr const char* kTag = "usb-host";
constexpr int kNcmInUrbsPerFunc = 4;
constexpr int kUsbmuxInUrbs = 2;
constexpr int kNcmOutPoolSize = 24;
constexpr size_t kNcmOutBufSize = 2048;
constexpr uint64_t kNcmOutTimeoutMs = 200;
constexpr uint64_t kUsbmuxOutTimeoutMs = 5000;
constexpr int kMacTableSize = 32;

bool read_text_file(const std::string& path, std::string& out) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[256];
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
        buf[--n] = '\0';
    }
    out.assign(buf, static_cast<size_t>(n));
    return true;
}

bool find_iphone_sysfs(std::string& out_dev) {
    DIR* dir = ::opendir("/sys/bus/usb/devices");
    if (!dir) return false;
    struct dirent* de = nullptr;
    while ((de = ::readdir(dir)) != nullptr) {
        const char* name = de->d_name;
        if (name[0] == '.' || std::strchr(name, ':') != nullptr) continue;
        std::string base = std::string("/sys/bus/usb/devices/") + name;
        std::string vid, pid;
        if (!read_text_file(base + "/idVendor", vid)) continue;
        if (vid != "05ac") continue;
        if (!read_text_file(base + "/idProduct", pid)) continue;
        // iPhone PIDs: 12a8 (standard), 12a0..12af
        if (pid.size() == 4 && pid.compare(0, 3, "12a") == 0) {
            out_dev = name;
            ::closedir(dir);
            return true;
        }
    }
    ::closedir(dir);
    return false;
}

bool resolve_usb_dev_node(const std::string& dev_name, std::string& out_node) {
    std::string base = "/sys/bus/usb/devices/" + dev_name;
    std::string bus, dev;
    if (!read_text_file(base + "/busnum", bus) || !read_text_file(base + "/devnum", dev)) {
        return false;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "/dev/bus/usb/%03d/%03d",
                  std::atoi(bus.c_str()), std::atoi(dev.c_str()));
    out_node = buf;
    return true;
}

int usb_control_in(int fd, uint8_t req_type, uint8_t req, uint16_t val, uint16_t idx,
                   void* data, uint16_t len, unsigned int timeout_ms) {
    struct usbdevfs_ctrltransfer ctrl {};
    ctrl.bRequestType = req_type;
    ctrl.bRequest = req;
    ctrl.wValue = val;
    ctrl.wIndex = idx;
    ctrl.wLength = len;
    ctrl.timeout = timeout_ms;
    ctrl.data = data;
    return ::ioctl(fd, USBDEVFS_CONTROL, &ctrl);
}

// Use only free interfaces on an already accessible data port. Never
// detach a kernel driver or change permissions on another USB function.
bool claim_interface(int usb_fd, uint8_t ifnum) {
    unsigned int id=ifnum;
    return ::ioctl(usb_fd,USBDEVFS_CLAIMINTERFACE,&id)==0;
}

bool switch_carplay_configuration(std::string& dev_name, const std::atomic<bool>& stop_flag) {
    std::string base = "/sys/bus/usb/devices/" + dev_name;

    std::string cfg_str, ncfg_str;
    read_text_file(base + "/bConfigurationValue", cfg_str);
    read_text_file(base + "/bNumConfigurations", ncfg_str);
    int cur_cfg = std::atoi(cfg_str.c_str());
    int num_cfg = std::atoi(ncfg_str.c_str());
    LOGI(kTag, "iPhone %s detected: cfg=%d/%d", dev_name.c_str(), cur_cfg, num_cfg);

    if (num_cfg < CARPLAY_CONFIGURATION) {
        std::string node;
        if (!resolve_usb_dev_node(dev_name, node)) {
            LOGE(kTag, "cannot resolve USB device node for %s", dev_name.c_str());
            return false;
        }
        int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            LOGE(kTag, "open %s failed: %s", node.c_str(), std::strerror(errno));
            return false;
        }
        uint8_t ans[4] = {0};
        int rc = usb_control_in(fd, 0xC0, 0x52, 0, 4, ans, 1, 1000);
        ::close(fd);
        LOGI(kTag, "sent Apple CarPlay switch (0xC0/0x52 wIndex=4): rc=%d", rc);
        if (rc < 0) {
            LOGW(kTag, "0xC0/0x52 returned error (%s); trying 0x40/0x52 fallback", std::strerror(errno));
            fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
            if (fd >= 0) {
                rc = usb_control_in(fd, 0x40, 0x52, 0, 4, nullptr, 0, 1000);
                ::close(fd);
                LOGI(kTag, "fallback 0x40/0x52 rc=%d", rc);
            }
        }

        // Wait up to 8s for iPhone to re-enumerate with bNumConfigurations >= 6
        uint64_t deadline = now_ms() + 8000;
        bool ready = false;
        while (!stop_flag.load() && now_ms() < deadline) {
            ::usleep(150000);
            std::string found;
            if (!find_iphone_sysfs(found) || found!=dev_name) continue;
            std::string nstr;
            if (read_text_file("/sys/bus/usb/devices/" + found + "/bNumConfigurations", nstr)) {
                int n = std::atoi(nstr.c_str());
                if (n >= CARPLAY_CONFIGURATION) {
                    dev_name = found;
                    base = "/sys/bus/usb/devices/" + dev_name;
                    ready = true;
                    break;
                }
            }
        }
        if (!ready) {
            LOGE(kTag, "iPhone did not re-enumerate with %d configurations", CARPLAY_CONFIGURATION);
            return false;
        }
    }

    read_text_file(base + "/bConfigurationValue", cfg_str);
    if (std::atoi(cfg_str.c_str()) != CARPLAY_CONFIGURATION) {
        LOGI(kTag, "selecting USB configuration %d on %s", CARPLAY_CONFIGURATION, dev_name.c_str());
        {
            std::string node;
            bool ok = false;
            if (resolve_usb_dev_node(dev_name, node)) {
                int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
                if (fd >= 0) {
                    unsigned int cfg = CARPLAY_CONFIGURATION;
                    ok = (::ioctl(fd, USBDEVFS_SETCONFIGURATION, &cfg) == 0);
                    ::close(fd);
                }
            }
            if (!ok) {
                LOGE(kTag, "failed to set USB configuration 6: %s", std::strerror(errno));
                return false;
            }
        }
        ::usleep(250000);
    }
    return true;
}

bool parse_mac_str(const char* s, std::array<uint8_t, 6>& out) {
    unsigned int b[6];
    if (std::sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; ++i) out[i] = static_cast<uint8_t>(b[i]);
    return true;
}

enum class UrbKind { NcmIn, NcmStatus, MuxIn, NcmOut, MuxOut };

struct UrbSlot {
    UrbKind kind = UrbKind::NcmIn;
    int func_idx = 0;
    std::vector<uint8_t> buf;
    bool active = false;
    bool discarded = false;
    uint64_t submitted_ms = 0;
    struct usbdevfs_urb urb {};
};

struct MacEntry {
    uint8_t mac[6]{};
    int func_idx = -1;
    bool valid = false;
};

int mac_lookup(const MacEntry* tbl, const uint8_t* mac) {
    for (int i = 0; i < kMacTableSize; ++i) {
        if (tbl[i].valid && std::memcmp(tbl[i].mac, mac, 6) == 0) return tbl[i].func_idx;
    }
    return -1;
}

void mac_learn(MacEntry* tbl, const uint8_t* mac, int func_idx) {
    if (mac[0] & 1u) return; // ignore multicast
    int empty = -1;
    for (int i = 0; i < kMacTableSize; ++i) {
        if (tbl[i].valid && std::memcmp(tbl[i].mac, mac, 6) == 0) {
            tbl[i].func_idx = func_idx;
            return;
        }
        if (!tbl[i].valid && empty < 0) empty = i;
    }
    int idx = (empty >= 0) ? empty : 0;
    std::memcpy(tbl[idx].mac, mac, 6);
    tbl[idx].func_idx = func_idx;
    tbl[idx].valid = true;
}

bool submit_slot(int usb_fd, UrbSlot* s, uint8_t ep, uint8_t type, size_t len, uint32_t flags = 0) {
    std::memset(&s->urb, 0, sizeof(s->urb));
    s->urb.type = type;
    s->urb.endpoint = ep;
    s->urb.flags = flags;
    s->urb.buffer = s->buf.data();
    s->urb.buffer_length = static_cast<int>(len);
    s->urb.usercontext = s;
    if (::ioctl(usb_fd, USBDEVFS_SUBMITURB, &s->urb) < 0) return false;
    s->active = true;
    s->discarded = false;
    s->submitted_ms = now_ms();
    return true;
}

struct NcmRxBridgeCtx {
    int func_idx;
    MacEntry* mac_table;
    const UsbHost::NcmRxCb* cb;
};

void on_ntb_eth_frame(const uint8_t* frame, size_t len, void* vctx) {
    auto* ctx = static_cast<NcmRxBridgeCtx*>(vctx);
    if (len >= 14) {
        mac_learn(ctx->mac_table, frame + 6, ctx->func_idx);
    }
    if (ctx->cb && *ctx->cb) {
        (*ctx->cb)(frame, len);
    }
}

} // namespace

UsbHost::UsbHost() {
    wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}

UsbHost::~UsbHost() {
    stop();
    if (wake_fd_ >= 0) {
        ::close(wake_fd_);
        wake_fd_ = -1;
    }
}

void UsbHost::set_callbacks(ReadyCb on_ready, DisconnectCb on_disconnect,
                            NcmRxCb on_ncm_rx, MuxRxCb on_mux_rx, TickCb on_tick) {
    on_ready_ = std::move(on_ready);
    on_disconnect_ = std::move(on_disconnect);
    on_ncm_rx_ = std::move(on_ncm_rx);
    on_mux_rx_ = std::move(on_mux_rx);
    on_tick_ = std::move(on_tick);
}

bool UsbHost::start() {
    if (worker_.joinable()) return true;
    if (wake_fd_<0) return false;
    stop_.store(false);
    worker_ = std::thread(&UsbHost::run_loop, this);
    return true;
}

void UsbHost::stop() {
    stop_.store(true);
    wake();
    if (worker_.joinable()) worker_.join();
}

void UsbHost::wake() {
    if (wake_fd_ >= 0) {
        uint64_t one = 1;
        ssize_t r = ::write(wake_fd_, &one, sizeof(one));
        (void)r;
    }
}

bool UsbHost::send_ncm_frame(const uint8_t* frame, size_t len) {
    if (!in_session_ || len == 0 || len > 1600) return false;
    if (ncm_tx_q_.size() >= 128) return false;
    ncm_tx_q_.push(PendingEth{Bytes(frame, frame + len)});
    return true;
}

void UsbHost::request_restart() {
    restart_.store(true);
    wake();
}

bool UsbHost::send_mux_packet(const uint8_t* data, size_t len) {
    if (!connected_.load(std::memory_order_acquire) || len == 0 || len > USBMUX_FRAME_MAX) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mux_tx_mu_);
        if (mux_tx_q_.size() >= 256) return false;
        mux_tx_q_.emplace(data, data + len);
    }
    wake();
    return true;
}

void UsbHost::run_loop() {
    bool logged_waiting = false;
    std::string tried;
    while (!stop_.load()) {
        std::string dev_name;
        const bool present = find_iphone_sysfs(dev_name);
        if (!present) tried.clear();
        if (!present || tried==dev_name || (eligible && !eligible())) {
            if (!logged_waiting) {
                LOGI(kTag, "waiting for iPhone on USB...");
                logged_waiting = true;
            }
            if (on_tick_) on_tick_();
            struct pollfd p { wake_fd_, POLLIN, 0 };
            if (::poll(&p, 1, 250) > 0 && (p.revents & POLLIN)) {
                uint64_t v = 0;
                ssize_t r = ::read(wake_fd_, &v, sizeof(v));
                (void)r;
            }
            continue;
        }
        logged_waiting = false;
        // Failure leaves wireless available. Never loop reconfiguration on
        // the phone that is still plugged in.
        tried=dev_name;
        run_device_session(dev_name);
        if (!stop_.load()) {
            // Brief cool-down to avoid rapid USB hub churn
            for (int i = 0; i < 15 && !stop_.load(); ++i) {
                if (on_tick_) on_tick_();
                ::usleep(100000);
            }
        }
    }
}

bool UsbHost::run_device_session(std::string& dev_name) {
    if (!switch_carplay_configuration(dev_name, stop_)) {
        return false;
    }

    std::string base = "/sys/bus/usb/devices/" + dev_name;
    std::string serial;
    read_text_file(base + "/serial", serial);
    std::string initial_devnum;
    read_text_file(base + "/devnum", initial_devnum);

    // Parse raw USB descriptors
    int dfd = ::open((base + "/descriptors").c_str(), O_RDONLY | O_CLOEXEC);
    if (dfd < 0) {
        LOGE(kTag, "failed to open descriptors for %s", dev_name.c_str());
        return false;
    }
    uint8_t desc_buf[8192];
    ssize_t desc_len = ::read(dfd, desc_buf, sizeof(desc_buf));
    ::close(dfd);
    if (desc_len <= 0) return false;

    carplay_usb_layout_t layout {};
    if (parse_carplay_descriptors(desc_buf, static_cast<size_t>(desc_len), &layout) != 0) {
        LOGE(kTag, "CarPlay Config 6 descriptors incomplete on %s", dev_name.c_str());
        return false;
    }
    LOGI(kTag, "USB layout: mux_if=%u (in=0x%02x out=0x%02x), ncm_count=%d first=(%u,%u)",
         layout.mux_if, layout.mux_in_ep, layout.mux_out_ep,
         layout.ncm_count, layout.ncm[0].control_if, layout.ncm[0].data_if);

    std::string node;
    if (!resolve_usb_dev_node(dev_name, node)) return false;
    int usb_fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (usb_fd < 0) {
        LOGE(kTag, "open %s failed: %s", node.c_str(), std::strerror(errno));
        return false;
    }

    auto cleanup_fd = [&]() {
        connected_.store(false, std::memory_order_release);
        in_session_ = false;
        while (!ncm_tx_q_.empty()) ncm_tx_q_.pop();
        {
            std::lock_guard<std::mutex> lk(mux_tx_mu_);
            while (!mux_tx_q_.empty()) mux_tx_q_.pop();
        }
        ::close(usb_fd);
    };

    if (!claim_interface(usb_fd, layout.mux_if)) {
        LOGE(kTag, "claim USBMUX interface %u failed: %s", layout.mux_if, std::strerror(errno));
        cleanup_fd();
        return false;
    }
    for (int i = 0; i < layout.ncm_count; ++i) {
        if (!claim_interface(usb_fd, layout.ncm[i].control_if) ||
            !claim_interface(usb_fd, layout.ncm[i].data_if)) {
            LOGE(kTag, "claim NCM interface (%u,%u) failed: %s",
                 layout.ncm[i].control_if, layout.ncm[i].data_if, std::strerror(errno));
            cleanup_fd();
            return false;
        }
        struct usbdevfs_setinterface si {};
        si.interface = layout.ncm[i].data_if;
        si.altsetting = 1;
        if (::ioctl(usb_fd, USBDEVFS_SETINTERFACE, &si) < 0) {
            LOGE(kTag, "setinterface data=%u alt=1 failed: %s",
                 layout.ncm[i].data_if, std::strerror(errno));
            cleanup_fd();
            return false;
        }
    }

    // Read NCM MAC string descriptor (using exact index from NCM functional descriptor!)
    uint8_t mac_desc[255] = {0};
    char mac_str[18] = {0};
    int mac_rc = usb_control_in(usb_fd, 0x80, 0x06,
                                static_cast<uint16_t>(0x0300u | layout.ncm[0].mac_str_idx),
                                0x0409, mac_desc, sizeof(mac_desc), 1000);
    std::array<uint8_t, 6> mac_bytes = {0x02, 0x43, 0x50, 0x00, 0x00, 0x02};
    if (mac_rc >= 0 && format_utf16le_mac(mac_desc, static_cast<size_t>(mac_rc), mac_str) == 0) {
        parse_mac_str(mac_str, mac_bytes);
    } else {
        std::snprintf(mac_str, sizeof(mac_str), "02:43:50:00:00:02");
        LOGW(kTag, "failed to read NCM MAC descriptor (rc=%d), using fallback %s", mac_rc, mac_str);
    }

    // Allocate & submit async URBs
    std::vector<std::unique_ptr<UrbSlot>> all_slots;
    std::vector<UrbSlot*> ncm_out_pool;
    UrbSlot* mux_out = nullptr;

    auto make_slot = [&](UrbKind kind, int fi, size_t cap) -> UrbSlot* {
        auto s = std::make_unique<UrbSlot>();
        s->kind = kind;
        s->func_idx = fi;
        s->buf.resize(cap);
        UrbSlot* raw = s.get();
        all_slots.push_back(std::move(s));
        return raw;
    };

    for (int f = 0; f < layout.ncm_count; ++f) {
        for (int u = 0; u < kNcmInUrbsPerFunc; ++u) {
            UrbSlot* s = make_slot(UrbKind::NcmIn, f, NCM_READ_CHUNK);
            if (!submit_slot(usb_fd, s, layout.ncm[f].in_ep, USBDEVFS_URB_TYPE_BULK, NCM_READ_CHUNK)) {
                LOGE(kTag, "initial NCM IN submit failed: %s", std::strerror(errno));
                cleanup_fd();
                return false;
            }
        }
        if (layout.ncm[f].status_ep != 0) {
            UrbSlot* s = make_slot(UrbKind::NcmStatus, f, 64);
            submit_slot(usb_fd, s, layout.ncm[f].status_ep, USBDEVFS_URB_TYPE_INTERRUPT, 64);
        }
    }
    for (int u = 0; u < kUsbmuxInUrbs; ++u) {
        UrbSlot* s = make_slot(UrbKind::MuxIn, 0, USBMUX_READ_CHUNK);
        if (!submit_slot(usb_fd, s, layout.mux_in_ep, USBDEVFS_URB_TYPE_BULK, USBMUX_READ_CHUNK)) {
            LOGE(kTag, "initial USBMUX IN submit failed: %s", std::strerror(errno));
            cleanup_fd();
            return false;
        }
    }
    for (int i = 0; i < kNcmOutPoolSize; ++i) {
        ncm_out_pool.push_back(make_slot(UrbKind::NcmOut, 0, kNcmOutBufSize));
    }
    mux_out = make_slot(UrbKind::MuxOut, 0, USBMUX_READ_CHUNK);

    UsbDeviceInfo info;
    info.sysfs_name = dev_name;
    info.serial = serial;
    info.ncm_mac_str = mac_str;
    info.ncm_mac = mac_bytes;
    info.ncm_control_if = layout.ncm[0].control_if;
    info.mux_if = layout.mux_if;
    info.ncm_count = layout.ncm_count;

    in_session_ = true;
    restart_.store(false);
    connected_.store(true, std::memory_order_release);
    LOGI(kTag, "iPhone ready: dev=%s ncm_if=%u", dev_name.c_str(), layout.ncm[0].control_if);
    if (on_ready_) on_ready_(info);

    MacEntry mac_table[kMacTableSize];
    uint16_t ncm_seq[MAX_NCM_FUNCTIONS] = {0};
    uint64_t last_health_ms = now_ms();
    std::string end_reason = "stopped";
    bool session_err = false;

    auto flush_ncm_tx = [&]() {
        while (!ncm_tx_q_.empty() && !session_err) {
            int free_slots = 0;
            for (auto* s : ncm_out_pool) if (!s->active) ++free_slots;
            if (free_slots < layout.ncm_count) break;

            PendingEth item = std::move(ncm_tx_q_.front());
            ncm_tx_q_.pop();

            int target = -1;
            if (item.frame.size() >= 6 && !(item.frame[0] & 1u)) {
                target = mac_lookup(mac_table, item.frame.data());
            }
            int start_f = (target >= 0) ? target : 0;
            int end_f = (target >= 0) ? (target + 1) : layout.ncm_count;
            for (int f = start_f; f < end_f; ++f) {
                UrbSlot* out_s = nullptr;
                for (auto* s : ncm_out_pool) {
                    if (!s->active) { out_s = s; break; }
                }
                if (!out_s) break;
                size_t blen = ntb16_build_single(out_s->buf.data(), out_s->buf.size(),
                                                 item.frame.data(), item.frame.size(), ncm_seq[f]++);
                if (blen == 0) continue;
                out_s->func_idx = f;
                if (!submit_slot(usb_fd, out_s, layout.ncm[f].out_ep, USBDEVFS_URB_TYPE_BULK, blen)) {
                    end_reason = std::string("NCM write error: ") + std::strerror(errno);
                    session_err = true;
                    break;
                }
            }
        }
    };

    auto flush_mux_tx = [&]() {
        if (mux_out->active || session_err) return;
        Bytes pkt;
        {
            std::lock_guard<std::mutex> lk(mux_tx_mu_);
            if (mux_tx_q_.empty()) return;
            pkt = std::move(mux_tx_q_.front());
            mux_tx_q_.pop();
        }
        if (pkt.size() > mux_out->buf.size()) mux_out->buf.resize(pkt.size());
        std::memcpy(mux_out->buf.data(), pkt.data(), pkt.size());
        if (!submit_slot(usb_fd, mux_out, layout.mux_out_ep, USBDEVFS_URB_TYPE_BULK, pkt.size())) {
            end_reason = std::string("USBMUX write error: ") + std::strerror(errno);
            session_err = true;
        }
    };

    while (!stop_.load() && !session_err) {
        if (restart_.exchange(false)) {
            end_reason = "restart requested";
            break;
        }
        if (on_tick_) on_tick_();
        flush_ncm_tx();
        flush_mux_tx();

        struct pollfd pfds[2];
        pfds[0].fd = usb_fd;
        pfds[0].events = POLLOUT;
        pfds[1].fd = wake_fd_;
        pfds[1].events = POLLIN;

        int prc = ::poll(pfds, 2, 5);
        if (prc < 0) {
            if (errno == EINTR) continue;
            end_reason = std::string("poll error: ") + std::strerror(errno);
            break;
        }

        if (pfds[1].revents & POLLIN) {
            uint64_t v = 0;
            ssize_t r = ::read(wake_fd_, &v, sizeof(v));
            (void)r;
        }

        if (pfds[0].revents & (POLLERR | POLLHUP)) {
            end_reason = "USB device disconnected";
            break;
        }

        if (pfds[0].revents & POLLOUT) {
            while (!stop_.load() && !session_err) {
                struct usbdevfs_urb* reaped = nullptr;
                if (::ioctl(usb_fd, USBDEVFS_REAPURBNDELAY, &reaped) < 0) {
                    if (errno == EAGAIN) break;
                    end_reason = std::string("USB reap error: ") + std::strerror(errno);
                    session_err = true;
                    break;
                }
                auto* slot = static_cast<UrbSlot*>(reaped->usercontext);
                slot->active = false;
                int st = reaped->status;
                int actual = reaped->actual_length;

                if (slot->kind == UrbKind::NcmIn) {
                    if (st == 0 && actual > 0) {
                        NcmRxBridgeCtx rctx{slot->func_idx, mac_table, &on_ncm_rx_};
                        ntb16_parse(slot->buf.data(), static_cast<size_t>(actual), on_ntb_eth_frame, &rctx);
                    } else if (st != 0 && st != -ENOENT && st != -ECONNRESET) {
                        end_reason = std::string("NCM read ended: ") + std::strerror(-st);
                        session_err = true;
                        break;
                    }
                    if (!submit_slot(usb_fd, slot, layout.ncm[slot->func_idx].in_ep,
                                     USBDEVFS_URB_TYPE_BULK, NCM_READ_CHUNK)) {
                        end_reason = std::string("NCM resubmit failed: ") + std::strerror(errno);
                        session_err = true;
                        break;
                    }
                } else if (slot->kind == UrbKind::NcmStatus) {
                    if (st == 0) {
                        submit_slot(usb_fd, slot, layout.ncm[slot->func_idx].status_ep,
                                    USBDEVFS_URB_TYPE_INTERRUPT, 64);
                    }
                } else if (slot->kind == UrbKind::MuxIn) {
                    if (st == 0 && actual > 0) {
                        if (on_mux_rx_) on_mux_rx_(slot->buf.data(), static_cast<size_t>(actual));
                    } else if (st != 0 && st != -ENOENT && st != -ECONNRESET) {
                        end_reason = std::string("USBMUX read ended: ") + std::strerror(-st);
                        session_err = true;
                        break;
                    }
                    if (!submit_slot(usb_fd, slot, layout.mux_in_ep,
                                     USBDEVFS_URB_TYPE_BULK, USBMUX_READ_CHUNK)) {
                        end_reason = std::string("USBMUX resubmit failed: ") + std::strerror(errno);
                        session_err = true;
                        break;
                    }
                } else if (slot->kind == UrbKind::NcmOut) {
                    if (st != 0 && st != -ENOENT && st != -ECONNRESET) {
                        end_reason = std::string("NCM write status: ") + std::strerror(-st);
                        session_err = true;
                        break;
                    }
                } else if (slot->kind == UrbKind::MuxOut) {
                    if (st != 0) {
                        end_reason = std::string("USBMUX write status: ") + std::strerror(-st);
                        session_err = true;
                        break;
                    }
                }
            }
        }

        // Cancel stuck OUT URBs + periodic sysfs presence check
        uint64_t tnow = now_ms();
        for (auto* s : ncm_out_pool) {
            if (s->active && !s->discarded && tnow - s->submitted_ms >= kNcmOutTimeoutMs) {
                s->discarded = true;
                ::ioctl(usb_fd, USBDEVFS_DISCARDURB, &s->urb);
            }
        }
        if (mux_out->active && !mux_out->discarded &&
            tnow - mux_out->submitted_ms >= kUsbmuxOutTimeoutMs) {
            LOGW(kTag, "USBMUX OUT URB timeout (%d bytes), discarding", mux_out->urb.buffer_length);
            mux_out->discarded = true;
            ::ioctl(usb_fd, USBDEVFS_DISCARDURB, &mux_out->urb);
        }
        if (tnow - last_health_ms >= 1500) {
            last_health_ms = tnow;
            std::string cur_devnum;
            if (!read_text_file(base + "/devnum", cur_devnum) ||
                (!initial_devnum.empty() && cur_devnum != initial_devnum)) {
                end_reason = "iPhone unplugged";
                break;
            }
        }
    }

    // Discard all in-flight URBs before closing fd
    for (auto& s : all_slots) {
        if (s->active) ::ioctl(usb_fd, USBDEVFS_DISCARDURB, &s->urb);
    }

    LOGI(kTag, "USB session ended: %s", end_reason.c_str());
    cleanup_fd();
    if (on_disconnect_) on_disconnect_(end_reason);
    return true;
}

} // namespace carplay
