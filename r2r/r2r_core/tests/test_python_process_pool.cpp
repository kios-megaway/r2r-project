#include "catch.hpp"
#include "r2r/core/python_process_pool.hpp"
#include "r2r/core/worker_cpu_affinity.hpp"
#include "r2r/core/process_cpu_affinity.hpp"
#include "r2r/core/config_loader.hpp"
#include <future>
#include <filesystem>
#include <fstream>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
using namespace r2r::core;
using namespace std::chrono_literals;
namespace {
struct PoolFixture {
    PythonProcessPool& pool = PythonProcessPool::instance();
    std::string old_bin, old_size;
    bool had_bin = false, had_size = false;
    PoolFixture() {
        if (auto* v = std::getenv("R2R_WORKER_BIN")) { had_bin = true; old_bin = v; }
        if (auto* v = std::getenv("R2R_PROCESS_POOL_SIZE")) { had_size = true; old_size = v; }
        ::setenv("R2R_WORKER_BIN", R2R_POOL_TEST_WORKER, 1);
        ::unsetenv("R2R_PROCESS_POOL_SIZE");
    }
    ~PoolFixture() {
        pool.shutdown();
        if (had_bin) ::setenv("R2R_WORKER_BIN", old_bin.c_str(), 1); else ::unsetenv("R2R_WORKER_BIN");
        if (had_size) ::setenv("R2R_PROCESS_POOL_SIZE", old_size.c_str(), 1); else ::unsetenv("R2R_PROCESS_POOL_SIZE");
    }
    PythonTaskResult run(std::string id = "Probe", int ms = 0, std::string env = "", bool fail = false) {
        PythonTaskRequest r;
        r.primitive_id = id; r.environment = env;
        r.params_json = nlohmann::json({{"delay_ms", ms}, {"fail", fail}}).dump();
        return pool.execute(r);
    }
};
template<class F> bool eventually(F check, std::chrono::milliseconds timeout = 4s) {
    auto end = std::chrono::steady_clock::now() + timeout;
    do { if (check()) return true; std::this_thread::sleep_for(10ms); }
    while (std::chrono::steady_clock::now() < end);
    return check();
}
int fd_count() {
    int count = 0;
    for (auto& e : std::filesystem::directory_iterator("/proc/self/fd")) { (void)e; ++count; }
    return count;
}
}
TEST_CASE_METHOD(PoolFixture, "growth obeys its cap and surplus workers retire", "[worker_pool]") {
    REQUIRE(pool.init("/tmp", 1, "{}", {}, 3, 150));
    std::vector<std::future<PythonTaskResult>> jobs;
    for (int i = 0; i < 3; ++i)
        jobs.push_back(std::async(std::launch::async, [&] { return run("Probe", 250); }));
    REQUIRE(eventually([&] { return pool.alive_worker_count() == 3; }));
    std::set<int> pids;
    for (auto& job : jobs) { auto r = job.get(); REQUIRE(r.success); pids.insert(r.data.at("pid").get<int>()); }
    REQUIRE(pids.size() == 3);
    REQUIRE(eventually([&] { return pool.alive_worker_count() == 1; }));
    REQUIRE(run().success); // A retired affinity entry must not break reuse.
}
TEST_CASE_METHOD(PoolFixture, "busy worker survives retirement and cache clear is nonblocking", "[worker_pool]") {
    REQUIRE(pool.init("/tmp", 1, "{}", {}, 3, 100));
    auto busy = std::async(std::launch::async, [&] { return run("Resident", 2300); });
    auto a = std::async(std::launch::async, [&] { return run("A", 200); });
    auto b = std::async(std::launch::async, [&] { return run("B", 200); });
    REQUIRE(eventually([&] { return pool.alive_worker_count() == 3; }));
    auto start = std::chrono::steady_clock::now();
    REQUIRE(pool.clear_all_instances() == -1);
    REQUIRE(std::chrono::steady_clock::now() - start < 200ms);
    REQUIRE(a.get().success); REQUIRE(b.get().success);
    REQUIRE(eventually([&] { return pool.alive_worker_count() == 1; }, 2s));
    REQUIRE(busy.wait_for(0ms) == std::future_status::timeout);
    REQUIRE(busy.get().success);
    REQUIRE(pool.clear_all_instances() == 1);
}
TEST_CASE_METHOD(PoolFixture, "zero idle timeout retains surplus workers", "[worker_pool]") {
    REQUIRE(pool.init("/tmp", 1, "{}", {}, 2, 0));
    auto a = std::async(std::launch::async, [&] { return run("Probe", 200); });
    auto b = std::async(std::launch::async, [&] { return run("Probe", 200); });
    REQUIRE(a.get().success); REQUIRE(b.get().success);
    std::this_thread::sleep_for(1200ms);
    REQUIRE(pool.alive_worker_count() == 2);
}
TEST_CASE_METHOD(PoolFixture, "dead preferred worker is replaced without empty queue access or fd leaks", "[worker_pool]") {
    REQUIRE(pool.init("/tmp", 1, "{}", {}, 1));
    auto first = run(); INFO(first.message); REQUIRE(first.success);
    auto descriptors = fd_count();
    for (int i = 0; i < 5; ++i) {
        int pid = first.data.at("pid"); REQUIRE(::kill(pid, SIGKILL) == 0);
        REQUIRE(eventually([&] {
            siginfo_t status{};
            const int observed = ::waitid(P_PID, pid, &status, WEXITED | WNOHANG | WNOWAIT);
            return (observed == 0 && status.si_pid == pid) || (observed < 0 && errno == ECHILD);
        }, 500ms));
        first = run(); INFO(first.message); REQUIRE(first.success);
    }
    REQUIRE(fd_count() == descriptors);
}
TEST_CASE_METHOD(PoolFixture, "reload grows cancellation slots for baseline and new workers", "[worker_pool]") {
    REQUIRE(pool.init("/tmp", 1, "{}", {}, 1)); REQUIRE(run().success); pool.shutdown();
    REQUIRE(pool.init("/tmp", 1, "{}", {}, 3));
    std::atomic<bool> cancel{false};
    std::vector<std::future<PythonTaskResult>> jobs;
    for (int i = 0; i < 3; ++i) jobs.push_back(std::async(std::launch::async, [&] {
        PythonTaskRequest req; req.primitive_id = "Probe";
        req.params_json = R"({"delay_ms":5000,"cancellable":true})";
        req.cancelled = [&] { return cancel.load(); };
        return pool.execute(req);
    }));
    REQUIRE(eventually([&] { return pool.alive_worker_count() == 3; }));
    // Allow every request to acquire its slot before testing cooperative cancellation.
    std::this_thread::sleep_for(100ms); cancel.store(true);
    for (auto& job : jobs) {
        auto r = job.get(); REQUIRE(r.success); REQUIRE_FALSE(r.killed);
        REQUIRE(r.data.at("attached") == true); REQUIRE(r.data.at("cancelled") == true);
        REQUIRE(r.data.at("cancel_count") == 3);
    }
}
TEST_CASE_METHOD(PoolFixture, "multiple environments share a total cap without losing isolation", "[worker_pool]") {
    std::vector<PoolEnvironment> envs(2); envs[0].name = "a"; envs[1].name = "b";
    REQUIRE_FALSE(pool.init("/tmp", 1, "{}", envs, 2)); // Three baselines cannot fit two slots.
    REQUIRE(pool.init("/tmp", 1, "{}", envs, 4));
    std::vector<std::future<PythonTaskResult>> jobs;
    for (auto env : {"", "a", "b"})
        for (int i = 0; i < 2; ++i) jobs.push_back(std::async(std::launch::async, [&, env] { return run("Probe", 120, env); }));
    std::map<std::string, std::set<int>> pids;
    for (size_t i = 0; i < jobs.size(); ++i) {
        auto r = jobs[i].get(); REQUIRE(r.success);
        pids[i < 2 ? "" : i < 4 ? "a" : "b"].insert(r.data.at("pid").get<int>());
        REQUIRE(pool.alive_worker_count() <= 4);
    }
    std::set<int> seen;
    for (auto& env : pids) for (int pid : env.second) REQUIRE(seen.insert(pid).second);
    REQUIRE_FALSE(run("Probe", 0, "missing").success);
}
TEST_CASE_METHOD(PoolFixture, "shutdown drops cached environments and failed starts clean up", "[worker_pool]") {
    std::vector<PoolEnvironment> envs(1); envs[0].name = "old"; envs[0].pool_size = 1;
    REQUIRE(pool.init("/tmp", 1, "{}", envs, 1, 0, 2));
    REQUIRE(run("Probe", 0, "old").success); pool.shutdown();
    REQUIRE(pool.init("/tmp", 1, "{}", {}, 1));
    REQUIRE_FALSE(run("Probe", 0, "old").success); pool.shutdown();
    ::setenv("R2R_WORKER_BIN", "/no/such/worker", 1);
    REQUIRE_FALSE(pool.init("/tmp", 1, "{}", {}, 1));
    ::setenv("R2R_WORKER_BIN", R2R_POOL_TEST_WORKER, 1);
    REQUIRE(pool.init("/tmp", 1, "{}", {}, 2)); REQUIRE(run().success);
}
TEST_CASE("CPU policy restores inherited mask and never expands it", "[worker_cpu]") {
#ifdef __linux__
    cpu_set_t original; REQUIRE(::sched_getaffinity(0, sizeof(original), &original) == 0);
    WorkerCpuAffinity affinity;
    int first = 0; while (!CPU_ISSET(first, &original)) ++first;
    {
        WorkerCpuAffinityScope scope(affinity);
        affinity.apply({first}, {});
        cpu_set_t current; REQUIRE(::sched_getaffinity(0, sizeof(current), &current) == 0);
        REQUIRE(CPU_COUNT(&current) == 1); REQUIRE(CPU_ISSET(first, &current));
    }
    cpu_set_t restored; REQUIRE(::sched_getaffinity(0, sizeof(restored), &restored) == 0);
    REQUIRE(CPU_EQUAL(&restored, &original));
    REQUIRE_THROWS(affinity.apply({CPU_SETSIZE}, {}));
    std::vector<int> all; for (int i = 0; i < CPU_SETSIZE; ++i) if (CPU_ISSET(i, &original)) all.push_back(i);
    REQUIRE_THROWS(affinity.apply({}, all));
    affinity.apply({}, {});
#endif
}

TEST_CASE_METHOD(PoolFixture, "capacity wait is cancellable without borrowing another environment", "[worker_pool]") {
    std::vector<PoolEnvironment> envs(1); envs[0].name = "other"; envs[0].pool_size = 1;
    REQUIRE(pool.init("/tmp", 1, "{}", envs, 1, 0, 2));
    int other_pid = run("Probe", 0, "other").data.at("pid");
    auto busy = std::async(std::launch::async, [&] { return run("Long", 500); });
    std::this_thread::sleep_for(50ms);
    std::atomic<bool> cancel{false};
    auto waiting = std::async(std::launch::async, [&] {
        PythonTaskRequest req; req.primitive_id = "Waiting"; req.params_json = "{}";
        req.cancelled = [&] { return cancel.load(); }; return pool.execute(req);
    });
    REQUIRE(waiting.wait_for(80ms) == std::future_status::timeout);
    cancel.store(true);
    REQUIRE(waiting.wait_for(250ms) == std::future_status::ready);
    const auto waiting_result=waiting.get();
    REQUIRE_FALSE(waiting_result.success);
    REQUIRE(waiting_result.not_started);
    REQUIRE(pool.alive_worker_count() == 2);
    REQUIRE(run("Probe", 0, "other").data.at("pid") == other_pid);
    REQUIRE(busy.get().success);
}

TEST_CASE("Worker capacity and idle timeout config is validated", "[worker_pool]") {
    char name[] = "/tmp/r2r-worker-config-XXXXXX";
    int fd = ::mkstemp(name); REQUIRE(fd >= 0); ::close(fd);
    struct Cleanup { const char* name; ~Cleanup() { ::unlink(name); } } cleanup{name};
    {
        std::ofstream config(name);
        config << "extensions: {worker_pool_min: 1, worker_pool_max: 4, worker_idle_timeout_ms: 25}\n";
    }
    auto config = RuntimeConfig::load(name);
    REQUIRE(config.extensions.worker_pool_max == 4);
    REQUIRE(config.extensions.worker_idle_timeout_ms == 25);
    for (auto fields : {"worker_pool_min: 4, worker_pool_max: 2", "worker_pool_max: 33",
                        "worker_idle_timeout_ms: -1"}) {
        { std::ofstream out(name); out << "extensions: {" << fields << "}\n"; }
        REQUIRE_THROWS(RuntimeConfig::load(name));
    }
}

TEST_CASE_METHOD(PoolFixture, "preload forwards its step CPU policy", "[worker_pool][worker_cpu]") {
    REQUIRE(pool.init("/tmp", 1, "{}", {}, 1));
    auto r = pool.preload_primitive("Probe", {}, "", {2, 3}, {0});
    REQUIRE(r.success);
    REQUIRE(r.data.at("cpu_cores") == nlohmann::json::array({2, 3}));
    REQUIRE(r.data.at("cpu_exclude") == nlohmann::json::array({0}));
}

TEST_CASE("daemon and Worker CPU config rejects malformed allocations", "[worker_pool][worker_cpu]") {
    char name[] = "/tmp/r2r-cpu-config-XXXXXX";
    int fd = ::mkstemp(name); REQUIRE(fd >= 0); ::close(fd);
    struct Cleanup { const char* name; ~Cleanup() { ::unlink(name); } } cleanup{name};
    for (const auto& field : {std::string("daemon: {cpu_cores: "), std::string("extensions: {worker_cpu_cores: ")}) {
        for (const auto* value : {"null", "true", "0-3", "[true]", "[1.5]", "[-1]", "[1024]", "[1, 1]", "['1']", "[18446744073709551615]"}) {
            { std::ofstream out(name); out << field << value << "}\n"; }
            INFO(field << value);
            REQUIRE_THROWS_AS(RuntimeConfig::load(name), CpuAffinityConfigError);
        }
    }
    { std::ofstream out(name); out << "daemon: {cpu_cores: [1, 0]}\nextensions: {worker_cpu_cores: [3, 2]}\n"; }
    auto config = RuntimeConfig::load(name);
    REQUIRE(config.daemon.cpu_cores == std::vector<int>{0, 1});
    REQUIRE(config.extensions.worker_cpu_cores == std::vector<int>{2, 3});
    { std::ofstream out(name); out << "daemon: {cpu_cores: []}\nextensions: {worker_cpu_cores: []}\n"; }
    config = RuntimeConfig::load(name);
    REQUIRE(config.daemon.cpu_cores.empty());
    REQUIRE(config.extensions.worker_cpu_cores.empty());
}

TEST_CASE_METHOD(PoolFixture, "Worker allocation is independent of daemon threads across growth and replacement", "[worker_pool][worker_cpu]") {
    const auto original = ProcessCpuAffinity::current();
    if (original.size() < 2) { WARN("requires two allowed CPUs"); return; }
    const std::vector<int> daemon_cpus{original.front()}, worker_cpus{original.back()};
    WorkerCpuAffinity restore;
    WorkerCpuAffinityScope scope(restore);
    restore.apply(daemon_cpus, {});
    std::vector<PoolEnvironment> envs(1);
    envs[0].name = "named"; envs[0].pool_size = 1;
    REQUIRE(pool.init("/tmp", 1, "{}", envs, 2, 0, 3, worker_cpus));
    auto check = [&](const PythonTaskResult& result) {
        INFO(result.message); REQUIRE(result.success);
        cpu_set_t actual; const int pid = result.data.at("pid");
        REQUIRE(::sched_getaffinity(pid, sizeof(actual), &actual) == 0);
        REQUIRE(CPU_COUNT(&actual) == 1); REQUIRE(CPU_ISSET(worker_cpus.front(), &actual));
        REQUIRE(ProcessCpuAffinity::current() == daemon_cpus);
        return pid;
    };
    check(run("Named", 0, "named"));
    auto first = std::async(std::launch::async, [&] { return run("First", 250); });
    auto second = std::async(std::launch::async, [&] { return run("Second", 250); });
    REQUIRE(eventually([&] { return pool.alive_worker_count() == 3; }));
    const int pid = check(first.get());
    check(second.get());
    REQUIRE(::kill(pid, SIGKILL) == 0);
    REQUIRE(eventually([&] {
        siginfo_t status{};
        const int observed = ::waitid(P_PID, pid, &status, WEXITED | WNOHANG | WNOWAIT);
        return (observed == 0 && status.si_pid == pid) || (observed < 0 && errno == ECHILD);
    }, 500ms));
    check(run("First"));
    pool.shutdown();
    REQUIRE(pool.init("/tmp", 1, "{}", {}, 1, 0, 1, worker_cpus));
    check(run());
    pool.shutdown();
}

TEST_CASE_METHOD(PoolFixture, "additional residents preserve a Worker for finite steps", "[worker_pool][replicas]") {
    REQUIRE(pool.init("/tmp",2,"{}",{},2));
    auto owner=std::async(std::launch::async,[&] {return run("Owner",1000);});
    REQUIRE(eventually([&] {return pool.resource_workers().size()==2;}));
    // Wait until the owner has acquired its Worker.
    REQUIRE(eventually([&] {
        for(const auto& worker:pool.resource_workers())if(worker.value("busy",false))return true;
        return false;
    }));
    PythonTaskRequest clone;clone.primitive_id="Clone";clone.params_json="{}";
    clone.acquisition_timeout_ms=100;clone.keep_idle_workers=1;
    const auto rejected=pool.execute(clone);
    const auto finite=run("Finite");
    const auto original=owner.get();
    CHECK_FALSE(rejected.success);CHECK(rejected.not_started);
    CHECK(finite.success);CHECK(original.success);
}
