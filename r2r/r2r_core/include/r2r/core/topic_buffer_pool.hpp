#pragma once
#include <array>
#include <cstdint>
#include <cstddef>
#include <utility>
#include <memory>
#include <mutex>
#include <vector>

namespace r2r::core {
// Only idle buffers count toward the cache. Each active frame owns its bytes.
class TopicBufferPool {
    std::mutex mutex_;
    std::array<std::vector<uint8_t>, 2> slots_;
public:
    static constexpr size_t min_bytes = 8 * 1024;
    static constexpr size_t max_bytes = 2 * 1024 * 1024;
    static bool eligible(size_t size) { return size >= min_bytes && size < max_bytes; }
    std::vector<uint8_t> take() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& slot : slots_) if (slot.capacity()) {
            std::vector<uint8_t> bytes;
            bytes.swap(slot);
            return bytes;
        }
        return {};
    }
    void recycle(std::vector<uint8_t> bytes) noexcept {
        if (!bytes.capacity() || bytes.capacity() > max_bytes) return;
        bytes.clear();
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& slot : slots_) if (!slot.capacity()) {
                slot = std::move(bytes);
                return;
            }
        } catch (...) {}
    }
    static std::shared_ptr<TopicBufferPool> shared() {
        static const auto pool = std::make_shared<TopicBufferPool>();
        return pool;
    }
};
struct TopicFrame {
    std::vector<uint8_t> bytes;
    std::shared_ptr<TopicBufferPool> pool;
    TopicFrame(std::vector<uint8_t> value, std::shared_ptr<TopicBufferPool> owner = {})
        : bytes(std::move(value)), pool(std::move(owner)) {}
    TopicFrame(const TopicFrame&) = delete;
    TopicFrame(TopicFrame&&) = default;
    ~TopicFrame() { if (pool) pool->recycle(std::move(bytes)); }
};
} // namespace r2r::core
