#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace carplay {
using Bytes = std::vector<uint8_t>;

inline uint64_t now_ms() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
} // namespace carplay

#define LOGI(tag, fmt, ...) std::fprintf(stderr, "[Wired/%s] " fmt "\n", tag, ##__VA_ARGS__)
#define LOGW(tag, fmt, ...) std::fprintf(stderr, "[Wired/%s] WARN: " fmt "\n", tag, ##__VA_ARGS__)
#define LOGE(tag, fmt, ...) std::fprintf(stderr, "[Wired/%s] ERR: " fmt "\n", tag, ##__VA_ARGS__)
#define LOGD(tag, fmt, ...) do { (void)(tag); } while (0)
