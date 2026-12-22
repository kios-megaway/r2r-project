#include "r2r/core/worker_time.hpp"

#include <spdlog/spdlog.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <new>

namespace r2r::core {

// =============================================================================
// daemon side: Share map holders
// =============================================================================

WorkerTimeChannel& WorkerTimeChannel::instance() {
    static WorkerTimeChannel inst;
    return inst;
}

WorkerTimeChannel::~WorkerTimeChannel() { shutdown(); }

bool WorkerTimeChannel::init() {
    if (slot_) return true;  // Wait.

    // shm: Created by daemon, Worker by exec is known as attach (anonymous map does not exist without exec).
    // The same set of mechanisms (see worker_cancel.cpp) as the de-marked logo, only one global slot is required here.
    size_t bytes = sizeof(std::atomic<int64_t>);
    shm_name_ = "/r2r_time_" + std::to_string(::getpid());
    ::shm_unlink(shm_name_.c_str());  // Clear out the possible old section.

    fd_ = ::shm_open(shm_name_.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd_ < 0) {
        spdlog::error("[WorkerTime] shm_open('{}') 失败: {}", shm_name_, std::strerror(errno));
        shm_name_.clear();
        return false;
    }
    if (::ftruncate(fd_, static_cast<off_t>(bytes)) != 0) {
        spdlog::error("[WorkerTime] ftruncate 失败: {}", std::strerror(errno));
        ::close(fd_); fd_ = -1;
        ::shm_unlink(shm_name_.c_str()); shm_name_.clear();
        return false;
    }

    void* addr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (addr == MAP_FAILED) {
        spdlog::error("[WorkerTime] mmap 失败: {}", std::strerror(errno));
        ::close(fd_); fd_ = -1;
        ::shm_unlink(shm_name_.c_str()); shm_name_.clear();
        return false;
    }

    // Atom objects need to be constructed locally before they can be used legally (constructed once on the side of daemon and only map unconstructed on the side of Worker)
    auto* slot = static_cast<std::atomic<int64_t>*>(addr);
    new (slot) std::atomic<int64_t>();
    slot->store(0, std::memory_order_relaxed);

    slot_ = slot;
    mapped_bytes_ = bytes;
    spdlog::debug("[WorkerTime] 时间偏移共享通道已建立（具名 shm '{}'）", shm_name_);
    return true;
}

void WorkerTimeChannel::shutdown() {
    if (!slot_) return;
    ::munmap(slot_, mapped_bytes_);
    slot_ = nullptr;
    mapped_bytes_ = 0;
    if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    if (!shm_name_.empty()) { ::shm_unlink(shm_name_.c_str()); shm_name_.clear(); }
}

void WorkerTimeChannel::publish(int64_t offset_us) {
    if (!slot_) return;
    // Release: Ensure that state changes before release are visible to the reader
    slot_->store(offset_us, std::memory_order_release);
}

// =============================================================================
// Worker subprocess side
// =============================================================================

namespace {
// Points to time deviation in shared memory. All Worker share the same slot --
// Unlike the cancellation mark, time deviations are from **-wide **, not by Worker:
// There's only one group time, one copy for every Worker. It's pointless.
// "Sync occurs after certain Worker distributions" and there are inconsistencies.
std::atomic<int64_t>* g_time_slot = nullptr;
}  // namespace

bool attach_worker_time_slot(const std::string& shm_name) {
    if (shm_name.empty()) return false;
    int fd = ::shm_open(shm_name.c_str(), O_RDWR, 0600);
    if (fd < 0) {
        spdlog::warn("[WorkerTime] Worker attach shm_open('{}') 失败: {}",
                     shm_name, std::strerror(errno));
        return false;
    }
    size_t bytes = sizeof(std::atomic<int64_t>);
    void* addr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (addr == MAP_FAILED) {
        spdlog::warn("[WorkerTime] Worker mmap 失败: {}", std::strerror(errno));
        return false;
    }
    // daemon pre-forms the atomic object, which is only mapd and not re-constructed.
    g_time_slot = static_cast<std::atomic<int64_t>*>(addr);
    spdlog::info("[WorkerTime] Worker 已 attach 具名时间段 '{}'", shm_name);
    return true;
}

void set_worker_time_slot(std::atomic<int64_t>* slot) { g_time_slot = slot; }

int64_t worker_time_offset_us() {
    if (!g_time_slot) return 0;
    return g_time_slot->load(std::memory_order_acquire);
}

int64_t worker_time_us() {
    auto sys_us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
    return sys_us + worker_time_offset_us();
}

bool worker_time_available() { return g_time_slot != nullptr; }

}  // namespace r2r::core
