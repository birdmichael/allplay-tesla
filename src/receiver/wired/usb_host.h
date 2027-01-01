#pragma once

#include "wired_compat.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include "ncm_codec.h"
}

namespace carplay {

struct UsbDeviceInfo {
    std::string sysfs_name;
    std::string serial;
    std::string ncm_mac_str;
    std::array<uint8_t, 6> ncm_mac{};
    uint8_t ncm_control_if = 0;
    uint8_t mux_if = 1;
    int ncm_count = 0;
};

class UsbHost {
public:
    using ReadyCb = std::function<void(const UsbDeviceInfo&)>;
    using DisconnectCb = std::function<void(const std::string& reason)>;
    using NcmRxCb = std::function<void(const uint8_t* frame, size_t len)>;
    using MuxRxCb = std::function<void(const uint8_t* data, size_t len)>;
    using TickCb = std::function<void()>;

    UsbHost();
    ~UsbHost();

    void set_callbacks(ReadyCb on_ready, DisconnectCb on_disconnect,
                       NcmRxCb on_ncm_rx, MuxRxCb on_mux_rx, TickCb on_tick);

    std::function<bool()> eligible;
    bool start();
    void stop();
    void wake();

    // End this session. Re-arm only after an observed physical disconnect.
    void request_restart();

    // Called from lwIP thread (same thread as UsbHost loop) to transmit an Ethernet frame over NCM.
    bool send_ncm_frame(const uint8_t* frame, size_t len);

    // Thread-safe: enqueue a USBMUX bulk OUT transfer.
    bool send_mux_packet(const uint8_t* data, size_t len);
    bool send_mux_packet(const Bytes& data) { return send_mux_packet(data.data(), data.size()); }

    bool is_connected() const { return connected_.load(std::memory_order_acquire); }

private:
    void run_loop();
    bool run_device_session(std::string& dev_name);

    ReadyCb on_ready_;
    DisconnectCb on_disconnect_;
    NcmRxCb on_ncm_rx_;
    MuxRxCb on_mux_rx_;
    TickCb on_tick_;

    std::atomic<bool> stop_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> restart_{false};
    int wake_fd_ = -1;
    std::thread worker_;

    std::mutex mux_tx_mu_;
    std::queue<Bytes> mux_tx_q_;

    // Active NCM TX queue (accessed only on worker_ thread)
    struct PendingEth {
        Bytes frame;
    };
    std::queue<PendingEth> ncm_tx_q_;
    bool in_session_ = false;
};

} // namespace carplay
