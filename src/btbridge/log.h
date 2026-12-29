#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace carplay {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

void set_log_level(LogLevel level);
LogLevel get_log_level();

// If stderr is a file: once it is larger than this it becomes <file>.1 (and that <file>.2), and a new one
// is started. The log lies in the car's memory.
void set_log_limit(size_t max_bytes);

void log_msg(LogLevel level, const char* tag, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));

std::string hex_encode(const uint8_t* data, size_t len, size_t max_bytes = 0);
uint64_t now_ms();
uint64_t now_us();
uint64_t now_ns();

#define LOGD(tag, fmt, ...) ::carplay::log_msg(::carplay::LogLevel::Debug, tag, fmt, ##__VA_ARGS__)
#define LOGI(tag, fmt, ...) ::carplay::log_msg(::carplay::LogLevel::Info,  tag, fmt, ##__VA_ARGS__)
#define LOGW(tag, fmt, ...) ::carplay::log_msg(::carplay::LogLevel::Warn,  tag, fmt, ##__VA_ARGS__)
#define LOGE(tag, fmt, ...) ::carplay::log_msg(::carplay::LogLevel::Error, tag, fmt, ##__VA_ARGS__)

} // namespace carplay
