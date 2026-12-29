#include "log.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

namespace carplay {

namespace {
std::atomic<int> g_level{static_cast<int>(LogLevel::Info)};
std::mutex g_log_mu;
size_t g_limit = 0;
uint64_t g_start_ms = 0;

uint64_t mono_ms_raw() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000ULL +
           static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL;
}

void rotate_locked() {
    struct stat st{};
    if (g_limit == 0 || ::fstat(STDERR_FILENO, &st) != 0 || !S_ISREG(st.st_mode) ||
        static_cast<size_t>(st.st_size) <= g_limit) return;
    char path[512];
    const ssize_t n = ::readlink("/proc/self/fd/2", path, sizeof(path) - 1);
    if (n <= 0) return;
    path[n] = 0;
    const std::string file = path;
    if (::access(path, F_OK) != 0) return; // deleted meanwhile
    std::rename((file + ".1").c_str(), (file + ".2").c_str());
    if (std::rename(path, (file + ".1").c_str()) != 0) return;
    const int fd = ::open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    ::dup2(fd, STDERR_FILENO);
    ::close(fd);
}
} // namespace

void set_log_limit(size_t max_bytes) {
    std::lock_guard<std::mutex> lk(g_log_mu);
    g_limit = max_bytes;
}

void set_log_level(LogLevel level) {
    g_level.store(static_cast<int>(level), std::memory_order_relaxed);
}

LogLevel get_log_level() {
    return static_cast<LogLevel>(g_level.load(std::memory_order_relaxed));
}

uint64_t now_ms() { return mono_ms_raw(); }

uint64_t now_us() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
           static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
}

uint64_t now_ns() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

void log_msg(LogLevel level, const char* tag, const char* fmt, ...) {
    if (static_cast<int>(level) < g_level.load(std::memory_order_relaxed)) {
        return;
    }
    const char* lvl = "I";
    switch (level) {
        case LogLevel::Debug: lvl = "D"; break;
        case LogLevel::Info:  lvl = "I"; break;
        case LogLevel::Warn:  lvl = "W"; break;
        case LogLevel::Error: lvl = "E"; break;
    }

    char body[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    std::lock_guard<std::mutex> lk(g_log_mu);
    uint64_t ms = mono_ms_raw();
    if (g_start_ms == 0) g_start_ms = ms;
    double elapsed = static_cast<double>(ms - g_start_ms) / 1000.0;
    // The time of day as in the car's own logs, to lay them side by side.
    struct timespec wall{};
    clock_gettime(CLOCK_REALTIME, &wall);
    struct tm tm{};
    localtime_r(&wall.tv_sec, &tm);
    char day[32];
    std::strftime(day, sizeof(day), "%m-%d_%H:%M:%S", &tm);
    std::fprintf(stderr, "%s.%03ld [%8.3f] %s/%-10s %s\n", day, wall.tv_nsec / 1000000L, elapsed, lvl, tag, body);
    std::fflush(stderr);
    rotate_locked();
}

std::string hex_encode(const uint8_t* data, size_t len, size_t max_bytes) {
    static const char* kHex = "0123456789abcdef";
    size_t n = (max_bytes > 0 && len > max_bytes) ? max_bytes : len;
    std::string out;
    out.reserve(n * 2 + 8);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0f]);
        out.push_back(kHex[data[i] & 0x0f]);
    }
    if (n < len) out += "...";
    return out;
}

} // namespace carplay
