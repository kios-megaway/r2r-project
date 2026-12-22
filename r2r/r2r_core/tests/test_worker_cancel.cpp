// WorkerCancelTable unit testing
//
// Focus on verifying visibility across fork: this is a prerequisite for the establishment of the entire mechanism.
// If the shared map is not working and the parent process is not able to read it, the cancellation is an empty operation.

#include "catch.hpp"

#include "r2r/core/worker_cancel.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <thread>

using r2r::core::WorkerCancelTable;

TEST_CASE("未初始化时各接口安全且返回假", "[cancel]") {
    WorkerCancelTable table;
    REQUIRE_FALSE(table.is_initialized());
    REQUIRE(table.slot_count() == 0);
    REQUIRE_FALSE(table.is_cancelled(0));
    REQUIRE(table.slot_ptr(0) == nullptr);

    // Positioning / removal should not collapse if not initialized
    table.request_cancel(0);
    table.clear(0);
    REQUIRE_FALSE(table.is_cancelled(0));
}

TEST_CASE("init 分配槽位且幂等", "[cancel]") {
    WorkerCancelTable table;
    REQUIRE(table.init(4));
    REQUIRE(table.is_initialized());
    REQUIRE(table.slot_count() == 4);

    // Repeat init directly back true, not redistribute
    REQUIRE(table.init(4));
    REQUIRE(table.slot_count() == 4);

    // slot_count should fail for 0
    WorkerCancelTable empty;
    REQUIRE_FALSE(empty.init(0));
}

TEST_CASE("初始状态所有槽位均未取消", "[cancel]") {
    WorkerCancelTable table;
    REQUIRE(table.init(4));
    for (size_t i = 0; i < 4; ++i) {
        REQUIRE_FALSE(table.is_cancelled(i));
        REQUIRE(table.slot_ptr(i) != nullptr);
    }
}

TEST_CASE("置位与清除单个槽位", "[cancel]") {
    WorkerCancelTable table;
    REQUIRE(table.init(4));

    table.request_cancel(2);
    REQUIRE(table.is_cancelled(2));

    table.clear(2);
    REQUIRE_FALSE(table.is_cancelled(2));
}

TEST_CASE("槽位之间互不影响", "[cancel]") {
    // Back to example: Slot fills by 64 bytes to avoid false sharing.
    // But what's more important is that the slots must be independent.
    WorkerCancelTable table;
    REQUIRE(table.init(4));

    table.request_cancel(1);
    REQUIRE_FALSE(table.is_cancelled(0));
    REQUIRE(table.is_cancelled(1));
    REQUIRE_FALSE(table.is_cancelled(2));
    REQUIRE_FALSE(table.is_cancelled(3));
}

TEST_CASE("越界槽位被安全忽略", "[cancel]") {
    WorkerCancelTable table;
    REQUIRE(table.init(2));

    REQUIRE_FALSE(table.is_cancelled(99));
    REQUIRE(table.slot_ptr(99) == nullptr);
    table.request_cancel(99);  // It's not gonna crash.
    table.clear(99);
}

TEST_CASE("shutdown 后回到未初始化状态", "[cancel]") {
    WorkerCancelTable table;
    REQUIRE(table.init(4));
    table.request_cancel(0);

    table.shutdown();
    REQUIRE_FALSE(table.is_initialized());
    REQUIRE(table.slot_count() == 0);
    REQUIRE_FALSE(table.is_cancelled(0));

    table.shutdown();  // Repeat call secure.
}

TEST_CASE("worker 侧未设置槽位时取消查询为假", "[cancel]") {
    r2r::core::set_worker_cancel_slot(nullptr);
    REQUIRE_FALSE(r2r::core::worker_is_cancelled());
}

TEST_CASE("worker 侧槽位设置后可读取取消状态", "[cancel]") {
    WorkerCancelTable table;
    REQUIRE(table.init(2));

    r2r::core::set_worker_cancel_slot(table.slot_ptr(0));
    REQUIRE_FALSE(r2r::core::worker_is_cancelled());

    table.request_cancel(0);
    REQUIRE(r2r::core::worker_is_cancelled());

    table.clear(0);
    REQUIRE_FALSE(r2r::core::worker_is_cancelled());

    r2r::core::set_worker_cancel_slot(nullptr);  // Reset to avoid affecting other examples
}

// =============================================================================
// Cross fork visibility - the core premise of the entire mechanism
// =============================================================================

TEST_CASE("父进程置位对 fork 出的子进程可见", "[cancel][fork]") {
    WorkerCancelTable table;
    REQUIRE(table.init(2));

    // Must create map before fork
    std::atomic<uint32_t>* slot = table.slot_ptr(0);
    REQUIRE(slot != nullptr);

    pid_t pid = ::fork();
    REQUIRE(pid >= 0);

    if (pid == 0) {
        // Subprocess: Simulation of primitive collaborative uncycled
        r2r::core::set_worker_cancel_slot(slot);

        // Maximum 5 seconds; exit with 0 when received; exit with 1 over time
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            if (r2r::core::worker_is_cancelled()) {
                ::_exit(0);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ::_exit(1);
    }

    // Father process: Make sure the child process is in a loop and then request cancellation
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    table.request_cancel(0);

    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    // The exit code 0 indicates that the subprocess did observe the designing sign.
    REQUIRE(WEXITSTATUS(status) == 0);
}

TEST_CASE("取消只影响目标子进程", "[cancel][fork]") {
    // Key to targeted cancellation: cancel slot 0 should not reach worker on slot 1
    WorkerCancelTable table;
    REQUIRE(table.init(2));

    std::atomic<uint32_t>* slot0 = table.slot_ptr(0);
    std::atomic<uint32_t>* slot1 = table.slot_ptr(1);

    auto spawn_watcher = [](std::atomic<uint32_t>* slot) -> pid_t {
        pid_t pid = ::fork();
        if (pid == 0) {
            r2r::core::set_worker_cancel_slot(slot);
            // Observe 1 seconds: withdraw 0 if cancelled or withdraw 1
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (std::chrono::steady_clock::now() < deadline) {
                if (r2r::core::worker_is_cancelled()) ::_exit(0);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            ::_exit(1);
        }
        return pid;
    };

    pid_t p0 = spawn_watcher(slot0);
    pid_t p1 = spawn_watcher(slot1);
    REQUIRE(p0 > 0);
    REQUIRE(p1 > 0);

    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    table.request_cancel(0);  // Cancel slot 0 only

    int st0 = 0, st1 = 0;
    REQUIRE(::waitpid(p0, &st0, 0) == p0);
    REQUIRE(::waitpid(p1, &st1, 0) == p1);

    REQUIRE(WEXITSTATUS(st0) == 0);  // slot 0 observed cancellation
    REQUIRE(WEXITSTATUS(st1) == 1);  // slot 1 has not been reached. Normal timeout.
}

TEST_CASE("clear 对子进程同样可见", "[cancel][fork]") {
    // clear, if the process of clearing the pairs is invisible, will be able to create a new task.
    // The last round of cancellations will immediately finish the next task.
    WorkerCancelTable table;
    REQUIRE(table.init(1));
    std::atomic<uint32_t>* slot = table.slot_ptr(0);

    table.request_cancel(0);
    REQUIRE(table.is_cancelled(0));
    table.clear(0);

    pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        r2r::core::set_worker_cancel_slot(slot);
        // If clearance is in effect, do not cancel. Back 0.
        ::_exit(r2r::core::worker_is_cancelled() ? 1 : 0);
    }

    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WEXITSTATUS(status) == 0);
}
