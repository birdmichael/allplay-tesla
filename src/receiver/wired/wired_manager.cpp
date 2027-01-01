#include "wired_manager.h"

#include "airplay/info.h"
#include "iap2/wired_link.h"
#include "location.h"
#include "now_playing.h"
#include "lwip_ports.h"
#include "lwip_stack.h"
#include "phone_state.h"
#include "usb/wired_control.h"
#include "usb_host.h"
#include "wired_compat.h"

#include <chrono>
#include <cstdio>
#include <map>
#include <sys/stat.h>
#include <thread>

namespace allplay::wired {

namespace {

constexpr uint16_t kNowPlayingUpdate = 0x5001;
constexpr uint16_t kCallStateUpdate  = 0x4155;

} // namespace

struct WiredManager::Impl {
    core::airplay::ReceiverConfig baseCfg;
    core::airplay::Receiver &wireless;
    std::string pairDir;

    carplay::UsbHost usb;
    carplay::LwipStack lwip;

    std::atomic<bool> stopping{false};
    std::atomic<bool> stackAlive{false};
    std::atomic<bool> sessionStop{false};

    std::mutex muxMu;
    std::shared_ptr<MuxByteStream> muxStream;

    std::mutex rxMu;
    std::shared_ptr<core::airplay::Receiver> activeRx;

    std::thread sessionThread;

    Impl(core::airplay::ReceiverConfig cfg, core::airplay::Receiver &radio, std::string dir)
        : baseCfg(std::move(cfg)), wireless(radio), pairDir(std::move(dir)) {
        if (pairDir.empty()) {
            pairDir = baseCfg.stateDir.empty() ? "/tmp/wired-pair" : baseCfg.stateDir;
        }
    }

    void stopSession() {
        sessionStop.store(true);
        stackAlive.store(false);
        {
            std::lock_guard<std::mutex> lock(muxMu);
            if (muxStream) muxStream->markClosed();
        }
        if (sessionThread.joinable()) sessionThread.join();
        {
            std::lock_guard<std::mutex> lock(rxMu);
            activeRx.reset();
        }
        {
            std::lock_guard<std::mutex> lock(muxMu);
            muxStream.reset();
        }
    }

    void runSession(carplay::UsbDeviceInfo dev, std::shared_ptr<MuxByteStream> stream) {
        LOGI("manager", "starting wired CarPlay session");

        if (!baseCfg.mfiIdentity || dev.serial.empty() || dev.serial.size()>96 ||
            dev.serial.find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos ||
            wireless.sessionActive() || wireless.connecting()) return;
        if (::mkdir(pairDir.c_str(), 0700) && errno!=EEXIST) return;
        std::string err;
        core::usb::WiredControl control(*stream);
        // pair_record appends wired-pair/<serial>. Keep existing phones
        // on their original nested store without moving their records.
        const auto legacy = pairDir + "/wired-pair";
        struct stat st{};
        const bool old = pairDir == baseCfg.stateDir &&
            !lstat((legacy + "/wired-pair/" + dev.serial).c_str(), &st) && S_ISDIR(st.st_mode);
        control.setPairStore(dev.serial, old ? legacy : pairDir);
        if (!control.connect(&err)) {
            LOGE("manager", "WiredControl failed: %s", err.c_str());
            return;
        }
        if (sessionStop.load()) return;

        core::iap2::WiredLink link(*control.service());
        if (!link.negotiate(30000, &err)) {
            LOGE("manager", "iAP2 negotiate failed: %s", err.c_str());
            return;
        }
        if (sessionStop.load()) return;

        core::iap2::WiredConfig wcfg;
        wcfg.name = baseCfg.name;
        wcfg.carPlayUsbInterfaceNumber = int(dev.mux_if);
        wcfg.offerLocation = bool(baseCfg.locationFix);
        wcfg.offerMotion = bool(baseCfg.projectionServices.motion);
        wcfg.offerVehicleStatus = bool(baseCfg.vehicleStatus);
        wcfg.gbConnectors = baseCfg.projectionServices.gbConnectors;
        if (!link.identify(wcfg, &err)) {
            LOGE("manager", "iAP2 identify failed: %s", err.c_str());
            return;
        }
        if (sessionStop.load()) return;

        if (!link.authenticate(baseCfg.mfiIdentity, 30000, &err)) {
            LOGE("manager", "MFi auth failed: %s", err.c_str());
            return;
        }
        if (sessionStop.load()) return;

        if (!wireless.reserveWired(true)) return;
        struct Lease {
            core::airplay::Receiver &radio;
            ~Lease() { radio.reserveWired(false); }
        } lease{wireless};
        link.sendPowerSourceUpdate(wcfg.availableCurrentMilliAmps, true);
        link.sendSubscriptions();
        LOGI("manager", "iAP2 authenticated; starting wired AirPlay receiver on fe80::2");

        LwipNetworkInfo netInfo(dev.ncm_mac);
        auto services = makeLwipPlatformServices(lwip, netInfo, stackAlive);

        core::airplay::ReceiverConfig cfg = baseCfg;
        cfg.ifname = "ncm0";
        cfg.bindAddr = "fe80::2";
        cfg.port = 7000;
        cfg.enableAvahi = false;
        // Wired CarPlay handles iAP2 Location/VehicleStatus/NowPlaying/Calls on WiredLink,
        // not on the AirPlay RTSP event channel.
        cfg.locationFix = {};
        cfg.vehicleStatus = {};
        cfg.projectionServices = {};

        auto rx = std::make_shared<core::airplay::Receiver>();
        if (!rx->start(cfg, std::move(services), &err)) {
            LOGE("manager", "wired Receiver start failed: %s", err.c_str());
            return;
        }
        {
            std::lock_guard<std::mutex> lock(rxMu);
            activeRx = rx;
        }

        core::iap2::WiredCarPlayEndpoint ep;
        ep.ipv6Addresses.push_back("fe80::2");
        ep.airPlayPort = rx->port();
        ep.deviceIdentifier = rx->info().deviceId;
        ep.publicKeyHex = rx->info().pkHex;
        ep.sourceVersion = core::airplay::kSourceVersion;

        NowPlayingDecoder mediaBridge;
        mediaBridge.services = baseCfg.projectionServices;
        mediaBridge.reply = [&](const auto &packet){ link.sendFileTransfer(packet); };
        allplay::LocationReporter location;
        allplay::StatusReporter status;
        allplay::ReportTrace reports;
        allplay::PhoneTracker calls;

        const auto deadline = core::iap2::monoMs() + 18000;
        bool presented = false;
        bool sentStart = false;
        uint64_t lastStartMs = 0;
        int startRetries = 0;
        constexpr uint64_t kStartRetryMs = 3000;
        constexpr int kStartRetryMax = 5;

        while (!sessionStop.load() && stackAlive.load()) {
            if (rx->sessionActive()) presented = true;
            else if (presented || core::iap2::monoMs() >= deadline) break;
            std::vector<core::iap2::WiredLink::Message> msgs;
            if (!link.pump(100, &msgs)) {
                LOGW("manager", "iAP2 link closed");
                break;
            }
            for (const auto& m : msgs) {
                if (m.id == 0x4300 && !sentStart) {
                    std::string serr;
                    if (!link.sendCarPlayStartSession(ep, &serr)) {
                        LOGE("manager", "sendCarPlayStartSession failed: %s", serr.c_str());
                        sessionStop.store(true);
                        break;
                    }
                    sentStart = true;
                    lastStartMs = core::iap2::monoMs();
                    startRetries = 0;
                    LOGI("manager", "sent 0x4301 CarPlayStartSession (fe80::2:%u)",
                         unsigned(ep.airPlayPort));
                } else if (m.id == kNowPlayingUpdate) {
                    mediaBridge.onNowPlaying(m.body);
                } else if (m.id == kCallStateUpdate) {
                    if (baseCfg.projectionServices.phone) {
                        baseCfg.projectionServices.phone(calls.update(m.body));
                    }
                } else if (m.id == allplay::LocationReporter::start ||
                           m.id == allplay::LocationReporter::stop) {
                    if (baseCfg.projectionServices.resetMotion) baseCfg.projectionServices.resetMotion();
                    location.request(m.id, m.body, true);
                    LOGI("iap2", "rx=0x%04x location subscription=%s requested=0x%x",
                         unsigned(m.id), location.subscribed() ? "on" : "off",
                         unsigned(location.requested()));
                } else if (m.id == allplay::StatusReporter::start ||
                           m.id == allplay::StatusReporter::stop) {
                    status.request(m.id, m.body, true);
                    LOGI("iap2", "rx=0x%04x vehicle status subscription=%s requested=0x%x",
                         unsigned(m.id), status.subscribed() ? "on" : "off",
                         unsigned(status.requested()));
                }
            }

            std::vector<uint8_t> ft;
            while (link.nextFileTransfer(&ft)) {
                mediaBridge.onFileTransfer(ft);
            }

            const uint64_t now = core::iap2::monoMs();
            if (sentStart && !rx->sessionActive() && !rx->connecting() &&
                startRetries < kStartRetryMax && now - lastStartMs >= kStartRetryMs) {
                std::string serr;
                if (link.sendCarPlayStartSession(ep, &serr)) {
                    lastStartMs = now;
                    ++startRetries;
                    LOGI("manager", "re-sent 0x4301 CarPlayStartSession (attempt %d/%d)",
                         startRetries, kStartRetryMax);
                }
            }
            if (location.subscribed() && baseCfg.locationFix) {
                using namespace std::chrono;
                const uint64_t utcMs = uint64_t(
                    duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
                const auto lines = location.poll(baseCfg.locationFix, now, utcMs,
                                                 baseCfg.projectionServices.motion);
                if (!lines.empty()) {
                    std::string nmea;
                    for (const auto& line : lines) nmea += line;
                    link.sendLocationNmea(nmea);
                    if (++reports.gpsQueued == 1) {
                        reports.log(now, "wired_first_report", location, status, true);
                    }
                }
            }
            if (status.subscribed() && baseCfg.vehicleStatus) {
                const auto changes = status.poll(baseCfg.vehicleStatus, now);
                if (!changes.empty()) {
                    link.sendVehicleStatus(changes);
                    if (++reports.statusQueued == 1) {
                        reports.log(now, "wired_first_report", location, status, true);
                    }
                }
            }
            if (now >= reports.nextLogMs && (location.subscribed() || status.subscribed())) {
                reports.log(now, "wired_active", location, status, false);
            }
        }

        if (baseCfg.projectionServices.resetMotion) baseCfg.projectionServices.resetMotion();
        if (baseCfg.projectionServices.phone) baseCfg.projectionServices.phone(allplay::PhoneState::None);

        {
            std::lock_guard<std::mutex> lock(rxMu);
            if (activeRx == rx) activeRx.reset();
        }
        // Pump retains the receiver for one iteration only. Drain it before
        // tearing down services backed by this USB session's network info.
        while (rx.use_count() > 1) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        rx->stop();
        rx.reset();
        LOGI("manager", "wired CarPlay session ended");
    }
};

WiredManager::WiredManager(core::airplay::ReceiverConfig baseConfig, core::airplay::Receiver &wireless, std::string pairStateDir)
    : impl_(std::make_unique<Impl>(std::move(baseConfig), wireless, std::move(pairStateDir))) {}

WiredManager::~WiredManager() {
    stop();
}

bool WiredManager::start() {
    impl_->stopping.store(false);
    impl_->usb.eligible = [this] {
        return !impl_->wireless.sessionActive() && !impl_->wireless.connecting();
    };
    impl_->lwip.set_io(
        [this](const uint8_t* frame, size_t len) {
            return impl_->usb.send_ncm_frame(frame, len);
        },
        [this]() { impl_->usb.wake(); });

    impl_->usb.set_callbacks(
        [this](const carplay::UsbDeviceInfo& info) {
            impl_->stopSession();
            if (impl_->stopping.load()) return;
            if (!impl_->lwip.bring_up(info.ncm_mac)) {
                LOGE("manager", "lwIP bring_up failed");
                return;
            }
            auto stream = std::make_shared<MuxByteStream>(
                [this](const uint8_t* data, size_t len) {
                    return impl_->usb.send_mux_packet(data, len);
                });
            {
                std::lock_guard<std::mutex> lock(impl_->muxMu);
                impl_->muxStream = stream;
            }
            impl_->sessionStop.store(false);
            impl_->stackAlive.store(true);
            impl_->sessionThread = std::thread([this, info, stream]() {
                impl_->runSession(info, stream);
                // Release claimed interfaces on early failure as well as teardown.
                impl_->usb.request_restart();
            });
        },
        [this](const std::string& reason) {
            LOGI("manager", "USB disconnected: %s", reason.c_str());
            impl_->stopSession();
            impl_->lwip.bring_down();
        },
        [this](const uint8_t* frame, size_t len) {
            impl_->lwip.input_ethernet(frame, len);
        },
        [this](const uint8_t* data, size_t len) {
            std::shared_ptr<MuxByteStream> s;
            {
                std::lock_guard<std::mutex> lock(impl_->muxMu);
                s = impl_->muxStream;
            }
            if (s) s->pushRx(data, len);
        },
        [this]() {
            impl_->lwip.poll();
        });

    LOGI("manager", "USB wired CarPlay watcher started (userspace NCM + lwIP)");
    return impl_->usb.start();
}

void WiredManager::cancel() {
    impl_->sessionStop.store(true);
}

void WiredManager::stop() {
    if (!impl_) return;
    impl_->stopping.store(true);
    impl_->usb.stop();
    impl_->stopSession();
}

std::shared_ptr<core::airplay::Receiver> WiredManager::activeReceiver() const {
    std::shared_ptr<core::airplay::Receiver> rx;
    {
        std::lock_guard<std::mutex> lock(impl_->rxMu);
        rx = impl_->activeRx;
    }
    return rx;
}

bool WiredManager::isConnected() const {
    return impl_ && impl_->usb.is_connected();
}

} // namespace allplay::wired
