#include "r2r/core/signal_statistics.hpp"

#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>

#include <iomanip>
#include <sstream>

namespace r2r::core {

SignalStatistics& SignalStatistics::instance() {
    static SignalStatistics instance;
    return instance;
}

SignalStats* SignalStatistics::get_or_create_stats(const std::string& signal_name) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = stats_map_.find(signal_name);
    if (it == stats_map_.end()) {
        it = stats_map_.emplace(signal_name, SignalStats(signal_name)).first;
    }

    return &it->second;
}

void SignalStatistics::record_emit(const std::string& signal_name, bool use_shm) {
    auto* stats = get_or_create_stats(signal_name);

    stats->emit_count.fetch_add(1, std::memory_order_relaxed);
    stats->last_emit = std::chrono::steady_clock::now();

    if (use_shm) {
        stats->shm_count.fetch_add(1, std::memory_order_relaxed);
    } else {
        stats->zenoh_count.fetch_add(1, std::memory_order_relaxed);
    }
}

void SignalStatistics::record_receive(const std::string& signal_name,
                                      uint64_t latency_us,
                                      bool from_shm) {
    auto* stats = get_or_create_stats(signal_name);

    stats->receive_count.fetch_add(1, std::memory_order_relaxed);
    stats->total_latency_us.fetch_add(latency_us, std::memory_order_relaxed);
    stats->last_receive = std::chrono::steady_clock::now();

    // Maximum delay in updating minimum /
    uint64_t current_min = stats->min_latency_us.load(std::memory_order_relaxed);
    while (latency_us < current_min) {
        if (stats->min_latency_us.compare_exchange_weak(current_min, latency_us,
                                                         std::memory_order_relaxed)) {
            break;
        }
    }

    uint64_t current_max = stats->max_latency_us.load(std::memory_order_relaxed);
    while (latency_us > current_max) {
        if (stats->max_latency_us.compare_exchange_weak(current_max, latency_us,
                                                         std::memory_order_relaxed)) {
            break;
        }
    }

    if (from_shm) {
        stats->shm_count.fetch_add(1, std::memory_order_relaxed);
    } else {
        stats->zenoh_count.fetch_add(1, std::memory_order_relaxed);
    }
}

void SignalStatistics::record_timeout(const std::string& signal_name) {
    auto* stats = get_or_create_stats(signal_name);
    stats->timeout_count.fetch_add(1, std::memory_order_relaxed);
}

void SignalStatistics::record_drop(const std::string& signal_name) {
    auto* stats = get_or_create_stats(signal_name);
    stats->drop_count.fetch_add(1, std::memory_order_relaxed);
}

SignalStats SignalStatistics::get_stats(const std::string& signal_name) const {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = stats_map_.find(signal_name);
    if (it != stats_map_.end()) {
        // Manually copy every field (because atomic cannot copy)
        const auto& src = it->second;
        SignalStats result(signal_name);

        result.emit_count.store(src.emit_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        result.receive_count.store(src.receive_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        result.timeout_count.store(src.timeout_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        result.drop_count.store(src.drop_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        result.total_latency_us.store(src.total_latency_us.load(std::memory_order_relaxed), std::memory_order_relaxed);
        result.min_latency_us.store(src.min_latency_us.load(std::memory_order_relaxed), std::memory_order_relaxed);
        result.max_latency_us.store(src.max_latency_us.load(std::memory_order_relaxed), std::memory_order_relaxed);
        result.shm_count.store(src.shm_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        result.zenoh_count.store(src.zenoh_count.load(std::memory_order_relaxed), std::memory_order_relaxed);

        result.first_emit = src.first_emit;
        result.last_emit = src.last_emit;
        result.last_receive = src.last_receive;

        return result;
    }

    return SignalStats(signal_name);
}

std::vector<SignalStats> SignalStatistics::get_all_stats() const {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<SignalStats> result;
    result.reserve(stats_map_.size());

    for (const auto& [name, src] : stats_map_) {
        // Manually copy every field
        SignalStats stats(name);

        stats.emit_count.store(src.emit_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        stats.receive_count.store(src.receive_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        stats.timeout_count.store(src.timeout_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        stats.drop_count.store(src.drop_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        stats.total_latency_us.store(src.total_latency_us.load(std::memory_order_relaxed), std::memory_order_relaxed);
        stats.min_latency_us.store(src.min_latency_us.load(std::memory_order_relaxed), std::memory_order_relaxed);
        stats.max_latency_us.store(src.max_latency_us.load(std::memory_order_relaxed), std::memory_order_relaxed);
        stats.shm_count.store(src.shm_count.load(std::memory_order_relaxed), std::memory_order_relaxed);
        stats.zenoh_count.store(src.zenoh_count.load(std::memory_order_relaxed), std::memory_order_relaxed);

        stats.first_emit = src.first_emit;
        stats.last_emit = src.last_emit;
        stats.last_receive = src.last_receive;

        result.push_back(std::move(stats));
    }

    return result;
}

void SignalStatistics::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    stats_map_.clear();
    spdlog::info("[SignalStats] All statistics reset");
}

void SignalStatistics::reset(const std::string& signal_name) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = stats_map_.find(signal_name);
    if (it != stats_map_.end()) {
        stats_map_.erase(it);
        spdlog::info("[SignalStats] Statistics reset for signal '{}'", signal_name);
    }
}

std::string SignalStatistics::generate_report() const {
    std::lock_guard<std::mutex> lock(mutex_);

    nlohmann::json report = nlohmann::json::object();
    report["timestamp"] = std::chrono::system_clock::now().time_since_epoch().count();
    report["signal_count"] = stats_map_.size();

    nlohmann::json signals = nlohmann::json::array();

    for (const auto& [name, stats] : stats_map_) {
        nlohmann::json signal_json;
        signal_json["name"] = name;
        signal_json["emit_count"] = stats.emit_count.load();
        signal_json["receive_count"] = stats.receive_count.load();
        signal_json["timeout_count"] = stats.timeout_count.load();
        signal_json["drop_count"] = stats.drop_count.load();

        // Delay statistics
        signal_json["latency"] = {
            {"avg_us", stats.avg_latency_us()},
            {"min_us", stats.min_latency_us.load()},
            {"max_us", stats.max_latency_us.load()}
        };

        // Transfer mode statistics
        uint64_t shm = stats.shm_count.load();
        uint64_t zenoh = stats.zenoh_count.load();
        uint64_t total = shm + zenoh;

        signal_json["transport"] = {
            {"shm_count", shm},
            {"zenoh_count", zenoh},
            {"shm_ratio", total > 0 ? (double)shm / total : 0.0}
        };

        signals.push_back(signal_json);
    }

    report["signals"] = signals;

    return report.dump(2);
}

void SignalStatistics::print_stats() const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (stats_map_.empty()) {
        spdlog::info("[SignalStats] No signal statistics recorded");
        return;
    }

    spdlog::info("[SignalStats] ==================== Signal Statistics ====================");
    spdlog::info("[SignalStats] Total signals tracked: {}", stats_map_.size());
    spdlog::info("[SignalStats]");

    for (const auto& [name, stats] : stats_map_) {
        uint64_t emit = stats.emit_count.load();
        uint64_t recv = stats.receive_count.load();
        uint64_t timeout = stats.timeout_count.load();
        uint64_t drop = stats.drop_count.load();
        uint64_t shm = stats.shm_count.load();
        uint64_t zenoh = stats.zenoh_count.load();

        spdlog::info("[SignalStats] Signal: '{}'", name);
        spdlog::info("[SignalStats]   Emit: {}, Receive: {}, Timeout: {}, Drop: {}",
                     emit, recv, timeout, drop);

        if (recv > 0) {
            double avg = stats.avg_latency_us();
            uint64_t min = stats.min_latency_us.load();
            uint64_t max = stats.max_latency_us.load();

            spdlog::info("[SignalStats]   Latency: avg={:.2f}us, min={}us, max={}us",
                         avg, min == UINT64_MAX ? 0 : min, max);
        }

        uint64_t total = shm + zenoh;
        if (total > 0) {
            double shm_ratio = (double)shm / total * 100.0;
            spdlog::info("[SignalStats]   Transport: SHM={} ({:.1f}%), Zenoh={} ({:.1f}%)",
                         shm, shm_ratio, zenoh, 100.0 - shm_ratio);
        }

        spdlog::info("[SignalStats]");
    }

    spdlog::info("[SignalStats] ============================================================");
}

}  // namespace r2r::core
