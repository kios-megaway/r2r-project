#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace r2r::core {
inline uint64_t capture_u64(std::string_view data, size_t offset) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= uint64_t(uint8_t(data[offset + i])) << (8 * i);
    return value;
}
inline void capture_append_u64(std::string& out, uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) out.push_back(char(value >> (8 * i)));
}
struct CaptureFrame {
    std::string_view payload;
    uint64_t original_size = 0, mirror_sequence = 0, producer_unix_ns = 0;
    bool enveloped = false;
};
inline CaptureFrame decode_capture(std::string_view data, bool mirror) {
    CaptureFrame frame{data, data.size(), 0, 0, false};
    if (mirror && data.size() >= 32 && data.substr(0, 8) == std::string_view("R2RC\1\0\0\0", 8)) {
        frame = {data.substr(32), capture_u64(data, 8), capture_u64(data, 16), capture_u64(data, 24), true};
    }
    return frame;
}
}
