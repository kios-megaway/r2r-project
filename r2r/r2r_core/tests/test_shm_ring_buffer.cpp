// ShmRingBuffer unit testing
//
// The focus is on three areas that are prone to errors and are exposed only in a given time series when mistakes occur:
//   1. Circumcurate - Record not to split at the end of the ring, write jump marks when the tail space is insufficient
//   2. Cross Process Visibility - Prerequisite for the establishment of the entire mechanism and test for zero distinction within the process
//   3. zombie section clean-up -- both ends are deleted, and the section in use cannot be deleted by mistake.
//
// Each example uses a separate segment name (with PID and serial numbers) to avoid parallel ctest or previous crashes
// Residues interfere with each other.

#include "catch.hpp"

#include "r2r/core/shm_ring_buffer.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <future>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using r2r::core::ShmRingBuffer;
using Role = ShmRingBuffer::Role;

namespace {

// Each example has a single paragraph name. With PID is to keep parallel ctest and residuals undisturbed.
std::string unique_name(const char* tag) {
    static std::atomic<int> counter{0};
    return std::string(ShmRingBuffer::kNamePrefix) + "test." + tag + "." +
           std::to_string(::getpid()) + "." + std::to_string(counter.fetch_add(1));
}

// Use and delete to avoid leaving the section at /dev/shm when the example fails.
struct SegmentGuard {
    std::string name;
    explicit SegmentGuard(std::string n) : name(std::move(n)) {}
    ~SegmentGuard() { ::shm_unlink(("/" + name).c_str()); }
};

std::string to_str(const std::vector<char>& v) { return std::string(v.begin(), v.end()); }

bool write_str(ShmRingBuffer& ring, const std::string& s, int timeout_ms = 500) {
    return ring.write(s.data(), s.size(), timeout_ms);
}

}  // namespace

// =============================================================================
// Basic compacts
// =============================================================================

TEST_CASE("未打开时各接口安全且返回假", "[shm]") {
    ShmRingBuffer ring;
    REQUIRE_FALSE(ring.is_open());
    REQUIRE(ring.pending_bytes() == 0);
    REQUIRE(ring.pending_count() == 0);

    std::vector<char> out;
    REQUIRE_FALSE(ring.read(out, 0));
    REQUIRE_FALSE(ring.write("x", 1, 0));

    auto s = ring.stats();
    REQUIRE(s.capacity == 0);
    REQUIRE(s.messages_written == 0);

    ring.close(true);  // Close without opening should not crash
}

TEST_CASE("make_name 确定性且规避非法字符", "[shm]") {
    // The same topic must be stablely mapped to the same name because of the lack of consultation between the two ends.
    std::string a = ShmRingBuffer::make_name("session-123/video_out");
    std::string b = ShmRingBuffer::make_name("session-123/video_out");
    REQUIRE(a == b);

    // It's different. topic can't hit a name.
    REQUIRE(a != ShmRingBuffer::make_name("session-123/video_in"));
    REQUIRE(a != ShmRingBuffer::make_name("session-124/video_out"));

    // No more '/' in the name of shm_open (only the first one is allowed, supplemented by open())
    REQUIRE(a.find('/') == std::string::npos);
    REQUIRE(a.compare(0, std::strlen(ShmRingBuffer::kNamePrefix),
                      ShmRingBuffer::kNamePrefix) == 0);

    // The last paragraph is readable, allowing manual checking of /dev/shm
    REQUIRE(a.find("video_out") != std::string::npos);

    // topic for all illegal characters also gets a valid section name
    std::string weird = ShmRingBuffer::make_name("///");
    REQUIRE(weird.find('/') == std::string::npos);
    REQUIRE(weird.size() > std::strlen(ShmRingBuffer::kNamePrefix));
}

TEST_CASE("容量向上取整到 2 的幂", "[shm]") {
    auto name = unique_name("cap");
    SegmentGuard guard(name);

    ShmRingBuffer ring;
    REQUIRE(ring.open(name, 5000, Role::PRODUCER));
    REQUIRE(ring.capacity() == 8192);
    // Mask Modelling requires capacity of 2.
    REQUIRE((ring.capacity() & (ring.capacity() - 1)) == 0);
    ring.close(true);
}

TEST_CASE("open 幂等", "[shm]") {
    auto name = unique_name("idem");
    SegmentGuard guard(name);

    ShmRingBuffer ring;
    REQUIRE(ring.open(name, 4096, Role::PRODUCER));
    size_t cap = ring.capacity();
    REQUIRE(ring.open(name, 65536, Role::PRODUCER));  // Opened and returned directly
    REQUIRE(ring.capacity() == cap);
    ring.close(true);
}

TEST_CASE("角色限定读写方向", "[shm]") {
    auto name = unique_name("role");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));
    REQUIRE(cons.open(name, 4096, Role::CONSUMER));

    std::vector<char> out;
    REQUIRE_FALSE(prod.read(out, 0));      // Producers are not readable
    REQUIRE_FALSE(cons.write("x", 1, 0));  // Consumers cannot write.

    prod.close(false);
    cons.close(true);
}

// =============================================================================
// Language of reading and writing within single processes (two mappings of the same process, validation of the protocol itself)
// =============================================================================

TEST_CASE("写入后可按 FIFO 顺序读出", "[shm]") {
    auto name = unique_name("fifo");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 8192, Role::PRODUCER));
    REQUIRE(cons.open(name, 8192, Role::CONSUMER));

    REQUIRE(write_str(prod, "first"));
    REQUIRE(write_str(prod, "second"));
    REQUIRE(write_str(prod, "third"));
    REQUIRE(cons.pending_count() == 3);

    std::vector<char> out;
    REQUIRE(cons.read(out, 100));
    REQUIRE(to_str(out) == "first");
    REQUIRE(cons.read(out, 100));
    REQUIRE(to_str(out) == "second");
    REQUIRE(cons.read(out, 100));
    REQUIRE(to_str(out) == "third");

    REQUIRE(cons.pending_count() == 0);
    REQUIRE_FALSE(cons.read(out, 0));  // _Other Organiser

    prod.close(false);
    cons.close(true);
}

TEST_CASE("payload 可含 NUL 字节且长度精确保留", "[shm]") {
    // payload will be cut here using the C string syntax
    auto name = unique_name("binary");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 8192, Role::PRODUCER));
    REQUIRE(cons.open(name, 8192, Role::CONSUMER));

    const char payload[] = {'a', '\0', 'b', '\0', '\0', 'c'};
    REQUIRE(prod.write(payload, sizeof(payload), 100));

    std::vector<char> out;
    REQUIRE(cons.read(out, 100));
    REQUIRE(out.size() == sizeof(payload));
    REQUIRE(std::memcmp(out.data(), payload, sizeof(payload)) == 0);

    prod.close(false);
    cons.close(true);
}

TEST_CASE("非 4 字节对齐的长度不影响后续记录", "[shm]") {
    // Records are stored by 4 bytes, but the length read must be the original length, not the length after alignment
    auto name = unique_name("align");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 8192, Role::PRODUCER));
    REQUIRE(cons.open(name, 8192, Role::CONSUMER));

    for (size_t len = 1; len <= 9; ++len) {
        std::string s(len, static_cast<char>('a' + len));
        REQUIRE(write_str(prod, s));
    }
    for (size_t len = 1; len <= 9; ++len) {
        std::vector<char> out;
        REQUIRE(cons.read(out, 100));
        REQUIRE(out.size() == len);
        REQUIRE(to_str(out) == std::string(len, static_cast<char>('a' + len)));
    }

    prod.close(false);
    cons.close(true);
}

TEST_CASE("空消息被拒绝", "[shm]") {
    // Length 0 cannot be distinguished from the semantics of the ring-tail jump mark, so it is clearly not supported
    auto name = unique_name("empty");
    SegmentGuard guard(name);

    ShmRingBuffer ring;
    REQUIRE(ring.open(name, 4096, Role::PRODUCER));
    std::string err;
    REQUIRE_FALSE(ring.write("", 0, 100, &err));
    REQUIRE_FALSE(err.empty());
    ring.close(true);
}

TEST_CASE("超过环容量的消息立即失败且计入 dropped", "[shm]") {
    auto name = unique_name("toobig");
    SegmentGuard guard(name);

    ShmRingBuffer ring;
    REQUIRE(ring.open(name, 4096, Role::PRODUCER));

    std::vector<char> big(ring.capacity() + 1, 'x');
    auto t0 = std::chrono::steady_clock::now();
    std::string err;
    REQUIRE_FALSE(ring.write(big.data(), big.size(), 5000, &err));
    auto elapsed = std::chrono::steady_clock::now() - t0;

    // Key: Can't wait for 5 seconds -- there's no room for that.
    REQUIRE(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 500);
    REQUIRE(ring.stats().dropped == 1);

    ring.close(true);
}

// =============================================================================
// Tilts around the end - the easiest to write wrong and only exposed at a given writing level
// =============================================================================

TEST_CASE("绕环多轮后数据仍然正确", "[shm]") {
    // Force back and forth with small rings, overwhelming the jump mark path
    auto name = unique_name("wrap");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));
    REQUIRE(cons.open(name, 4096, Role::CONSUMER));

    // Each 100 byte + 4 byte, around 4096 approximately 40; writing 500 is about ten rounds
    const int kCount = 500;
    for (int i = 0; i < kCount; ++i) {
        std::string s = "msg-" + std::to_string(i) + std::string(100, 'p');
        REQUIRE(write_str(prod, s));

        std::vector<char> out;
        REQUIRE(cons.read(out, 100));
        REQUIRE(to_str(out) == s);
    }

    auto s = prod.stats();
    REQUIRE(s.messages_written == kCount);
    REQUIRE(s.dropped == 0);
    REQUIRE(cons.stats().messages_read == kCount);

    prod.close(false);
    cons.close(true);
}

TEST_CASE("恰好填满环尾时不产生多余跳转", "[shm]") {
    // payload is constructed to separate the length of the record from the full volume: each one of them fits right at this time.
    // No jump should be triggered, no space should be miscalculated.
    auto name = unique_name("exact");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));
    REQUIRE(cons.open(name, 4096, Role::CONSUMER));

    // Record = 4 bytes + payload; take payload=252 to record as 256, 4096/256=16
    const size_t kPayload = 252;
    for (int round = 0; round < 40; ++round) {
        std::string s(kPayload, static_cast<char>('a' + (round % 26)));
        REQUIRE(write_str(prod, s));
        std::vector<char> out;
        REQUIRE(cons.read(out, 100));
        REQUIRE(out.size() == kPayload);
        REQUIRE(to_str(out) == s);
    }
    REQUIRE(prod.stats().dropped == 0);

    prod.close(false);
    cons.close(true);
}

TEST_CASE("尾部空间不足一条记录时跨轮读写仍正确", "[shm]") {
    // payload takes 300 (record 304), 4096/304 does not fully divide, and necessarily jumps at the end of a wheel.
    auto name = unique_name("skip");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));
    REQUIRE(cons.open(name, 4096, Role::CONSUMER));

    for (int i = 0; i < 200; ++i) {
        std::string s = std::to_string(i) + std::string(300, 'q');
        REQUIRE(write_str(prod, s));
        std::vector<char> out;
        REQUIRE(cons.read(out, 100));
        REQUIRE(to_str(out) == s);
    }

    prod.close(false);
    cons.close(true);
}

TEST_CASE("环满时写入超时而非永久阻塞", "[shm]") {
    // Consumers do not read, producers must return over time — otherwise consumer deaths will drag producers to death.
    auto name = unique_name("full");
    SegmentGuard guard(name);

    ShmRingBuffer prod;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));

    std::string chunk(500, 'z');
    int written = 0;
    while (write_str(prod, chunk, 0)) ++written;
    REQUIRE(written > 0);  // At least put a few in it.

    auto t0 = std::chrono::steady_clock::now();
    std::string err;
    REQUIRE_FALSE(prod.write(chunk.data(), chunk.size(), 150, &err));
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count();

    // It's time out. It's not unlimited.
    REQUIRE(ms >= 100);
    REQUIRE(ms < 3000);
    REQUIRE(prod.stats().dropped >= 1);

    prod.close(true);
}

TEST_CASE("环满后消费一条即可继续写入", "[shm]") {
    auto name = unique_name("drain");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));
    REQUIRE(cons.open(name, 4096, Role::CONSUMER));

    std::string chunk(500, 'z');
    while (write_str(prod, chunk, 0)) {}  // Fill

    std::vector<char> out;
    REQUIRE(cons.read(out, 100));           // Make room.
    REQUIRE(write_str(prod, chunk, 500));   // It should be written now.

    prod.close(false);
    cons.close(true);
}

// =============================================================================
// Close semantics
// =============================================================================

TEST_CASE("生产者关闭后消费者读空即返回，不等到超时", "[shm]") {
    auto name = unique_name("prodclose");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));
    REQUIRE(cons.open(name, 4096, Role::CONSUMER));

    REQUIRE(write_str(prod, "tail"));
    prod.close(false);

    std::vector<char> out;
    // The pre-closure data should still read -- unlink/ should not lose the buffer.
    REQUIRE(cons.read(out, 100));
    REQUIRE(to_str(out) == "tail");

    auto t0 = std::chrono::steady_clock::now();
    REQUIRE_FALSE(cons.read(out, 5000));
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
    // Producer closed and emptied, should return immediately instead of waiting for 5 seconds
    REQUIRE(ms < 500);

    cons.close(true);
}

TEST_CASE("unlink 后已有映射仍可继续读写", "[shm]") {
    // unlink only picks names. If unlink were to be destroyed, it would fail.
    auto name = unique_name("unlinked");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));
    REQUIRE(cons.open(name, 4096, Role::CONSUMER));

    REQUIRE(::shm_unlink(("/" + name).c_str()) == 0);

    REQUIRE(write_str(prod, "after-unlink"));
    std::vector<char> out;
    REQUIRE(cons.read(out, 100));
    REQUIRE(to_str(out) == "after-unlink");

    prod.close(false);
    cons.close(false);
}

TEST_CASE("段可被重新打开且清掉上一轮的关闭标志", "[shm]") {
    // Permanent steps may stop over and over again, and second-round consumers can't be misled by the last closed logo.
    auto name = unique_name("reopen");
    SegmentGuard guard(name);

    {
        ShmRingBuffer prod, cons;
        REQUIRE(prod.open(name, 4096, Role::PRODUCER));
        REQUIRE(cons.open(name, 4096, Role::CONSUMER));
        REQUIRE(write_str(prod, "round1"));
        std::vector<char> out;
        REQUIRE(cons.read(out, 100));
        prod.close(false);
        cons.close(false);
    }

    ShmRingBuffer prod2, cons2;
    REQUIRE(prod2.open(name, 4096, Role::PRODUCER));
    REQUIRE(cons2.open(name, 4096, Role::CONSUMER));
    REQUIRE_FALSE(prod2.stats().producer_closed);
    REQUIRE_FALSE(prod2.stats().consumer_closed);

    REQUIRE(write_str(prod2, "round2"));
    std::vector<char> out;
    REQUIRE(cons2.read(out, 100));
    REQUIRE(to_str(out) == "round2");

    prod2.close(false);
    cons2.close(true);
}

// =============================================================================
// Visibility of the cross-process - Prerequisite for the establishment of the mechanism, with the example of zero distinction in the process
// =============================================================================

TEST_CASE("fork 出的子进程能读到父进程写入的数据", "[shm][fork]") {
    auto name = unique_name("xproc");
    SegmentGuard guard(name);

    const int kCount = 200;

    // Father's process begins with a section to make sure that the child's process is connected.
    ShmRingBuffer prod;
    REQUIRE(prod.open(name, 8192, Role::PRODUCER));

    pid_t pid = ::fork();
    REQUIRE(pid >= 0);

    if (pid == 0) {
        // Subprocess: Open your own image independently (object not to repeat the parent process)
        ShmRingBuffer cons;
        if (!cons.open(name, 8192, Role::CONSUMER)) ::_exit(2);

        for (int i = 0; i < kCount; ++i) {
            std::vector<char> out;
            if (!cons.read(out, 5000)) ::_exit(3);
            std::string expect = "seq-" + std::to_string(i);
            if (std::string(out.begin(), out.end()) != expect) ::_exit(4);
        }
        cons.close(false);
        ::_exit(0);
    }

    for (int i = 0; i < kCount; ++i) {
        REQUIRE(write_str(prod, "seq-" + std::to_string(i), 5000));
    }

    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    // 0 = read all in order; 2 = hangup failed; 3 = read timeout; 4 = content is incorrect
    REQUIRE(WEXITSTATUS(status) == 0);

    prod.close(true);
}

TEST_CASE("消费者先启动也能等到生产者建段", "[shm][fork]") {
    // The sequence of start-up at both ends of the real chain is uncertain.
    auto name = unique_name("racestart");
    SegmentGuard guard(name);

    pid_t pid = ::fork();
    REQUIRE(pid >= 0);

    if (pid == 0) {
        // The subprocess is a producer. It's built later.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        ShmRingBuffer prod;
        if (!prod.open(name, 4096, Role::PRODUCER)) ::_exit(2);
        if (!prod.write("late", 4, 1000)) ::_exit(3);
        prod.close(false);
        ::_exit(0);
    }

    // The father process is consumer, first -- it completes the initialization.
    ShmRingBuffer cons;
    REQUIRE(cons.open(name, 4096, Role::CONSUMER));

    std::vector<char> out;
    REQUIRE(cons.read(out, 5000));
    REQUIRE(to_str(out) == "late");

    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WEXITSTATUS(status) == 0);

    cons.close(true);
}

TEST_CASE("消费者被 SIGKILL 后生产者仍能超时返回", "[shm][fork]") {
    // That's why you don't use the cross-process condition variable: Worker will be killed.
    // mutex, which is not a robust when the locking process dies, will hold the other side permanently.
    auto name = unique_name("killcons");
    SegmentGuard guard(name);

    ShmRingBuffer prod;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));

    pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        ShmRingBuffer cons;
        if (!cons.open(name, 4096, Role::CONSUMER)) ::_exit(2);
        // I'm gonna hang up and do nothing. I'm gonna get killed.
        std::this_thread::sleep_for(std::chrono::seconds(30));
        ::_exit(1);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    REQUIRE(::kill(pid, SIGKILL) == 0);
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);

    // Fill the rings and confirm that writing will fail over time and not be permanently blocked.
    std::string chunk(500, 'k');
    while (write_str(prod, chunk, 0)) {}

    auto t0 = std::chrono::steady_clock::now();
    REQUIRE_FALSE(prod.write(chunk.data(), chunk.size(), 200));
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
    REQUIRE(ms < 3000);

    prod.close(true);
}

// =============================================================================
// Zombie section cleanup.
// =============================================================================

TEST_CASE("两端都已退出的段会被清理", "[shm][sweep]") {
    auto name = unique_name("stale");

    // Sub-process constructed and written, and then unlink killed by SIGKILL - Simulation Worker
    pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        ShmRingBuffer prod;
        if (!prod.open(name, 4096, Role::PRODUCER)) ::_exit(2);
        prod.write("orphan", 6, 100);
        std::this_thread::sleep_for(std::chrono::seconds(30));
        ::_exit(1);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    REQUIRE(::kill(pid, SIGKILL) == 0);
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);

    // The section should have been left behind, otherwise there would have been no distinction.
    std::string path = "/dev/shm/" + name;
    struct stat st{};
    REQUIRE(::stat(path.c_str(), &st) == 0);

    std::vector<std::string> removed;
    ShmRingBuffer::sweep_stale(&removed);

    bool found = false;
    for (const auto& n : removed) {
        if (n == name) found = true;
    }
    REQUIRE(found);
    REQUIRE(::stat(path.c_str(), &st) != 0);  // It's been cleared.
}

TEST_CASE("正在使用的段不会被清理", "[shm][sweep]") {
    // The permanent procedure may not be written in a few minutes, but only the mtime will be deleted.
    auto name = unique_name("inuse");
    SegmentGuard guard(name);

    ShmRingBuffer prod;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));

    std::vector<std::string> removed;
    ShmRingBuffer::sweep_stale(&removed);

    for (const auto& n : removed) {
        REQUIRE(n != name);
    }

    std::string path = "/dev/shm/" + name;
    struct stat st{};
    REQUIRE(::stat(path.c_str(), &st) == 0);

    // The section is still available
    REQUIRE(write_str(prod, "still-alive"));
    prod.close(true);
}

TEST_CASE("非本实现创建的同前缀段不会被清理", "[shm][sweep]") {
    // magic Validation Meaning: /dev/shm is a global naming space that cannot be deleted by mistake
    std::string name = std::string(ShmRingBuffer::kNamePrefix) + "foreign." +
                       std::to_string(::getpid());
    SegmentGuard guard(name);

    int fd = ::shm_open(("/" + name).c_str(), O_CREAT | O_RDWR, 0600);
    REQUIRE(fd >= 0);
    REQUIRE(::ftruncate(fd, 65536) == 0);
    // Zero content: magic does not match
    ::close(fd);

    std::vector<std::string> removed;
    ShmRingBuffer::sweep_stale(&removed);
    for (const auto& n : removed) {
        REQUIRE(n != name);
    }

    struct stat st{};
    REQUIRE(::stat(("/dev/shm/" + name).c_str(), &st) == 0);
}

// =============================================================================
// Swallow and carry.
// =============================================================================

TEST_CASE("生产者与消费者并发时不丢不乱序", "[shm]") {
    auto name = unique_name("concurrent");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 16384, Role::PRODUCER));
    REQUIRE(cons.open(name, 16384, Role::CONSUMER));

    const int kCount = 5000;
    std::atomic<int> read_ok{0};
    std::atomic<bool> order_ok{true};

    std::thread reader([&] {
        for (int i = 0; i < kCount; ++i) {
            std::vector<char> out;
            if (!cons.read(out, 5000)) return;
            if (std::string(out.begin(), out.end()) != std::to_string(i)) {
                order_ok.store(false);
                return;
            }
            read_ok.fetch_add(1);
        }
    });

    for (int i = 0; i < kCount; ++i) {
        REQUIRE(write_str(prod, std::to_string(i), 5000));
    }
    reader.join();

    REQUIRE(order_ok.load());
    REQUIRE(read_ok.load() == kCount);
    REQUIRE(prod.stats().dropped == 0);
    REQUIRE(cons.pending_count() == 0);

    prod.close(false);
    cons.close(true);
}

TEST_CASE("统计计数与实际读写一致", "[shm]") {
    auto name = unique_name("stats");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 8192, Role::PRODUCER));
    REQUIRE(cons.open(name, 8192, Role::CONSUMER));

    REQUIRE(write_str(prod, "abc"));      // 3 bytes
    REQUIRE(write_str(prod, "de"));       // 2 bytes
    std::vector<char> out;
    REQUIRE(cons.read(out, 100));

    auto s = prod.stats();
    REQUIRE(s.messages_written == 2);
    REQUIRE(s.bytes_written == 5);
    REQUIRE(s.messages_read == 1);
    REQUIRE(s.bytes_read == 3);
    REQUIRE(s.dropped == 0);
    REQUIRE(s.capacity == 8192);
    // Both ends of PID are registered, so sweep doesn't miss it.
    REQUIRE(s.producer_pid == static_cast<int32_t>(::getpid()));
    REQUIRE(s.consumer_pid == static_cast<int32_t>(::getpid()));

    prod.close(false);
    cons.close(true);
}

TEST_CASE("大消息可在容量足够时通过", "[shm]") {
    auto name = unique_name("large");
    SegmentGuard guard(name);

    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 1 << 20, Role::PRODUCER));
    REQUIRE(cons.open(name, 1 << 20, Role::CONSUMER));

    // About 300 KiB, simulate a frame image
    std::vector<char> frame(300 * 1024);
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = static_cast<char>(i & 0xFF);

    for (int i = 0; i < 5; ++i) {
        REQUIRE(prod.write(frame.data(), frame.size(), 1000));
        std::vector<char> out;
        REQUIRE(cons.read(out, 1000));
        REQUIRE(out.size() == frame.size());
        REQUIRE(std::memcmp(out.data(), frame.data(), frame.size()) == 0);
    }

    prod.close(false);
    cons.close(true);
}


TEST_CASE("SHM sleeping waits wake on data, space, close and local cancellation", "[shm][wake]") {
    auto name = unique_name("wake");
    SegmentGuard guard(name);
    ShmRingBuffer prod, cons;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));
    REQUIRE(cons.open(name, 4096, Role::CONSUMER));
    SECTION("data and graceful producer close") {
        auto reading = std::async(std::launch::async, [&] {
            std::vector<char> out;
            return cons.read(out, 3000) && to_str(out) == "wake";
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        REQUIRE(write_str(prod, "wake"));
        REQUIRE(reading.wait_for(std::chrono::milliseconds(400)) == std::future_status::ready);
        REQUIRE(reading.get());
        auto closing = std::async(std::launch::async, [&] {
            std::vector<char> out;
            return cons.read(out, 3000);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        prod.close(false);
        REQUIRE(closing.wait_for(std::chrono::milliseconds(400)) == std::future_status::ready);
        REQUIRE_FALSE(closing.get());
    }
    SECTION("space and graceful consumer close") {
        std::string frame(4092, 'x');
        REQUIRE(write_str(prod, frame));
        auto writing = std::async(std::launch::async, [&] { return write_str(prod, frame, 3000); });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        std::vector<char> out;
        REQUIRE(cons.read(out, 0));
        REQUIRE(writing.wait_for(std::chrono::milliseconds(400)) == std::future_status::ready);
        REQUIRE(writing.get());
        auto closing = std::async(std::launch::async, [&] { return write_str(prod, frame, 3000); });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        cons.close(false);
        // Preserve the original contract: unused capacity may still absorb
        // frames after consumer shutdown; a full ring must time out.
        REQUIRE(closing.wait_for(std::chrono::milliseconds(400)) == std::future_status::timeout);
        prod.request_stop();
        REQUIRE(closing.wait_for(std::chrono::milliseconds(400)) == std::future_status::ready);
        REQUIRE_FALSE(closing.get());
    }
    SECTION("local cancellation") {
        auto reading = std::async(std::launch::async, [&] { std::vector<char> out; return cons.read(out, 3000); });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        cons.request_stop();
        REQUIRE(reading.wait_for(std::chrono::milliseconds(400)) == std::future_status::ready);
        REQUIRE_FALSE(reading.get());
        // Writer cancellation must also terminate a full-ring wait.
        std::string frame(4092, 'x');
        REQUIRE(write_str(prod, frame));
        auto writing = std::async(std::launch::async, [&] { return write_str(prod, frame, 3000); });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        prod.request_stop();
        REQUIRE(writing.wait_for(std::chrono::milliseconds(400)) == std::future_status::ready);
        REQUIRE_FALSE(writing.get());
    }
}

TEST_CASE("Separate processes wake via shared futex after idle", "[shm][fork][wake]") {
    const auto name = unique_name("idle");
    SegmentGuard guard(name);
    ShmRingBuffer prod;
    REQUIRE(prod.open(name, 4096, Role::PRODUCER));
    int ready[2];
    REQUIRE(::pipe(ready) == 0);
    pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        ::close(ready[0]);
        ShmRingBuffer consumer;
        if (!consumer.open(name, 4096, Role::CONSUMER)) _exit(2);
        char ok = 'r';
        if (::write(ready[1], &ok, 1) != 1) _exit(3);
        ::close(ready[1]);
        std::vector<char> out;
        bool received = consumer.read(out, 3000) && to_str(out) == "idle";
        consumer.close(false);
        _exit(received ? 0 : 4);
    }
    ::close(ready[1]);
    char ok = 0;
    REQUIRE(::read(ready[0], &ok, 1) == 1);
    ::close(ready[0]);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(write_str(prod, "idle"));
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
    prod.close(true);
}
