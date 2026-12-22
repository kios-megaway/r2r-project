#pragma once

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>

namespace r2r::core {

/**
 * Share memory-based signal queue
 *
 * Use to transmit signals between multiple Worker processes at the same node to avoid Zenoh network costs.
 *
 * Design elements:
 * - Multi-producer, multi-consumer safety (based on atomic operations and ring buffers)
 * - Every session independent shared memory section
 * - signals are stored in FIFO order
 * - Supports signal name matching and overtime waiting
 * - Automatically clears expired signals (optional)
 */
class ShmSignalQueue {
public:
    // Maximum size of individual signal (including signal name and data)
    static constexpr size_t MAX_SIGNAL_SIZE = 4096;

    // Default queue capacity (number of messages that can be stored)
    static constexpr size_t DEFAULT_CAPACITY = 256;

    // Structure of a single signal entry
    struct SignalEntry {
        uint64_t timestamp_us;           // Time stamp (microseconds)
        uint32_t signal_name_len;        // Length of signal name
        uint32_t data_len;               // Data Length
        char signal_name[256];           // Signal Name
        char data[MAX_SIGNAL_SIZE - 256 - 16];  // Data content
        std::atomic<bool> valid;         // Effectiveness (for concurrent control)
    };

    // Shared Memory Head
    struct QueueHeader {
        std::atomic<uint64_t> write_index;   // Writing Index
        std::atomic<uint64_t> read_index;    // Read Index (oldest unread signal)
        uint32_t capacity;                   // Queue Capacity
        uint32_t entry_size;                 // Size of each entry
        char session_id[64];                 // Session ID
    };

    /**
     * Create or open a shared memory Queue
     * @param session_idsession ID (for naming shared memory)
     * @param capacity queue (number of signals)
     * Whether @param create creates (true) or opens only existing (false)
     */
    static ShmSignalQueue* open(const std::string& session_id,
                                 size_t capacity = DEFAULT_CAPACITY,
                                 bool create = true);

    /**
     * Close and optionally remove shared memory slots
     * @param unlink Delete shared memory
     */
    void close(bool unlink = false);
    static void release(ShmSignalQueue* queue) { if (queue) { queue->close(false); delete queue; } }

    /**
     * Send a signal to the queue
     * @param signal_name signal name
     * @param data signal data
     * @param data_len Data Length
     * @return Success
     */
    bool emit(const std::string& signal_name, const char* data, size_t data_len);

    /**
     * Wait and receive a matching signal
     * @param signal_name to wait for the signal name
     * @param timeout_ms timeout (ms), -1 means unlimited waiting
     * @param out_data output: data received
     * @return successfully received the signal
     */
    bool wait(const std::string& signal_name, int timeout_ms, std::string* out_data);

    /**
     * Get Queue Statistics
     */
    struct Stats {
        uint64_t total_emitted;
        uint64_t total_consumed;
        uint64_t queue_size;
        uint64_t dropped;
    };
    Stats get_stats() const;

    /**
     * Generate shared memory segment names
     */
    static std::string make_shm_name(const std::string& session_id);

private:
    ShmSignalQueue() = default;
    ~ShmSignalQueue() = default;

    bool init(const std::string& session_id, size_t capacity, bool create);

    QueueHeader* header_ = nullptr;
    SignalEntry* entries_ = nullptr;
    void* shm_addr_ = nullptr;
    size_t shm_size_ = 0;
    int shm_fd_ = -1;
    std::string shm_name_;
    bool is_creator_ = false;
};

} // namespace r2r::core
