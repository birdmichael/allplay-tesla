#pragma once

#include "airplay/server.h"

#include <memory>
#include <string>

namespace allplay::wired {

// Runs userspace USB + NCM + lwIP wired CarPlay alongside the wireless receiver.
// When an iPhone is plugged into a data USB port (e.g. Tesla glovebox USB-A),
// it brings up a wired AirPlay Receiver sharing the same video/audio/input sinks.
class WiredManager {
public:
    explicit WiredManager(core::airplay::ReceiverConfig baseConfig, core::airplay::Receiver &wireless,
                          std::string pairStateDir = {});
    ~WiredManager();

    WiredManager(const WiredManager&) = delete;
    WiredManager& operator=(const WiredManager&) = delete;

    bool start();
    void cancel();
    void stop();

    // Hold for one pump iteration while the wired session owns the output.
    std::shared_ptr<core::airplay::Receiver> activeReceiver() const;

    // True while an iPhone is connected on USB for wired CarPlay.
    bool isConnected() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace allplay::wired
