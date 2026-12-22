#include "r2r/safety/guardian.hpp"
#include <spdlog/spdlog.h>

namespace r2r::core {

Guardian::Guardian(const GuardianConfig& config)
    : config_(config), last_heartbeat_(std::chrono::steady_clock::now()) {}

void Guardian::feed_watchdog() {
    last_heartbeat_ = std::chrono::steady_clock::now();
}

SafetyLevel Guardian::check_vital_signs(const ResourceStatus& status) {
    auto now = std::chrono::steady_clock::now();
    std::chrono::duration<double> elapsed = now - last_heartbeat_;

    if (elapsed.count() > config_.heartbeat_timeout_s) return SafetyLevel::CRITICAL_STOP;
    if (status.battery_soc_known() && status.battery_soc < config_.min_battery_soc) return SafetyLevel::WARNING;
    return SafetyLevel::SAFE;
}

bool Guardian::validate_observation(const SceneNode& node) {
    // Simple realization: checking whether the differences are too large
    if (node.pose.covariance.trace() > 100.0) return false;
    return true;
}

} // namespace r2r::core
