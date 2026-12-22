#pragma once

#include "r2r/types.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <array>

namespace r2r::transport {

// Call under the owning peer mutex. Probe failures describe RPC availability,
// including queueing and timeouts; they are not physical packet-loss counters.
class LinkMetrics {
public:
    using Clock = std::chrono::steady_clock;
    void probe(bool success, double rtt_ms, std::string error, Clock::time_point now) {
        if(success && (!std::isfinite(rtt_ms) || rtt_ms<0)) {success=false;error="Invalid RTT sample";}
        attempts_[samples_ % attempts_.size()] = success;
        ++samples_;
        last_probe_ = now;
        error_ = std::move(error);
        if (success) {
            if (has_rtt_) {
                jitter_ = .8 * jitter_ + .2 * std::abs(rtt_ms - previous_rtt_);
                rtt_ = .8 * rtt_ + .2 * rtt_ms;
            } else rtt_ = rtt_ms;
            previous_rtt_ = rtt_ms;
            has_rtt_ = true;
            last_success_ = now;
        }
    }
    void transfer(uint64_t bytes, double seconds, Clock::time_point now,
                  std::string source = "transfer") {
        if (!bytes || !std::isfinite(seconds) || seconds <= 0) return;
        const double mbps = double(bytes) * 8.0 / seconds / 1e6;
        if(!std::isfinite(mbps))return;
        if (has_throughput_) {
            const double delta = mbps - throughput_;
            throughput_var_ = .8 * throughput_var_ + .2 * delta * delta;
            throughput_ = .8 * throughput_ + .2 * mbps;
        } else {
            throughput_ = mbps;
            throughput_var_ = 0.0;
        }
        has_throughput_ = true;
        last_transfer_ = now;
        last_throughput_source_ = std::move(source);
    }
    bool needs_probe(Clock::time_point now, int64_t stale_ms, int64_t min_cooldown_ms = 500) const {
        auto age_ms = [now](Clock::time_point point) {
            return std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(now - point).count());
        };
        if (samples_ > 0 && age_ms(last_probe_) < min_cooldown_ms) return false;
        if (!has_rtt_) return true;
        return age_ms(last_success_) > stale_ms;
    }
    LinkState snapshot(Clock::time_point now, int64_t freshness_ms) const {
        LinkState result;
        auto age = [now](Clock::time_point point) {
            return std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(now - point).count());
        };
        result.probe_samples = samples_;
        result.sample_age_ms = has_rtt_ ? age(last_success_) : -1;
        result.probe_age_ms = samples_ ? age(last_probe_) : -1;
        result.measured = has_rtt_ && result.sample_age_ms <= freshness_ms;
        result.rtt_ms = rtt_;
        result.jitter_ms = jitter_;
        result.last_probe_error = error_;
        const auto attempts = static_cast<size_t>(std::min<uint64_t>(samples_, attempts_.size()));
        if (attempts)
            result.packet_loss_rate = double(std::count(attempts_.begin(), attempts_.begin() + attempts, false)) / attempts;
        result.throughput_age_ms = has_throughput_ ? age(last_transfer_) : -1;
        result.bandwidth_measured = has_throughput_ && result.throughput_age_ms <= 60000;
        if (has_throughput_) {
            result.bandwidth_mbps = throughput_;
            result.bandwidth_std_mbps = std::sqrt(std::max(0.0, throughput_var_));
        }
        return result;
    }
    Clock::time_point last_probe() const { return last_probe_; }
    const std::string& last_throughput_source() const { return last_throughput_source_; }
private:
    std::array<bool, 32> attempts_{};
    uint64_t samples_ = 0;
    bool has_rtt_ = false, has_throughput_ = false;
    double rtt_ = 0, previous_rtt_ = 0, jitter_ = 0, throughput_ = 0, throughput_var_ = 0;
    Clock::time_point last_probe_{}, last_success_{}, last_transfer_{};
    std::string error_;
    std::string last_throughput_source_{"file_transfer"};
};

inline nlohmann::json link_status_json(const LinkState& link, int64_t freshness_ms,
                                       const std::string& throughput_source = "all_channels") {
    using nlohmann::json;
    const bool loss_known = link.probe_samples && link.probe_age_ms >= 0 && link.probe_age_ms <= freshness_ms;
    return {{"measured", link.measured}, {"bandwidth_measured", link.bandwidth_measured},
        {"rtt_ms", link.measured ? json(link.rtt_ms) : json(nullptr)},
        {"jitter_ms", link.measured ? json(link.jitter_ms) : json(nullptr)},
        {"probe_loss_rate", loss_known ? json(link.packet_loss_rate) : json(nullptr)},
        {"throughput_mbps", link.bandwidth_measured ? json(link.bandwidth_mbps) : json(nullptr)},
        {"throughput_std_mbps", link.bandwidth_measured ? json(link.bandwidth_std_mbps) : json(nullptr)},
        {"probe_samples", link.probe_samples}, {"sample_age_ms", link.sample_age_ms},
        {"probe_age_ms", link.probe_age_ms}, {"throughput_age_ms", link.throughput_age_ms},
        {"last_error", link.last_probe_error}, {"latency_source", "zenoh_rpc"},
        {"loss_source", "probe_failure_window"}, {"throughput_source", throughput_source}};
}
} // namespace r2r::transport
