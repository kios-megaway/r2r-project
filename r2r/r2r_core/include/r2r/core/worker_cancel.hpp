#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace r2r::core {

/**
 * Worker cancellation flags in named POSIX shared memory.
 *
 * Daemon initializes atomic slots once. After exec, Workers attach by segment
 * name and slot index without reconstructing those atomics. Primitive loops read
 * the flag while the command pipe is occupied by execution.
 */
class WorkerCancelTable {
public:
    WorkerCancelTable() = default;
    ~WorkerCancelTable();

    WorkerCancelTable(const WorkerCancelTable&) = delete;
    WorkerCancelTable& operator=(const WorkerCancelTable&) = delete;

    /**
     * Creates a shm segment and assigns slot_count slots (daemon side, fork/exec call before).
     * Section name is like /r2r_cancel_<daemon_pid>, removed by shm_name() and forwarded to Worker.
     */
    bool init(size_t slot_count);

    /** Release map and unlink segment */
    void shutdown();

    bool is_initialized() const { return slots_ != nullptr; }
    size_t slot_count() const { return slot_count_; }

    /** The name of the shm segment (Worker for daemon to exec). No init is empty. */
    const std::string& shm_name() const { return shm_name_; }

    /** Place unmarked (main process side) */
    void request_cancel(size_t slot);

    /** Clears the demarker. Every time a new task is called before it is sent, the previous cancellation does not affect the next task */
    void clear(size_t slot);

    bool is_cancelled(size_t slot) const;

    /**
     * Take the raw address of a slot (used in the daemon process). For cross-process, change to the + index attach.
     */
    std::atomic<uint32_t>* slot_ptr(size_t slot) const;

    /** The byte size of the individual slot (set below this when Worker attach). */
    static size_t slot_stride();

private:
    // Align and fill byte by 64 to avoid sharing the same cache line as the adjacent Worker logo
    struct alignas(64) Slot {
        std::atomic<uint32_t> cancelled;
        char padding[64 - sizeof(std::atomic<uint32_t>)];
    };

    Slot* slots_ = nullptr;
    size_t slot_count_ = 0;
    size_t mapped_bytes_ = 0;
    int fd_ = -1;
    std::string shm_name_;
};

// =============================================================================
// Worker subprocess side
// =============================================================================

/**
 * Attach an exec-launched Worker to its initialized cancellation slot.
 *
 * Map the named segment and locate the index without reconstructing atomics.
 * Return whether attachment succeeds.
 */
bool attach_worker_cancel_slot(const std::string& shm_name, size_t slot, size_t slot_count);

/**
 * The log Worker's designing address (the C++ origin path within the daemon process is still available).
 */
void set_worker_cancel_slot(std::atomic<uint32_t>* slot);

/**
 * Ask if this Worker has been requested to be cancelled. Do not set slots consistently to false.
 */
bool worker_is_cancelled();

}  // namespace r2r::core
