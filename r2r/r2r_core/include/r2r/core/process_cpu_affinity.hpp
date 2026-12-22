#pragma once

#include "r2r/core/cpu_affinity_policy.hpp"
#include <cerrno>
#include <cstring>
#ifdef __linux__
#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace r2r::core {

struct ProcessCpuAffinity {
#ifdef __linux__
    static cpu_set_t mask(const std::vector<int>& cores) {
        cpu_set_t result;
        CPU_ZERO(&result);
        for (int core : cores) {
            if (core < 0 || core >= CPU_SETSIZE || CPU_ISSET(core, &result))
                throw std::invalid_argument("CPU allocation requires distinct integer CPU IDs in 0..1023");
            CPU_SET(core, &result);
        }
        return result;
    }
#endif
    static std::vector<int> current() {
        std::vector<int> cores;
#ifdef __linux__
        cpu_set_t allocation;
        if (::sched_getaffinity(0, sizeof(allocation), &allocation) != 0)
            fail("Cannot read process CPU allocation");
        for (int core = 0; core < CPU_SETSIZE; ++core)
            if (CPU_ISSET(core, &allocation)) cores.push_back(core);
#endif
        return cores;
    }

    static void set_current(const std::vector<int>& cores) {
        if (cores.empty()) return;
#ifdef __linux__
        const auto requested = mask(cores);
        if (::sched_setaffinity(0, sizeof(requested), &requested) != 0)
            fail("Cannot apply CPU allocation (check cpuset and online CPUs)");
        cpu_set_t actual;
        if (::sched_getaffinity(0, sizeof(actual), &actual) != 0)
            fail("Cannot verify process CPU allocation");
        if (!CPU_EQUAL(&requested, &actual))
            throw std::invalid_argument("CPU allocation contains unavailable CPUs (offline or excluded by cpuset)");
#else
        throw std::runtime_error("CPU affinity is only supported on Linux");
#endif
    }

    static void validate(const std::vector<int>& cores) {
        if (cores.empty()) return;
#ifdef __linux__
        const auto requested = mask(cores);
        // Probe in a child so daemon threads keep their own allocation during reload.
        const pid_t child = ::fork();
        if (child < 0) fail("Cannot validate CPU allocation");
        if (child == 0) {
            cpu_set_t actual;
            if (::sched_setaffinity(0, sizeof(requested), &requested) != 0) _exit(1);
            if (::sched_getaffinity(0, sizeof(actual), &actual) != 0) _exit(2);
            _exit(CPU_EQUAL(&requested, &actual) ? 0 : 3);
        }
        int status = 0;
        pid_t waited;
        do { waited = ::waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
        if (waited < 0) fail("Cannot collect CPU allocation validation");
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            throw std::invalid_argument("CPU allocation contains unavailable CPUs (check cpuset, online CPUs and permissions)");
#else
        throw std::runtime_error("CPU affinity is only supported on Linux");
#endif
    }
private:
    [[noreturn]] static void fail(const char* operation) {
        throw std::runtime_error(std::string(operation) + ": " + std::strerror(errno));
    }
};

} // namespace r2r::core
