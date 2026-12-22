#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace r2r::core {

/**
 * Single-producer, single-consumer shared-memory ring buffer.
 *
 * TaskScheduler selects SHM only for one producer and one consumer assigned to
 * the same node. Fan-out uses Zenoh. The ring retains earlier frames for readers
 * that attach later and copies each payload into and out of shared memory.
 *
 * Atomic cursors, brief spinning, and shared futex waits coordinate access.
 * Sequence/check/wait prevents missed wakeups; bounded kernel waits recheck
 * conditions even if a peer dies before signaling. request_stop() wakes waiters.
 *
 * Records use [u32 len][payload], aligned to four bytes. A record never crosses
 * the ring boundary; kSkipMarker advances readers to the beginning. The maximum
 * payload is approximately capacity/2 - 4, allowing a wrap marker and one record.
 */
class ShmRingBuffer {
public:
    enum class Role { PRODUCER, CONSUMER };

    /// "R2RS", for identifying whether a section is created by Ben (sweep without deleting the other part by mistake)
    static constexpr uint32_t kMagic = 0x53523252u;
    static constexpr uint32_t kVersion = 2u;
    static constexpr size_t kDefaultCapacity = 4u << 20;  // 4 MiB

    /// /dev/shm file prefix, sweep_stale filtered accordingly
    static constexpr const char* kNamePrefix = "r2r.";

    ShmRingBuffer() = default;
    ~ShmRingBuffer();

    ShmRingBuffer(const ShmRingBuffer&) = delete;
    ShmRingBuffer& operator=(const ShmRingBuffer&) = delete;

    /**
     * Derive a deterministic segment name from a topic.
     *
     * Hash embedded slashes because shm_open permits only a leading slash.
     * The result is r2r.<readable-prefix>.<16-digit-hex-hash>; open() adds the slash.
     */
    static std::string make_name(const std::string& topic);

    /**
     * Create or attach a segment.
     *
     * O_EXCL and init_state elect the initializer. Late peers wait for initialization;
     * a timeout lets the caller fall back to Zenoh. Capacity is rounded up to a power
     * of two, or read from an existing segment. Role selects read/write access and
     * registers the process ID for stale-segment detection. name excludes the slash.
     */
    bool open(const std::string& name, size_t capacity, Role role,
              std::string* error_out = nullptr);

    /// Wake up the read/write that's blocking; callers wait for them to exit before close.
    void request_stop();

    bool is_open() const { return header_ != nullptr; }

    /**
     * Unmap the segment, optionally removing its POSIX name.
     *
     * Unlinking leaves existing mappings usable. Check peer_attached() before removing
     * the name so a late consumer can still attach and read retained data.
     */
    void close(bool unlink_segment);

    /**
     * Return whether the peer has ever attached.
     *
     * A nonzero PID marks a live peer; closed records a peer that exited normally.
     * After attachment, unlinking preserves the peer's existing mapping. Before
     * attachment, keep the name so the peer does not create an empty replacement.
     * Segments with no peer attachment are eventually handled by sweep_stale().
     */
    bool peer_attached() const;

    /**
     * Write one producer message, waiting for space up to timeout_ms.
     *
     * After brief spinning, use shared futex waits. Timeout returns false and
     * increments dropped. A nonpositive timeout drops immediately when full.
     */
    bool write(const void* data, size_t len, int timeout_ms,
               std::string* error_out = nullptr);

    /**
     * Read a message (consumer side)
     *
     * @return reads data back to true; timeout or producer closed and buffer empty back to false
     */
    bool read(std::vector<char>& out, int timeout_ms);

    /// Bytes of buffers not yet read (including headers of records, only for water)
    size_t pending_bytes() const;

    /// Number of messages in the buffer not yet read
    size_t pending_count() const;

    struct Stats {
        size_t capacity = 0;
        size_t pending_bytes = 0;
        uint64_t messages_written = 0;
        uint64_t messages_read = 0;
        uint64_t bytes_written = 0;
        uint64_t bytes_read = 0;
        uint64_t dropped = 0;
        int32_t producer_pid = 0;
        int32_t consumer_pid = 0;
        bool producer_closed = false;
        bool consumer_closed = false;
    };
    Stats stats() const;

    const std::string& name() const { return name_; }
    size_t capacity() const { return capacity_; }

    /**
     * Remove stale R2R segments from /dev/shm.
     *
     * Check the name prefix and magic, then unlink only when both registered PIDs
     * are gone. File age alone cannot distinguish a stale segment from a live idle
     * connection. Return the count and optionally record removed_names.
     */
    static size_t sweep_stale(std::vector<std::string>* removed_names = nullptr);

private:
    struct Header;  // Layout defined as .cpp, not exposed

    /// Waiting for the unification of spatial / data wakes up; pred returns true for real
    template <typename Pred>
    bool wait_backoff(int timeout_ms, bool waiting_for_data, Pred pred) const;
    void notify(bool data_available) const;
    std::atomic<bool> stopped_{false};

    Header* header_ = nullptr;
    unsigned char* data_ = nullptr;  // Data field starting point, after header
    size_t capacity_ = 0;            // 2's Tunnel
    uint64_t mask_ = 0;              // capacity_ - 1
    size_t map_size_ = 0;
    int fd_ = -1;
    std::string name_;
    Role role_ = Role::PRODUCER;
};

}  // namespace r2r::core
