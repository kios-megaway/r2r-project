#pragma once
#include <chrono>
#include <atomic>
#include <functional>

namespace r2r::core {
// Scope lives on a bounded RPC worker, NOT a Zenoh receiver. Propagate the
// absolute deadline into callbacks before any execution moves to another thread.
struct RpcExecutionScope {
    using Clock = std::chrono::steady_clock;
    inline static thread_local Clock::time_point deadline = Clock::time_point::max();
    inline static thread_local const std::atomic<bool>* stopped = nullptr;
    Clock::time_point previous;
    const std::atomic<bool>* previous_stop;
    RpcExecutionScope(Clock::time_point value, const std::atomic<bool>* stop)
        : previous(deadline), previous_stop(stopped) { deadline = value; stopped = stop; }
    ~RpcExecutionScope() { deadline = previous; stopped = previous_stop; }
    static std::function<bool()> cancellation() {
        auto d = deadline; auto s = stopped;
        return [d, s] { return Clock::now() >= d || (s && !s->load()); };
    }
};
} // namespace r2r::core
