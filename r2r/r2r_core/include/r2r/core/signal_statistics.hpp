#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace r2r::core {

/**
 * Statistical information on individual signals
 */
struct SignalStats {
    std::string signal_name;

    // Count statistics
    std::atomic<uint64_t> emit_count{0};      // Number of Sends
    std::atomic<uint64_t> receive_count{0};   // Number of cases received
    std::atomic<uint64_t> timeout_count{0};   // Timeout
    std::atomic<uint64_t> drop_count{0};      // Discards (in full queue)

    // Delay statistics (miss)
    std::atomic<uint64_t> total_latency_us{0};  // Total delay
    std::atomic<uint64_t> min_latency_us{UINT64_MAX};
    std::atomic<uint64_t> max_latency_us{0};

    // Transfer mode statistics
    std::atomic<uint64_t> shm_count{0};    // Number of shared memory transfers
    std::atomic<uint64_t> zenoh_count{0};  // Zenoh transfer times

    // Timetamp
    std::chrono::steady_clock::time_point first_emit;
    std::chrono::steady_clock::time_point last_emit;
    std::chrono::steady_clock::time_point last_receive;

    SignalStats() = default;
    explicit SignalStats(const std::string& name) : signal_name(name) {
        auto now = std::chrono::steady_clock::now();
        first_emit = now;
        last_emit = now;
        last_receive = now;
    }

    // Disable copy construction and grant
    SignalStats(const SignalStats&) = delete;
    SignalStats& operator=(const SignalStats&) = delete;

    // Enable mobile construction and grant
    SignalStats(SignalStats&& other) noexcept
        : signal_name(std::move(other.signal_name)),
          emit_count(other.emit_count.load()),
          receive_count(other.receive_count.load()),
          timeout_count(other.timeout_count.load()),
          drop_count(other.drop_count.load()),
          total_latency_us(other.total_latency_us.load()),
          min_latency_us(other.min_latency_us.load()),
          max_latency_us(other.max_latency_us.load()),
          shm_count(other.shm_count.load()),
          zenoh_count(other.zenoh_count.load()),
          first_emit(other.first_emit),
          last_emit(other.last_emit),
          last_receive(other.last_receive) {}

    SignalStats& operator=(SignalStats&& other) noexcept {
        if (this != &other) {
            signal_name = std::move(other.signal_name);
            emit_count.store(other.emit_count.load());
            receive_count.store(other.receive_count.load());
            timeout_count.store(other.timeout_count.load());
            drop_count.store(other.drop_count.load());
            total_latency_us.store(other.total_latency_us.load());
            min_latency_us.store(other.min_latency_us.load());
            max_latency_us.store(other.max_latency_us.load());
            shm_count.store(other.shm_count.load());
            zenoh_count.store(other.zenoh_count.load());
            first_emit = other.first_emit;
            last_emit = other.last_emit;
            last_receive = other.last_receive;
        }
        return *this;
    }

    // Calculate average delay
    double avg_latency_us() const {
        uint64_t count = receive_count.load();
        if (count == 0) return 0.0;
        return static_cast<double>(total_latency_us.load()) / count;
    }
};

/**
 * Signal statistics manager
 *
 * Line secure, support multiple Worker and record statistical information
 */
class SignalStatistics {
public:
    static SignalStatistics& instance();

    // Record signal transtasks
    void record_emit(const std::string& signal_name, bool use_shm);

    // Record signal reception
    void record_receive(const std::string& signal_name, uint64_t latency_us, bool from_shm);

    // Record timeout
    void record_timeout(const std::string& signal_name);

    // Record discard
    void record_drop(const std::string& signal_name);

    // Access to statistical information
    SignalStats get_stats(const std::string& signal_name) const;

    // Get statistical information on all signals
    std::vector<SignalStats> get_all_stats() const;

    // Reset Statistical Information
    void reset();
    void reset(const std::string& signal_name);

    // Generate statistical reports (JSON format)
    std::string generate_report() const;

    // Print statistical information to log
    void print_stats() const;

private:
    SignalStatistics() = default;
    ~SignalStatistics() = default;

    SignalStatistics(const SignalStatistics&) = delete;
    SignalStatistics& operator=(const SignalStatistics&) = delete;

    // Get or create a statistical object
    SignalStats* get_or_create_stats(const std::string& signal_name);

    mutable std::mutex mutex_;
    std::unordered_map<std::string, SignalStats> stats_map_;
};

}  // namespace r2r::core
