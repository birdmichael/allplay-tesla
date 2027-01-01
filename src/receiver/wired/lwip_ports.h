#pragma once

#include "lwip_stack.h"
#include "port/network.h"
#include "port/platform.h"
#include "port/stream.h"
#include "port/tcp.h"
#include "port/udp.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace allplay::wired {

// Bridges UsbHost's async USBMUX bulk callbacks to core::IByteStream.
class MuxByteStream final : public core::IByteStream {
public:
    using TxFn = std::function<bool(const uint8_t* data, size_t len)>;

    explicit MuxByteStream(TxFn tx) : tx_(std::move(tx)) {}

    void pushRx(const uint8_t* data, size_t len);
    void markClosed();

    int read(uint8_t* buf, size_t n, int timeoutMs) override;
    bool writeAll(const uint8_t* buf, size_t n) override;
    void close() override;

private:
    TxFn tx_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<uint8_t> rx_;
    bool closed_ = false;
};

// Minimal INetworkInfo backed by the userspace NCM link (fe80::2).
class LwipNetworkInfo final : public core::INetworkInfo {
public:
    explicit LwipNetworkInfo(const std::array<uint8_t, 6>& mac) : mac_(mac) {}

    std::string pickInterfaceIPv4(std::string* ifnameOut) override {
        if (ifnameOut) *ifnameOut = "ncm0";
        return {};
    }
    std::string interfaceIPv4(const std::string&) override { return {}; }
    bool interfaceMAC(const std::string&, uint8_t mac[6]) override {
        for (int i = 0; i < 6; ++i) mac[i] = mac_[i];
        return true;
    }
    std::vector<std::string> interfaceIPv6LinkLocal(const std::string&) override {
        return {"fe80::2"};
    }

private:
    std::array<uint8_t, 6> mac_;
};

// Creates a PlatformServices bundle whose TCP/UDP factories run over LwipStack.
// Both stack and netInfo must outlive the returned PlatformServices and any
// sockets created from it.
core::PlatformServices makeLwipPlatformServices(carplay::LwipStack& stack,
                                                LwipNetworkInfo& netInfo,
                                                const std::atomic<bool>& stackAlive);

} // namespace allplay::wired
