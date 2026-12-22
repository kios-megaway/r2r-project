#include "r2r/core/shm_signal_queue.hpp"
#include <spdlog/spdlog.h>
#include <thread>

namespace r2r::core {

std::string ShmSignalQueue::make_shm_name(const std::string& session_id) {
    return "/r2r_signal_" + session_id;
}

ShmSignalQueue* ShmSignalQueue::open(const std::string& session_id,
                                      size_t capacity,
                                      bool create) {
    auto* queue = new ShmSignalQueue();
    if (!queue->init(session_id, capacity, create)) {
        delete queue;
        return nullptr;
    }
    return queue;
}

bool ShmSignalQueue::init(const std::string& session_id, size_t capacity, bool create) {
    shm_name_ = make_shm_name(session_id);

    // Calculate shared memory size
    shm_size_ = sizeof(QueueHeader) + capacity * sizeof(SignalEntry);

    if (create) {
        // Create shared memory session
        shm_fd_ = shm_open(shm_name_.c_str(), O_CREAT | O_RDWR, 0666);
        if (shm_fd_ == -1) {
            spdlog::error("[ShmSignalQueue] Failed to create shm '{}': {}", shm_name_, strerror(errno));
            return false;
        }

        // Set Size
        if (ftruncate(shm_fd_, shm_size_) == -1) {
            spdlog::error("[ShmSignalQueue] Failed to set shm size: {}", strerror(errno));
            ::close(shm_fd_);
            shm_unlink(shm_name_.c_str());
            return false;
        }

        is_creator_ = true;
    } else {
        // Open the existing shared memory session
        shm_fd_ = shm_open(shm_name_.c_str(), O_RDWR, 0666);
        if (shm_fd_ == -1) {
            spdlog::error("[ShmSignalQueue] Failed to open shm '{}': {}", shm_name_, strerror(errno));
            return false;
        }
    }

    // Map to Process Address Space
    shm_addr_ = mmap(nullptr, shm_size_, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd_, 0);
    if (shm_addr_ == MAP_FAILED) {
        spdlog::error("[ShmSignalQueue] Failed to mmap: {}", strerror(errno));
        ::close(shm_fd_);
        if (is_creator_) {
            shm_unlink(shm_name_.c_str());
        }
        return false;
    }

    header_ = static_cast<QueueHeader*>(shm_addr_);
    entries_ = reinterpret_cast<SignalEntry*>(static_cast<char*>(shm_addr_) + sizeof(QueueHeader));

    if (create) {
        // Initialised Head
        header_->write_index.store(0, std::memory_order_relaxed);
        header_->read_index.store(0, std::memory_order_relaxed);
        header_->capacity = capacity;
        header_->entry_size = sizeof(SignalEntry);
        strncpy(header_->session_id, session_id.c_str(), sizeof(header_->session_id) - 1);
        header_->session_id[sizeof(header_->session_id) - 1] = '\0';

        // Initialize all entries
        for (size_t i = 0; i < capacity; i++) {
            entries_[i].valid.store(false, std::memory_order_relaxed);
        }

        spdlog::info("[ShmSignalQueue] Created queue '{}' with capacity {}", shm_name_, capacity);
    } else {
        spdlog::info("[ShmSignalQueue] Opened existing queue '{}'", shm_name_);
    }

    return true;
}

void ShmSignalQueue::close(bool unlink) {
    if (shm_addr_ != nullptr && shm_addr_ != MAP_FAILED) {
        munmap(shm_addr_, shm_size_);
        shm_addr_ = nullptr;
    }

    if (shm_fd_ != -1) {
        ::close(shm_fd_);
        shm_fd_ = -1;
    }

    if (unlink && is_creator_) {
        shm_unlink(shm_name_.c_str());
        spdlog::info("[ShmSignalQueue] Unlinked shm '{}'", shm_name_);
    }
}

bool ShmSignalQueue::emit(const std::string& signal_name, const char* data, size_t data_len) {
    if (signal_name.size() >= 256) {
        spdlog::error("[ShmSignalQueue] Signal name too long: {}", signal_name.size());
        return false;
    }

    if (data_len > MAX_SIGNAL_SIZE - 256 - 16) {
        spdlog::error("[ShmSignalQueue] Signal data too large: {}", data_len);
        return false;
    }

    // Retrieving writing position
    uint64_t write_idx = header_->write_index.fetch_add(1, std::memory_order_acq_rel);
    size_t slot = write_idx % header_->capacity;

    SignalEntry* entry = &entries_[slot];

    // Waiting for slot available (if occupied)
    int spin_count = 0;
    while (entry->valid.load(std::memory_order_acquire)) {
        if (++spin_count > 10000) {
            spdlog::warn("[ShmSignalQueue] Slot {} still occupied, dropping signal '{}'", slot, signal_name);
            return false;
        }
        std::this_thread::yield();
    }

    // Writing Signal Data
    entry->timestamp_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();

    entry->signal_name_len = signal_name.size();
    entry->data_len = data_len;

    memcpy(entry->signal_name, signal_name.data(), signal_name.size());
    entry->signal_name[signal_name.size()] = '\0';

    if (data && data_len > 0) {
        memcpy(entry->data, data, data_len);
    }

    // Mark as Valid
    entry->valid.store(true, std::memory_order_release);

    spdlog::debug("[ShmSignalQueue] Emitted signal '{}' to slot {}, {} bytes", signal_name, slot, data_len);
    return true;
}

bool ShmSignalQueue::wait(const std::string& signal_name, int timeout_ms, std::string* out_data) {
    auto start_time = std::chrono::steady_clock::now();
    auto deadline = (timeout_ms < 0)
        ? std::chrono::steady_clock::time_point::max()
        : start_time + std::chrono::milliseconds(timeout_ms);

    uint64_t last_checked = header_->read_index.load(std::memory_order_acquire);

    while (true) {
        uint64_t write_idx = header_->write_index.load(std::memory_order_acquire);

        // Scan all possible new signals.
        for (uint64_t idx = last_checked; idx < write_idx; idx++) {
            size_t slot = idx % header_->capacity;
            SignalEntry* entry = &entries_[slot];

            // Check if it works.
            if (!entry->valid.load(std::memory_order_acquire)) {
                continue;
            }

            // Check if the signal name matches
            std::string entry_signal_name(entry->signal_name, entry->signal_name_len);
            if (entry_signal_name == signal_name) {
                // Find a match. Read the data.
                if (out_data) {
                    out_data->assign(entry->data, entry->data_len);
                }

                // Mark as consumed (note: do not delete, other consumers are allowed to read)
                // Set up valid = false here if you need a single consumer syntax

                spdlog::debug("[ShmSignalQueue] Found signal '{}' at slot {}", signal_name, slot);
                return true;
            }
        }

        last_checked = write_idx;

        // Check timeout
        if (std::chrono::steady_clock::now() >= deadline) {
            spdlog::debug("[ShmSignalQueue] Timeout waiting for signal '{}'", signal_name);
            return false;
        }

        // Short hibernation to avoid waiting.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

ShmSignalQueue::Stats ShmSignalQueue::get_stats() const {
    Stats stats;
    stats.total_emitted = header_->write_index.load(std::memory_order_relaxed);
    stats.total_consumed = header_->read_index.load(std::memory_order_relaxed);
    stats.queue_size = stats.total_emitted - stats.total_consumed;
    stats.dropped = 0;  // TODO: Accomplish discard count
    return stats;
}

} // namespace r2r::core
