#pragma once

#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace r2r::scheduling {
struct Memory {
    double ram_mb = 0, vram_mb = 0;
};

// Reservations cover loading, serving and draining instances. Keeping the source
// reservation until drain completion makes make-before-break overlap explicit.
class CapacityLedger {
public:
    void configure(const std::string& node, Memory limit, Memory external) {
        validate(limit); validate(external);
        std::lock_guard<std::mutex> lock(mutex_);
        if (node.empty()) throw std::invalid_argument("Empty capacity node");
        const auto reserved = used_locked(node);
        if (!fits(limit, external, reserved)) throw std::invalid_argument("Capacity below existing reservations");
        nodes_[node] = {limit, external};
        ++revision_;
    }
    std::optional<uint64_t> reserve(const std::string& id, const std::string& node, Memory memory,
                                    uint64_t expected_revision, const std::string& required_source = {}) {
        validate(memory);
        std::lock_guard<std::mutex> lock(mutex_);
        if (id.empty() || reservations_.count(id) || revision_ != expected_revision ||
            (!required_source.empty() && !reservations_.count(required_source))) return std::nullopt;
        const auto it = nodes_.find(node);
        if (it == nodes_.end()) return std::nullopt;
        auto used = used_locked(node);
        used.ram_mb += memory.ram_mb; used.vram_mb += memory.vram_mb;
        if (!fits(it->second.limit, it->second.external, used)) return std::nullopt;
        reservations_[id] = {node, memory};
        return ++revision_;
    }
    bool release(const std::string& id) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!reservations_.erase(id)) return false;
        ++revision_;
        return true;
    }
    uint64_t revision() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return revision_;
    }
    Memory reserved(const std::string& node) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return used_locked(node);
    }
private:
    static void validate(Memory memory) {
        if (!std::isfinite(memory.ram_mb) || !std::isfinite(memory.vram_mb) ||
            memory.ram_mb < 0 || memory.vram_mb < 0) throw std::invalid_argument("Invalid memory capacity");
    }
    static bool fits(Memory limit, Memory external, Memory reserved) {
        return external.ram_mb + reserved.ram_mb <= limit.ram_mb &&
               external.vram_mb + reserved.vram_mb <= limit.vram_mb;
    }
    Memory used_locked(const std::string& node) const {
        Memory used;
        for (const auto& [id, reservation] : reservations_) if (reservation.node == node) {
            used.ram_mb += reservation.memory.ram_mb;
            used.vram_mb += reservation.memory.vram_mb;
        }
        return used;
    }
    struct Node { Memory limit, external; };
    struct Reservation { std::string node; Memory memory; };
    mutable std::mutex mutex_;
    uint64_t revision_ = 0;
    std::unordered_map<std::string, Node> nodes_;
    std::unordered_map<std::string, Reservation> reservations_;
};
}  // namespace r2r::scheduling
