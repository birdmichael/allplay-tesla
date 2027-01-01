#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string_view>
#include <thread>

namespace allplay {
// Only report exact state names. Numeric values and unknown / fault states
// vary across firmwares and must never be guessed.
inline int assistLabel(std::string_view steering, std::string_view cruise) {
    if (steering=="Active" || steering=="AutopilotActive") return 1;
    if (steering!="Available" && steering!="AutopilotAvailable" && steering!="Unavailable") return 0;
    if (cruise=="Enabled" || cruise=="Active" || cruise=="Hold") return 2;
    return 0;
}

int readAssistLabel();

class AssistDisplay {
    int (*reader)() = readAssistLabel;
    std::mutex mu;
    std::condition_variable cv;
    bool stop{false};
    bool enabled{false};
    bool visible{false};
    std::atomic<int64_t> last{0};
    std::thread worker;
    static int64_t now() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void ensureStartedLocked() {
        if (worker.joinable()) return;
        worker = std::thread([this] {
            std::unique_lock<std::mutex> lock(mu);
            while (!stop) {
                cv.wait(lock, [this] { return stop || (enabled && visible); });
                if (stop) break;
                auto fn = reader;
                lock.unlock();
                const auto t = now();
                const int status = fn ? fn() : 0;
                lock.lock();
                if (enabled && visible) last.store(status ? t * 4 + status : 0);
                else last.store(0);
                if (stop) break;
                if (enabled && visible)
                    cv.wait_for(lock, std::chrono::milliseconds(250),
                                [this] { return stop || !enabled || !visible; });
            }
        });
    }
public:
    explicit AssistDisplay(int (*fn)() = readAssistLabel) : reader(fn) {}
    void start() { setEnabled(true); }
    void setEnabled(bool on) {
        {
            std::lock_guard<std::mutex> lock(mu);
            enabled = on;
            if (!on) {
                visible = false;
                last.store(0);
            } else {
                ensureStartedLocked();
            }
        }
        cv.notify_all();
    }
    bool isEnabled() {
        std::lock_guard<std::mutex> lock(mu);
        return enabled;
    }
    int sample(bool show) {
        bool wake = false;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!enabled) {
                last.store(0);
                return 0;
            }
            if (visible != show) {
                visible = show;
                if (!show) last.store(0);
                wake = true;
            }
        }
        if (wake) cv.notify_all();
        if (!show) return 0;
        const auto value = last.load();
        return value && now() - value / 4 <= 500 ? int(value % 4) : 0;
    }
    ~AssistDisplay() {
        {
            std::lock_guard<std::mutex> lock(mu);
            stop = true;
        }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }
};
} // namespace allplay
