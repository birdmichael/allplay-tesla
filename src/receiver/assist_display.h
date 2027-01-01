#pragma once
#include <atomic>
#include <chrono>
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
    std::atomic<bool> stop{false}, visible{false};
    std::atomic<int64_t> last{0};
    std::thread worker;
    static int64_t now() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
public:
    void start() {
        worker=std::thread([this] {
            while (!stop.load()) {
                if (visible.load()) {
                    auto t=now();
                    int status=readAssistLabel();
                    if (visible.load()) last.store(status ? t*4+status : 0);
                }
                for(int i=0;i<5 && !stop.load();++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        });
    }
    int sample(bool show) {
        if (!worker.joinable()) return 0;
        visible.store(show);
        if (!show) { last.store(0); return 0; }
        auto value=last.load();
        return value && now()-value/4<=500 ? int(value%4) : 0;
    }
    ~AssistDisplay() {
        stop.store(true);
        if (worker.joinable()) worker.join();
    }
};
} // namespace allplay
