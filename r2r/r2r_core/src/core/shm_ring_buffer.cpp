#include "r2r/core/shm_ring_buffer.hpp"

#include <spdlog/spdlog.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>
#include <algorithm>
#include <climits>
#include <linux/futex.h>
#include <sys/syscall.h>

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace r2r::core {

namespace {

constexpr size_t kMinCapacity = 4096;
constexpr uint32_t kSkipMarker = 0xFFFFFFFFu;
constexpr size_t kRecordHeaderSize = sizeof(uint32_t);
constexpr const char* kShmDir = "/dev/shm";

// Initialization machines. Both ends use O_CREAT, who steals O_EXCL, who's in charge of initialization.
// The latter must wait until READY believes the fields in header.
constexpr uint32_t kInitEmpty = 0;
constexpr uint32_t kInitReady = 2;

size_t align4(size_t n) { return (n + 3u) & ~static_cast<size_t>(3u); }

size_t round_up_pow2(size_t n) {
    if (n < kMinCapacity) n = kMinCapacity;
    size_t p = kMinCapacity;
    while (p < n) {
        size_t next = p << 1;
        if (next < p) return p;  // Spill protection
        p = next;
    }
    return p;
}

bool pid_alive(int32_t pid) {
    if (pid <= 0) return false;
    if (::kill(static_cast<pid_t>(pid), 0) == 0) return true;
    // EPERM indicates that the process exists but does not belong to the user and is alive.
    return errno == EPERM;
}

}  // namespace

/**
 * Head layout of shared memory segment
 *
 * The reading and writing cursor is a ** monotronized u64**, and the model is only used as a mask when searching for an address.
 * "'s full of " and "'s empty " are naturally distinguishable (used == capacity vs used == 0).
 * You don't have to sacrifice a byte sentry position. u64 won't go around this scene.
 *
 * cache line: SPSC producers only write write_pos, consumers only.
 * read_pos, but each of them has to read the other's cursor and put it on the same line because of false sharing.
 * Let every push trigger the cache line migration.
 */
struct ShmRingBuffer::Header {
    std::atomic<uint32_t> init_state;
    uint32_t magic;
    uint32_t version;
    uint32_t header_size;
    uint64_t capacity;

    // Life cycle and sentencing. sweep_stale relies on these two PID sections to judge whether zombies are dead.
    std::atomic<int32_t> producer_pid;
    std::atomic<int32_t> consumer_pid;
    std::atomic<uint32_t> producer_closed;
    std::atomic<uint32_t> consumer_closed;

    alignas(64) std::atomic<uint32_t> data_sequence;
    std::atomic<uint32_t> data_waiters;
    std::atomic<uint64_t> write_pos;
    std::atomic<uint64_t> messages_written;
    std::atomic<uint64_t> bytes_written;
    std::atomic<uint64_t> dropped;

    alignas(64) std::atomic<uint32_t> space_sequence;
    std::atomic<uint32_t> space_waiters;
    std::atomic<uint64_t> read_pos;
    std::atomic<uint64_t> messages_read;
    std::atomic<uint64_t> bytes_read;
};

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "跨进程共享内存要求 u64 原子操作无锁——有锁实现会把锁放在进程私有内存里");
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "跨进程共享内存要求 u32 原子操作无锁");

ShmRingBuffer::~ShmRingBuffer() {
    // unlink: The name of the section may also be used for the other end, but the name of the section is not used in the analysis.
    // When a name is taken is the strategy of the caller, not the life cycle of the object.
    close(false);
}

std::string ShmRingBuffer::make_name(const std::string& topic) {
    // topic is like "<session_id>/<var>", with '/' and other shm_open names that don't appear easily.
    // character, therefore the only Hashi guarantee, with a readable prefix to allow manual checking of /dev/shm.
    uint64_t h = 1469598103934665603ull;  // FNV-1a offset basis
    for (unsigned char c : topic) {
        h ^= c;
        h *= 1099511628211ull;
    }

    std::string readable;
    readable.reserve(24);
    // Take the last part (usually a tunnel variable), which is more informative than session UUID
    size_t start = topic.find_last_of('/');
    start = (start == std::string::npos) ? 0 : start + 1;
    for (size_t i = start; i < topic.size() && readable.size() < 20; ++i) {
        char c = topic[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
        readable.push_back(ok ? c : '_');
    }
    if (readable.empty()) readable = "t";

    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(h));
    return std::string(kNamePrefix) + readable + "." + hex;
}

bool ShmRingBuffer::open(const std::string& name, size_t capacity, Role role,
                         std::string* error_out) {
    auto fail = [&](const std::string& msg) {
        if (error_out) *error_out = msg;
        spdlog::error("[ShmRing] {}", msg);
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        if (header_) {
            ::munmap(header_, map_size_);
            header_ = nullptr;
            data_ = nullptr;
        }
        return false;
    };

    if (header_) return true;  // Wait.

    name_ = name;
    role_ = role;
    std::string path = "/" + name;

    size_t want_capacity = round_up_pow2(capacity ? capacity : kDefaultCapacity);
    size_t header_size = sizeof(Header);

    // Try O_EXCL to identify the founder. It's stat before ", and then " is reliable.
    // The latter, when launched simultaneously at both ends, will both consider themselves creators.
    bool creator = true;
    fd_ = ::shm_open(path.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd_ < 0) {
        if (errno != EEXIST) {
            return fail("shm_open(create '" + path + "') 失败: " + std::strerror(errno));
        }
        creator = false;
        fd_ = ::shm_open(path.c_str(), O_RDWR, 0600);
        if (fd_ < 0) {
            return fail("shm_open(attach '" + path + "') 失败: " + std::strerror(errno));
        }
    }

    if (creator) {
        map_size_ = header_size + want_capacity;
        if (::ftruncate(fd_, static_cast<off_t>(map_size_)) != 0) {
            std::string msg = std::string("ftruncate 失败: ") + std::strerror(errno);
            ::shm_unlink(path.c_str());  // Half-finished parts cannot be left to the other side.
            return fail(msg);
        }

        void* addr = ::mmap(nullptr, map_size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
        if (addr == MAP_FAILED) {
            std::string msg = std::string("mmap 失败: ") + std::strerror(errno);
            ::shm_unlink(path.c_str());
            return fail(msg);
        }

        header_ = static_cast<Header*>(addr);
        // ftruncate comes out with a zero-page guarantee, but it's clear that it's intent.
        // Also avoid reading dirty data when reusing existing fd in the future.
        std::memset(header_, 0, header_size);
        header_->magic = kMagic;
        header_->version = kVersion;
        header_->header_size = static_cast<uint32_t>(header_size);
        header_->capacity = want_capacity;
        header_->producer_pid.store(0, std::memory_order_relaxed);
        header_->consumer_pid.store(0, std::memory_order_relaxed);

        // release ensures that all the fields above are visible to those who see READY
        header_->init_state.store(kInitReady, std::memory_order_release);
        capacity_ = want_capacity;
        spdlog::info("[ShmRing] 段已创建: {} (容量 {} 字节, 角色={})", name_, capacity_,
                     role == Role::PRODUCER ? "producer" : "consumer");
    } else {
        // Attached: Created by first ftruncate to full size, then header, last set
        // READY, so st_size>0 means it's full size and can be safe mmap.
        // In turn, if the size is 0 map and visits, the SIGRUS is eaten.
        struct stat st{};
        bool sized = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
        while (std::chrono::steady_clock::now() < deadline) {
            if (::fstat(fd_, &st) == 0 && st.st_size >= static_cast<off_t>(header_size)) {
                sized = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        if (!sized) {
            return fail("等待对端初始化段 '" + name_ + "' 超时（大小仍为 0）");
        }

        map_size_ = static_cast<size_t>(st.st_size);
        void* addr = ::mmap(nullptr, map_size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
        if (addr == MAP_FAILED) {
            return fail(std::string("mmap 失败: ") + std::strerror(errno));
        }
        header_ = static_cast<Header*>(addr);

        bool ready = false;
        while (std::chrono::steady_clock::now() < deadline) {
            if (header_->init_state.load(std::memory_order_acquire) == kInitReady) {
                ready = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        if (!ready) {
            return fail("等待段 '" + name_ + "' 就绪超时");
        }

        if (header_->magic != kMagic) {
            return fail("段 '" + name_ + "' magic 不匹配，疑似他人占用同名段");
        }
        if (header_->version != kVersion) {
            return fail("段 '" + name_ + "' 版本不符: " + std::to_string(header_->version));
        }
        if (header_->header_size != header_size) {
            // The layout will be staggered when the binary is inconsistent, rather than fail to return to the Zenoh.
            return fail("段 '" + name_ + "' header 大小不符，两端二进制版本不一致");
        }

        capacity_ = static_cast<size_t>(header_->capacity);
        if (capacity_ == 0 || (capacity_ & (capacity_ - 1)) != 0 ||
            header_size + capacity_ != map_size_) {
            return fail("段 '" + name_ + "' 容量记录非法: " + std::to_string(capacity_));
        }
        spdlog::info("[ShmRing] 段已挂接: {} (容量 {} 字节, 角色={})", name_, capacity_,
                     role == Role::PRODUCER ? "producer" : "consumer");
    }

    stopped_.store(false, std::memory_order_release);
    mask_ = static_cast<uint64_t>(capacity_) - 1u;
    data_ = reinterpret_cast<unsigned char*>(header_) + header_size;

    // Register PID for sweep_stale; clear possible closed markers in this direction
    // (Paragraphs can be reused: consumer_closed was used by previous-round consumers when they withdrew)
    if (role_ == Role::PRODUCER) {
        header_->producer_pid.store(static_cast<int32_t>(::getpid()), std::memory_order_relaxed);
        header_->producer_closed.store(0, std::memory_order_release);
    } else {
        header_->consumer_pid.store(static_cast<int32_t>(::getpid()), std::memory_order_relaxed);
        header_->consumer_closed.store(0, std::memory_order_release);
    }

    return true;
}

void ShmRingBuffer::close(bool unlink_segment) {
    if (!header_) {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        return;
    }

    // The consumer will then be able to read the screen blank.
    // Return immediately to false, instead of drying until overtime.
    if (role_ == Role::PRODUCER) {
        header_->producer_closed.store(1, std::memory_order_release);
        header_->producer_pid.store(0, std::memory_order_relaxed);
    } else {
        header_->consumer_closed.store(1, std::memory_order_release);
        header_->consumer_pid.store(0, std::memory_order_relaxed);
    }

    notify(true);
    notify(false);
    ::munmap(header_, map_size_);
    header_ = nullptr;
    data_ = nullptr;

    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }

    if (unlink_segment && !name_.empty()) {
        // unlink only removes names, does not affect the existing mapping of the end, and can continue to read the remaining data
        std::string path = "/" + name_;
        if (::shm_unlink(path.c_str()) == 0) {
            spdlog::debug("[ShmRing] 段已 unlink: {}", name_);
        } else if (errno != ENOENT) {
            spdlog::warn("[ShmRing] shm_unlink('{}') 失败: {}", name_, std::strerror(errno));
        }
    }
}

bool ShmRingBuffer::peer_attached() const {
    if (!header_) return false;
    // Look at the pid and closed:pid non-0 in the opposite direction, which means it's now online.
    // closed has been attached and has been duly withdrawn (no pid at the time of exit).
    if (role_ == Role::PRODUCER) {
        return header_->consumer_pid.load(std::memory_order_acquire) != 0 ||
               header_->consumer_closed.load(std::memory_order_acquire) != 0;
    }
    return header_->producer_pid.load(std::memory_order_acquire) != 0 ||
           header_->producer_closed.load(std::memory_order_acquire) != 0;
}

// Shared (not FUTEX_PRIVATE) words work across mappings/processes and require no
// owner mutex. A killed peer cannot leave a lock held. Sequence changes plus a
// second predicate check close the check/sleep lost-wakeup window.
void ShmRingBuffer::notify(bool data_available) const {
    if (!header_) return;
    auto& sequence = data_available ? header_->data_sequence : header_->space_sequence;
    auto& waiters = data_available ? header_->data_waiters : header_->space_waiters;
    sequence.fetch_add(1, std::memory_order_seq_cst);
    if (waiters.load(std::memory_order_seq_cst))
        ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&sequence), FUTEX_WAKE, INT_MAX,
                  nullptr, nullptr, 0);
}

void ShmRingBuffer::request_stop() {
    stopped_.store(true, std::memory_order_release);
    notify(true);
    notify(false);
}

template <typename Pred>
bool ShmRingBuffer::wait_backoff(int timeout_ms, bool waiting_for_data, Pred pred) const {
    auto ready = [&] { return !stopped_.load(std::memory_order_acquire) && pred(); };
    if (ready()) return true;
    if (timeout_ms <= 0 || stopped_.load(std::memory_order_acquire)) return false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (int i = 0; i < 200; ++i) {
        if (ready()) return true;
        if (stopped_.load(std::memory_order_acquire)) return false;
        std::this_thread::yield();
    }
    auto& sequence = waiting_for_data ? header_->data_sequence : header_->space_sequence;
    auto& waiters = waiting_for_data ? header_->data_waiters : header_->space_waiters;
    while (!stopped_.load(std::memory_order_acquire)) {
        if (ready()) return true;
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        waiters.fetch_add(1, std::memory_order_seq_cst);
        uint32_t expected = sequence.load(std::memory_order_seq_cst);
        if (ready()) {
            waiters.fetch_sub(1, std::memory_order_seq_cst);
            return true;
        }
        // Finite slices also guarantee progress if a process dies between
        // committing its cursor and issuing FUTEX_WAKE, or after incrementing
        // its waiter count. EINTR/EAGAIN simply recheck the deadline/predicate.
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::min(deadline - now, std::chrono::steady_clock::duration(std::chrono::milliseconds(20))));
        timespec ts{static_cast<time_t>(ns.count() / 1000000000),
                    static_cast<long>(ns.count() % 1000000000)};
        if (!stopped_.load(std::memory_order_acquire))
            ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&sequence), FUTEX_WAIT, expected,
                      &ts, nullptr, 0);
        waiters.fetch_sub(1, std::memory_order_seq_cst);
    }
    return ready();
}

bool ShmRingBuffer::write(const void* data, size_t len, int timeout_ms, std::string* error_out) {
    if (!header_ || stopped_.load(std::memory_order_acquire)) {
        if (error_out) *error_out = "段未打开或已停止";
        return false;
    }
    if (role_ != Role::PRODUCER) {
        if (error_out) *error_out = "非生产者角色不可写入";
        return false;
    }
    if (len == 0) {
        if (error_out) *error_out = "不支持写入空消息（长度 0 无法与跳转标记区分语义）";
        return false;
    }
    if (len >= kSkipMarker) {
        if (error_out) *error_out = "消息过长";
        return false;
    }

    size_t record = kRecordHeaderSize + align4(len);
    if (record > capacity_) {
        if (error_out)
            *error_out = "消息 " + std::to_string(len) + " 字节超过环容量 " +
                         std::to_string(capacity_);
        header_->dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    auto remaining_ms = [&]() -> int {
        if (timeout_ms <= 0) return 0;
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - std::chrono::steady_clock::now())
                        .count();
        return left > 0 ? static_cast<int>(left) : 0;
    };

    // The producer is the only writer who can read his logo here.
    uint64_t wpos = header_->write_pos.load(std::memory_order_relaxed);
    size_t offset = static_cast<size_t>(wpos & mask_);
    size_t tail = capacity_ - offset;

    auto free_bytes = [&]() -> size_t {
        uint64_t rpos = header_->read_pos.load(std::memory_order_acquire);
        return capacity_ - static_cast<size_t>(wpos - rpos);
    };

    // The records are never divided across the end of the ring: when the whole article cannot be installed in the tail, write a jump mark at the end.
    // It allows readers to jump directly to the head of the ring. It allows readers to get a continuous payload once and for all.
    // There was no need to deal with " and one copy of " was saved.
    if (tail < record) {
        if (!wait_backoff(remaining_ms(), false, [&] { return free_bytes() >= tail; })) {
            header_->dropped.fetch_add(1, std::memory_order_relaxed);
            if (error_out) *error_out = "等待环尾跳转空间超时";
            return false;
        }
        uint32_t marker = kSkipMarker;
        std::memcpy(data_ + offset, &marker, sizeof(marker));
        wpos += tail;
        // release: When a reader sees a new write_pos, the jump mark must have landed
        header_->write_pos.store(wpos, std::memory_order_release);
        notify(true);
        offset = 0;
    }

    if (!wait_backoff(remaining_ms(), false, [&] { return free_bytes() >= record; })) {
        header_->dropped.fetch_add(1, std::memory_order_relaxed);
        if (error_out)
            *error_out = "环已满，等待 " + std::to_string(timeout_ms) + "ms 后仍无空间";
        return false;
    }

    uint32_t len32 = static_cast<uint32_t>(len);
    std::memcpy(data_ + offset, &len32, sizeof(len32));
    std::memcpy(data_ + offset + kRecordHeaderSize, data, len);

    // release ensures that both the length and the payload are completed before the new write_pos is visible.
    // The counters are updated after the cursor: they are only for statistical purposes, and readers do not depend on their time series.
    header_->write_pos.store(wpos + record, std::memory_order_release);
    header_->messages_written.fetch_add(1, std::memory_order_relaxed);
    header_->bytes_written.fetch_add(len, std::memory_order_relaxed);
    notify(true);
    return true;
}

bool ShmRingBuffer::read(std::vector<char>& out, int timeout_ms) {
    if (!header_ || stopped_.load(std::memory_order_acquire)) return false;
    if (role_ != Role::CONSUMER) {
        spdlog::warn("[ShmRing] 非消费者角色调用 read()");
        return false;
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    auto remaining_ms = [&]() -> int {
        if (timeout_ms <= 0) return 0;
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - std::chrono::steady_clock::now())
                        .count();
        return left > 0 ? static_cast<int>(left) : 0;
    };

    // Consumers are the only authors of read_pos who can read their own cursors.
    uint64_t rpos = header_->read_pos.load(std::memory_order_relaxed);

    // The loop is to skip the spin mark at the end of the ring: to re-evaluate the new position after skipping.
    while (true) {
        auto has_record_header = [&] {
            return header_->write_pos.load(std::memory_order_acquire) - rpos >= kRecordHeaderSize;
        };

        if (!has_record_header()) {
            // Producers closed and read-out -- no need to wait until the caller ends.
            if (header_->producer_closed.load(std::memory_order_acquire) != 0 &&
                header_->write_pos.load(std::memory_order_acquire) == rpos) {
                return false;
            }
            if (!wait_backoff(remaining_ms(), true, [&] {
                    return has_record_header() ||
                           header_->producer_closed.load(std::memory_order_acquire) != 0;
                })) {
                return false;
            }
            if (!has_record_header()) return false;  // It was " producers who woke up by closing down ".
        }

        size_t offset = static_cast<size_t>(rpos & mask_);
        uint32_t len32 = 0;
        std::memcpy(&len32, data_ + offset, sizeof(len32));

        if (len32 == kSkipMarker) {
            rpos += (capacity_ - offset);
            header_->read_pos.store(rpos, std::memory_order_release);
            notify(false);
            continue;
        }

        size_t len = len32;
        size_t record = kRecordHeaderSize + align4(len);
        if (len == 0 || record > capacity_ - offset) {
            // It's not the same as the agreement (e.g. the binary version on both ends), but it's not the same.
            // If you continue reading, you will cross the border and you will have to give up the flow.
            spdlog::error("[ShmRing] 段 '{}' 记录非法: len={} offset={}，停止读取", name_, len,
                          offset);
            return false;
        }

        // The producer did not advance the write_pos until the entire record was completed, so the length was visible.
        // payload is completely readable, there's no need to wait here.
        out.assign(reinterpret_cast<const char*>(data_ + offset + kRecordHeaderSize),
                   reinterpret_cast<const char*>(data_ + offset + kRecordHeaderSize + len));

        // release, make sure the producer can overwhelm the space after the copy is finished.
        header_->read_pos.store(rpos + record, std::memory_order_release);
        header_->messages_read.fetch_add(1, std::memory_order_relaxed);
        header_->bytes_read.fetch_add(len, std::memory_order_relaxed);
        notify(false);
        return true;
    }
}

size_t ShmRingBuffer::pending_bytes() const {
    if (!header_) return 0;
    uint64_t w = header_->write_pos.load(std::memory_order_acquire);
    uint64_t r = header_->read_pos.load(std::memory_order_acquire);
    return static_cast<size_t>(w - r);
}

size_t ShmRingBuffer::pending_count() const {
    if (!header_) return 0;
    uint64_t w = header_->messages_written.load(std::memory_order_acquire);
    uint64_t r = header_->messages_read.load(std::memory_order_acquire);
    return w > r ? static_cast<size_t>(w - r) : 0;
}

ShmRingBuffer::Stats ShmRingBuffer::stats() const {
    Stats s;
    if (!header_) return s;
    s.capacity = capacity_;
    s.pending_bytes = pending_bytes();
    s.messages_written = header_->messages_written.load(std::memory_order_relaxed);
    s.messages_read = header_->messages_read.load(std::memory_order_relaxed);
    s.bytes_written = header_->bytes_written.load(std::memory_order_relaxed);
    s.bytes_read = header_->bytes_read.load(std::memory_order_relaxed);
    s.dropped = header_->dropped.load(std::memory_order_relaxed);
    s.producer_pid = header_->producer_pid.load(std::memory_order_relaxed);
    s.consumer_pid = header_->consumer_pid.load(std::memory_order_relaxed);
    s.producer_closed = header_->producer_closed.load(std::memory_order_relaxed) != 0;
    s.consumer_closed = header_->consumer_closed.load(std::memory_order_relaxed) != 0;
    return s;
}

size_t ShmRingBuffer::sweep_stale(std::vector<std::string>* removed_names) {
    DIR* dir = ::opendir(kShmDir);
    if (!dir) {
        spdlog::debug("[ShmRing] 无法打开 {}: {}", kShmDir, std::strerror(errno));
        return 0;
    }

    size_t removed = 0;
    const std::string prefix = kNamePrefix;

    while (struct dirent* ent = ::readdir(dir)) {
        std::string entry = ent->d_name;
        if (entry.size() <= prefix.size() || entry.compare(0, prefix.size(), prefix) != 0) {
            continue;
        }

        std::string path = "/" + entry;
        int fd = ::shm_open(path.c_str(), O_RDWR, 0600);
        if (fd < 0) continue;

        struct stat st{};
        if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(Header))) {
            // Probably being created by someone else (shm_open without ftruncate),
            ::close(fd);
            continue;
        }

        void* addr = ::mmap(nullptr, sizeof(Header), PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (addr == MAP_FAILED) continue;

        auto* h = static_cast<Header*>(addr);
        bool stale = false;
        // Clears only those sections that are confirmed to have been created by Ben and that have been initialized.
        // magic validates to avoid the error or deletion of the prefix; the possibility that no READY is being created.
        if (h->magic == kMagic && h->init_state.load(std::memory_order_acquire) == kInitReady) {
            int32_t ppid = h->producer_pid.load(std::memory_order_relaxed);
            int32_t cpid = h->consumer_pid.load(std::memory_order_relaxed);
            // Both ends are missing. Only mtime will miss the long link that is in use.
            // The permanent steps may not be written in a few minutes.
            stale = !pid_alive(ppid) && !pid_alive(cpid);
        }
        ::munmap(addr, sizeof(Header));

        if (!stale) continue;

        if (::shm_unlink(path.c_str()) == 0) {
            ++removed;
            if (removed_names) removed_names->push_back(entry);
            spdlog::info("[ShmRing] 清理僵尸段: {}", entry);
        } else if (errno != ENOENT) {
            spdlog::warn("[ShmRing] 清理段 '{}' 失败: {}", entry, std::strerror(errno));
        }
    }

    ::closedir(dir);
    return removed;
}

}  // namespace r2r::core
