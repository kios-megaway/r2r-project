#pragma once

#include "r2r/scheduling/online_profiler.hpp"
#include "r2r/types.hpp"
#include <chrono>
#include <map>
#include <cstdint>
#include <mutex>
#include <nlohmann/json.hpp>

namespace r2r::scheduling {
inline Features resource_features(const ResourceStatus& status, size_t concurrent) {
    auto ratio=[](double n){return std::isfinite(n)?std::clamp(n,0.0,1.0):0.0;};
    double gpu = 0;
    for (const auto& [name, value] : status.xpu_utilization)
        if (std::isfinite(value)) gpu = std::max(gpu, ratio(value));
    Features features;
    // Memory occupancy is an observable proxy, not a measured memory bandwidth.
    features << gpu, ratio(status.vram_usage),
        ratio(status.cpu_usage),
        double(concurrent ? concurrent - 1 : 0), (std::isfinite(status.temperature_c)?std::max(0.0,status.temperature_c-75):0.0);
    return features;
}

class RuntimeProfiles {
public:
    std::string begin(const std::string& reference, const std::string& environment,
                      const nlohmann::json& contract, const ResourceStatus& resources,
                      Features& features) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string key = nlohmann::json::array({reference, environment, contract}).dump();
        if (!profiles_.count(key) && profiles_.size() >= 4096)
            return {};
        features = resource_features(resources, ++active_);
        profiles_[key].active++;
        return key;
    }
    void finish(const std::string& key, const Features& features, double execution_ms, bool success) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = profiles_.find(key);
        if (it == profiles_.end()) return;
        if (it->second.active) { --it->second.active; --active_; }
        if (!success || !std::isfinite(execution_ms) || execution_ms <= 0) {
            ++it->second.failed;
            return;
        }
        if (!profiler_.contains(key)) profiler_.anchor(key, execution_ms);
        profiler_.observe(key, features, execution_ms);
        it->second.latest = profiler_.predict(key, features);
        it->second.observed_ms = execution_ms;
        it->second.updated_at = std::chrono::steady_clock::now();
    }
    Prediction predict(const std::string& reference, const std::string& environment,
                       const nlohmann::json& contract, const ResourceStatus& resources) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto key=nlohmann::json::array({reference,environment,contract}).dump();
        const auto it=profiles_.find(key);
        if(it==profiles_.end() || !it->second.latest.samples ||
           std::chrono::steady_clock::now()-it->second.updated_at>std::chrono::seconds(60))return {};
        return profiler_.predict(key,resource_features(resources,active_+1));
    }
    nlohmann::json snapshot(size_t offset=0,size_t limit=64) const {
        if(!limit || limit>256)throw std::invalid_argument("Profile limit must be between 1 and 256");
        std::lock_guard<std::mutex> lock(mutex_);
        auto records = nlohmann::json::array();
        const auto now = std::chrono::steady_clock::now();
        size_t index=0;
        for (const auto& [key, item] : profiles_) {
            if(index++<offset)continue;
            if(records.size()>=limit)break;
            const auto identity = nlohmann::json::parse(key);
            records.push_back({{"primitive", identity[0]}, {"environment", identity[1]}, {"contract", identity[2]},
                {"active", item.active}, {"failed_samples", item.failed}, {"samples", item.latest.samples},
                {"mean_ms", item.latest.samples ? nlohmann::json(item.latest.mean_ms) : nlohmann::json()},
                {"upper_ms", item.latest.samples ? nlohmann::json(item.latest.upper_ms) : nlohmann::json()},
                {"sigma_ms", item.latest.samples ? nlohmann::json(item.latest.sigma_ms) : nlohmann::json()},
                {"last_execution_ms", item.latest.samples ? nlohmann::json(item.observed_ms) : nlohmann::json()},
                {"sample_age_ms", item.latest.samples ? nlohmann::json(std::chrono::duration_cast<std::chrono::milliseconds>(now-item.updated_at).count()) : nlohmann::json()}});
        }
        return {{"schema_version", "r2r.scheduler.profiles.v1"}, {"source", "worker_handler"},
            {"anchor_source", "first_successful_invocation"}, {"prediction_ttl_ms", 60000},
            {"features", {"xpu_utilization", "vram_occupancy_proxy", "cpu_utilization", "concurrent_invocations", "thermal_excess"}},
            {"active", active_}, {"profiles", records}, {"total",profiles_.size()},
            {"offset",offset}, {"next_offset",std::min(offset,profiles_.size())+records.size()},
            {"has_more",std::min(offset,profiles_.size())+records.size()<profiles_.size()}};
    }
private:
    struct Profile {
        size_t active = 0;
        uint64_t failed = 0;
        double observed_ms = 0;
        Prediction latest;
        std::chrono::steady_clock::time_point updated_at;
    };
    mutable std::mutex mutex_;
    size_t active_ = 0;
    OnlineProfiler profiler_;
    std::map<std::string, Profile> profiles_;
};
}  // namespace r2r::scheduling
