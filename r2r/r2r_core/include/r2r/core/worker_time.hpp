#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace r2r::core {

/**
 * Shared memory channels for group time deviations: daemon writes, Worker reads the latest offset from the atomic load.
 * TimeManager initialises the name segment before the process pool starts, and Worker supplements it by paragraph after exec.
 */
class WorkerTimeChannel {
public:
    static WorkerTimeChannel& instance();

    /** Creates a section called shm. You must call before fork/exec. */
    bool init();

    void shutdown();

    bool is_initialized() const { return slot_ != nullptr; }

    /** The name of the shm segment (Worker for daemon to exec). No init is empty. */
    const std::string& shm_name() const { return shm_name_; }

    /** Publish the latest time deviation (daemon side, call every offset change) */
    void publish(int64_t offset_us);

    /** Take a raw address (used in the daemon process). Return to nullptr if not initialized. */
    std::atomic<int64_t>* slot() const { return slot_; }

private:
    WorkerTimeChannel() = default;
    ~WorkerTimeChannel();

    WorkerTimeChannel(const WorkerTimeChannel&) = delete;
    WorkerTimeChannel& operator=(const WorkerTimeChannel&) = delete;

    std::atomic<int64_t>* slot_ = nullptr;
    size_t mapped_bytes_ = 0;
    int fd_ = -1;
    std::string shm_name_;
};

/**
 * exec 's Worker is named attach Time Offset (single slot, global). Successfully returns true.
 * The segment is daemon's pre-init (atom objects are constructed in situ), which is mapd and not re-structured.
 */
bool attach_worker_time_slot(const std::string& shm_name);

/** Log book Worker time offset slot (the path within the daemon process is still available) */
void set_worker_time_slot(std::atomic<int64_t>* slot);

/**
 * Current Time Offset (microseconds). Return to 0 when no slot is attached.
 * At this point, worker_time_us() is degraded to uncorrected system clocks - consistent with pre-modification behaviour.
 */
int64_t worker_time_offset_us();

/** Current time after correction (microseconds, Unix epoch) = System clock + offset */
int64_t worker_time_us();

/** Whether a shared slot is attached. For Python side distinction "Zero" and "Mechanical Not Available" */
bool worker_time_available();

}  // namespace r2r::core
