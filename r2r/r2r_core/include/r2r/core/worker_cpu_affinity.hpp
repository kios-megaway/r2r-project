#pragma once

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <stdexcept>
#include <memory>
#include <string>
#include <vector>
#ifdef __linux__
#include <dirent.h>
#include <sched.h>
#include <unistd.h>
#endif

namespace r2r::core {
// A Worker owns the CPU policy of ALL its threads (including cached model and
// transport threads). This is cooperative scheduling, not an OS security boundary:
// code that deliberately changes its own affinity needs external cpuset isolation.
class WorkerCpuAffinity {
public:
    WorkerCpuAffinity() {
#ifdef __linux__
        if (::sched_getaffinity(0, sizeof(baseline_), &baseline_) != 0)
            fail("Cannot read Worker startup CPU affinity");
#endif
    }
    void apply(const std::vector<int>& cores, const std::vector<int>& excluded) const {
#ifdef __linux__
        cpu_set_t selected = available();
        if (!cores.empty()) {
            cpu_set_t requested;
            CPU_ZERO(&requested);
            for (int core : cores) {
                if (core < 0 || core >= CPU_SETSIZE || !CPU_ISSET(core, &selected))
                    throw std::invalid_argument("Requested CPU is outside the Worker's currently allowed startup CPUs");
                CPU_SET(core, &requested);
            }
            selected = requested;
        } else {
            for (int core : excluded) {
                if (core < 0 || core >= CPU_SETSIZE)
                    throw std::invalid_argument("Invalid CPU exclusion");
                CPU_CLR(core, &selected);
            }
        }
        if (CPU_COUNT(&selected) == 0) throw std::invalid_argument("CPU affinity leaves no usable cores");
        set_all_threads(selected);
#else
        if (!cores.empty() || !excluded.empty())
            throw std::runtime_error("CPU affinity is only supported on Linux");
#endif
    }
    bool restore() const noexcept {
        try {
#ifdef __linux__
            set_all_threads(available());
#endif
            return true;
        } catch (...) { return false; }
    }
private:
#ifdef __linux__
    [[noreturn]] static void fail(const char* operation) {
        throw std::runtime_error(std::string(operation) + ": " + std::strerror(errno));
    }
    cpu_set_t available() const {
        // The kernel intersects startup CPUs with the current cpuset and online
        // CPUs. Probe that intersection at every boundary, never the last task's
        // mask, and never expand beyond the startup allocation.
        if (::sched_setaffinity(0, sizeof(baseline_), &baseline_) != 0)
            fail("Cannot restore Worker startup CPU allocation");
        cpu_set_t current;
        if (::sched_getaffinity(0, sizeof(current), &current) != 0)
            fail("Cannot read current Worker CPU allocation");
        return current;
    }
    static std::vector<pid_t> threads() {
        DIR* directory = ::opendir("/proc/self/task");
        if (!directory) fail("Cannot enumerate Worker threads");
        std::unique_ptr<DIR, int(*)(DIR*)> owner(directory, ::closedir);
        std::vector<pid_t> ids;
        errno = 0;
        while (auto* entry = ::readdir(directory)) {
            if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
            ids.push_back(static_cast<pid_t>(std::strtol(entry->d_name, nullptr, 10)));
        }
        if (errno != 0) fail("Cannot read Worker thread directory");
        std::sort(ids.begin(), ids.end());
        if (ids.empty()) throw std::runtime_error("Cannot find Worker owner thread");
        return ids;
    }
    static bool set_one(pid_t tid, const cpu_set_t& mask) {
        if (::sched_setaffinity(tid, sizeof(mask), &mask) == 0) return true;
        if (errno == ESRCH) return false; // A thread may exit between enumeration and binding.
        fail("Cannot set Worker thread CPU affinity");
    }
    static bool matches(pid_t tid, const cpu_set_t& mask) {
        cpu_set_t actual;
        if (::sched_getaffinity(tid, sizeof(actual), &actual) != 0) {
            if (errno == ESRCH) return true;
            fail("Cannot verify Worker thread CPU affinity");
        }
        return CPU_EQUAL(&actual, &mask);
    }
    static void set_all_threads(const cpu_set_t& mask) {
        // Set the creator/owner first, then converge over existing and concurrently
        // created threads. Once all parents are bound, their new threads inherit
        // the same mask. Bounded convergence fails closed instead of claiming success.
        set_one(0, mask);
        for (int pass = 0; pass < 16; ++pass) {
            auto before = threads();
            for (pid_t tid : before) set_one(tid, mask);
            auto after = threads();
            bool verified = before == after;
            for (pid_t tid : after) if (!matches(tid, mask)) verified = false;
            if (verified) return;
        }
        throw std::runtime_error("Worker CPU policy could not converge over its threads");
    }
    cpu_set_t baseline_{};
#endif
};

class WorkerCpuAffinityScope {
public:
    explicit WorkerCpuAffinityScope(const WorkerCpuAffinity& affinity) : affinity_(affinity) {}
    ~WorkerCpuAffinityScope() { if (active_) affinity_.restore(); }
    bool restore() noexcept { active_ = false; return affinity_.restore(); }
private:
    const WorkerCpuAffinity& affinity_;
    bool active_ = true;
};
} // namespace r2r::core
