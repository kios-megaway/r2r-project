#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace r2r::core {
// Fixed worker count and bounded queue. Never runs work on the submitting (RX)
// thread; stop drops queued closures, then joins in-flight work before teardown.
class BoundedExecutor {
public:
    BoundedExecutor(size_t threads, size_t capacity) : capacity_(capacity) {
        try {
            for (size_t i = 0; i < threads; ++i) workers_.emplace_back([this] {
                for (;;) {
                    std::function<void()> job;
                    {
                        std::unique_lock<std::mutex> lock(mutex_);
                        cv_.wait(lock, [this] { return stopped_ || !jobs_.empty(); });
                        if (stopped_) return;
                        job = std::move(jobs_.front()); jobs_.pop();
                    }
                    try { job(); } catch (...) { /* individual request failure */ }
                }
            });
        } catch (...) { stop(); throw; }
    }
    ~BoundedExecutor() { stop(); }
    BoundedExecutor(const BoundedExecutor&) = delete;
    BoundedExecutor& operator=(const BoundedExecutor&) = delete;
    bool submit(std::function<void()> job) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || jobs_.size() >= capacity_) return false;
        jobs_.push(std::move(job)); cv_.notify_one(); return true;
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopped_ = true;
            std::queue<std::function<void()>> empty; jobs_.swap(empty);
        }
        cv_.notify_all();
        for (auto& worker : workers_) if (worker.joinable()) worker.join();
    }
private:
    size_t capacity_;
    bool stopped_ = false;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::queue<std::function<void()>> jobs_;
    std::vector<std::thread> workers_;
};
} // namespace r2r::core
