#include "r2r/core/worker_cancel.hpp"

#include <spdlog/spdlog.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <new>

namespace r2r::core {

WorkerCancelTable::~WorkerCancelTable() { shutdown(); }

size_t WorkerCancelTable::slot_stride() { return sizeof(Slot); }

bool WorkerCancelTable::init(size_t slot_count) {
    if (slots_) return true;  // Wait.
    if (slot_count == 0) return false;

    size_t bytes = sizeof(Slot) * slot_count;

    // shm: Created by daemon, Worker by exec is known as attach (anonymous map does not exist without exec).
    // Division name belt daemon pid to avoid collapsing multiple daemon names. O_CREAT without O_EXCL: Allow daemon
    // Restart with the same name segment (which will reset the init slots below).
    shm_name_ = "/r2r_cancel_" + std::to_string(::getpid());
    // First, unlink, get rid of the possible old section and make sure it's clean.
    ::shm_unlink(shm_name_.c_str());

    fd_ = ::shm_open(shm_name_.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd_ < 0) {
        spdlog::error("[CancelTable] shm_open('{}') 失败: {}", shm_name_, std::strerror(errno));
        shm_name_.clear();
        return false;
    }
    if (::ftruncate(fd_, static_cast<off_t>(bytes)) != 0) {
        spdlog::error("[CancelTable] ftruncate 失败: {}", std::strerror(errno));
        ::close(fd_); fd_ = -1;
        ::shm_unlink(shm_name_.c_str()); shm_name_.clear();
        return false;
    }

    void* addr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (addr == MAP_FAILED) {
        spdlog::error("[CancelTable] mmap 失败: {}", std::strerror(errno));
        ::close(fd_); fd_ = -1;
        ::shm_unlink(shm_name_.c_str()); shm_name_.clear();
        return false;
    }

    // Atom objects need to be constructed locally before they can be used legally (constructed once on the side of daemon and only map unconstructed on the side of Worker)
    Slot* slots = static_cast<Slot*>(addr);
    for (size_t i = 0; i < slot_count; ++i) {
        new (&slots[i]) Slot();
        slots[i].cancelled.store(0, std::memory_order_relaxed);
    }

    slots_ = slots;
    slot_count_ = slot_count;
    mapped_bytes_ = bytes;

    spdlog::info("[CancelTable] 已分配 {} 个取消槽位（具名 shm '{}', {} 字节）",
                 slot_count, shm_name_, bytes);
    return true;
}

void WorkerCancelTable::shutdown() {
    if (!slots_) return;
    ::munmap(slots_, mapped_bytes_);
    slots_ = nullptr;
    slot_count_ = 0;
    mapped_bytes_ = 0;
    if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    if (!shm_name_.empty()) { ::shm_unlink(shm_name_.c_str()); shm_name_.clear(); }
}

void WorkerCancelTable::request_cancel(size_t slot) {
    if (!slots_ || slot >= slot_count_) return;
    // release: Make sure the state changes are visible to the reader
    slots_[slot].cancelled.store(1, std::memory_order_release);
    spdlog::debug("[CancelTable] 已请求取消槽位 {}", slot);
}

void WorkerCancelTable::clear(size_t slot) {
    if (!slots_ || slot >= slot_count_) return;
    slots_[slot].cancelled.store(0, std::memory_order_release);
}

bool WorkerCancelTable::is_cancelled(size_t slot) const {
    if (!slots_ || slot >= slot_count_) return false;
    return slots_[slot].cancelled.load(std::memory_order_acquire) != 0;
}

std::atomic<uint32_t>* WorkerCancelTable::slot_ptr(size_t slot) const {
    if (!slots_ || slot >= slot_count_) return nullptr;
    return &slots_[slot].cancelled;
}

// =============================================================================
// Worker subprocess side
// =============================================================================

namespace {
// Points to the slot of the shared memory of the Worker. Each Worker process has only one current task.
// So use the process level global variable.
std::atomic<uint32_t>* g_worker_slot = nullptr;
}  // namespace

bool attach_worker_cancel_slot(const std::string& shm_name, size_t slot, size_t slot_count) {
    if (shm_name.empty() || slot >= slot_count) {
        spdlog::error("[CancelTable] attach 参数非法: name='{}' slot={} count={}",
                      shm_name, slot, slot_count);
        return false;
    }
    int fd = ::shm_open(shm_name.c_str(), O_RDWR, 0600);
    if (fd < 0) {
        spdlog::error("[CancelTable] Worker attach shm_open('{}') 失败: {}",
                      shm_name, std::strerror(errno));
        return false;
    }
    size_t bytes = WorkerCancelTable::slot_stride() * slot_count;
    void* addr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);  // fd disabled after mapping is created
    if (addr == MAP_FAILED) {
        spdlog::error("[CancelTable] Worker mmap 失败: {}", std::strerror(errno));
        return false;
    }
    // daemon pre-forms the atomic object, which is located below the label only by stride and is not reconstructed.
    char* base = static_cast<char*>(addr);
    g_worker_slot = reinterpret_cast<std::atomic<uint32_t>*>(
        base + slot * WorkerCancelTable::slot_stride());
    spdlog::info("[CancelTable] Worker 已 attach 具名取消段 '{}' 槽位 {}", shm_name, slot);
    return true;
}

void set_worker_cancel_slot(std::atomic<uint32_t>* slot) { g_worker_slot = slot; }

bool worker_is_cancelled() {
    if (!g_worker_slot) return false;
    return g_worker_slot->load(std::memory_order_acquire) != 0;
}

}  // namespace r2r::core
