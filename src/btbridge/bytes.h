#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace carplay {

using Bytes = std::vector<uint8_t>;

inline uint16_t read_u16_be(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline uint32_t read_u32_be(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}
inline uint64_t read_u64_be(const uint8_t* p) {
    return (static_cast<uint64_t>(read_u32_be(p)) << 32) | read_u32_be(p + 4);
}
inline uint16_t read_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
inline uint64_t read_u64_le(const uint8_t* p) {
    return static_cast<uint64_t>(read_u32_le(p)) |
           (static_cast<uint64_t>(read_u32_le(p + 4)) << 32);
}

inline void write_u16_be(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xff);
    p[1] = static_cast<uint8_t>(v & 0xff);
}
inline void write_u32_be(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xff);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xff);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xff);
    p[3] = static_cast<uint8_t>(v & 0xff);
}
inline void write_u64_be(uint8_t* p, uint64_t v) {
    write_u32_be(p, static_cast<uint32_t>(v >> 32));
    write_u32_be(p + 4, static_cast<uint32_t>(v & 0xffffffffu));
}
inline void write_u16_le(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xff);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
}
inline void write_u32_le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xff);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xff);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xff);
}
inline void write_u64_le(uint8_t* p, uint64_t v) {
    write_u32_le(p, static_cast<uint32_t>(v & 0xffffffffu));
    write_u32_le(p + 4, static_cast<uint32_t>(v >> 32));
}

inline void append_u16_be(Bytes& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
    out.push_back(static_cast<uint8_t>(v & 0xff));
}
inline void append_u32_be(Bytes& out, uint32_t v) {
    uint8_t b[4]; write_u32_be(b, v);
    out.insert(out.end(), b, b + 4);
}
inline void append_u64_be(Bytes& out, uint64_t v) {
    uint8_t b[8]; write_u64_be(b, v);
    out.insert(out.end(), b, b + 8);
}
inline void append_u16_le(Bytes& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xff));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
}
inline void append_u32_le(Bytes& out, uint32_t v) {
    uint8_t b[4]; write_u32_le(b, v);
    out.insert(out.end(), b, b + 4);
}
inline void append_bytes(Bytes& out, const uint8_t* data, size_t len) {
    if (len > 0) out.insert(out.end(), data, data + len);
}
inline void append_bytes(Bytes& out, const Bytes& src) {
    out.insert(out.end(), src.begin(), src.end());
}
inline void append_str(Bytes& out, const std::string& s) {
    out.insert(out.end(), s.begin(), s.end());
}
inline Bytes str_to_bytes(const std::string& s) {
    return Bytes(s.begin(), s.end());
}
inline std::string bytes_to_str(const Bytes& b) {
    return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

inline Bytes hex_decode(const std::string& hex) {
    Bytes out;
    out.reserve(hex.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    int hi = -1;
    for (char c : hex) {
        int v = nib(c);
        if (v < 0) continue;
        if (hi < 0) hi = v;
        else {
            out.push_back(static_cast<uint8_t>((hi << 4) | v));
            hi = -1;
        }
    }
    return out;
}

inline std::string base64_encode(const uint8_t* data, size_t len) {
    static const char kTbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t n = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) n |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) n |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(n >> 18) & 63]);
        out.push_back(kTbl[(n >> 12) & 63]);
        out.push_back((i + 1 < len) ? kTbl[(n >> 6) & 63] : '=');
        out.push_back((i + 2 < len) ? kTbl[n & 63] : '=');
    }
    return out;
}

inline Bytes base64_decode(const std::string& in) {
    static const int8_t kDec[128] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    };
    Bytes out;
    out.reserve((in.size() * 3) / 4);
    uint32_t val = 0;
    int bits = -8;
    for (unsigned char c : in) {
        if (c == '=') break;
        if (c >= 128 || kDec[c] < 0) continue;
        val = (val << 6) | static_cast<uint32_t>(kDec[c]);
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<uint8_t>((val >> bits) & 0xff));
            bits -= 8;
        }
    }
    return out;
}

} // namespace carplay
