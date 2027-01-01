#pragma once

#include "cover_store.h"
#include "media_card.h"
#include "media_panel_compat.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace allplay::media_panel {

// Connects MediaCard to the car: a WebSocket client of ChromiumAdapter (ws://127.0.0.1:9001) and
// the HTTP server QtCar loads the covers from. Decides nothing itself.
class MediaPanelBridge {
public:
    using MediaKeyCb = std::function<void(core::MediaKey)>;

    // Intel MCU2 runs audiod on 127.0.0.1:18466. Never publish that as a cover URL.
    explicit MediaPanelBridge(uint16_t cover_http_port = 18777, uint16_t adapter_ws_port = 9001);
    ~MediaPanelBridge();

    void set_callback(MediaKeyCb on_key); // before the first phone session
    void set_enabled(bool enable);
    bool start();
    void stop();

    void update_now_playing(const ::allplay::NowPlayingInfo& info);
    void update_artwork(const Bytes& jpeg);
    void on_media_audio_started();
    void clear();

private:
    void http_loop(int listener);
    void serve_cover(int fd);
    void ws_loop();
    int ws_connect(Bytes& early_data);
    void ws_run(int fd, Bytes rx);
    bool ws_receive(int fd, Bytes& rx); // false = the connection is over
    void wake();
    void pause_for(int ms);

    const uint16_t http_port_;
    const uint16_t ws_port_;
    MediaKeyCb on_key_;
    CoverStore covers_;

    std::mutex mu_;
    MediaCard card_;

    std::atomic<bool> stop_{false};
    int wake_fd_ = -1;
    std::thread http_thread_;
    std::thread ws_thread_;
};

} // namespace allplay::media_panel
