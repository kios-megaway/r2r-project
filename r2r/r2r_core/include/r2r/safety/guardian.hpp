#pragma once
#include "r2r/types.hpp"
#include <chrono>

namespace r2r::core {

enum class SafetyLevel { SAFE, WARNING, CRITICAL_STOP };

struct GuardianConfig {
    double max_mahalanobis_dist = 3.0;
    double heartbeat_timeout_s = 0.5;
    double min_battery_soc = 0.1;
};

class Guardian {
public:
    explicit Guardian(const GuardianConfig& config);
    void feed_watchdog();
    SafetyLevel check_vital_signs(const ResourceStatus& status);
    bool validate_observation(const SceneNode& node); // L2 Melting

private:
    GuardianConfig config_;
    std::chrono::steady_clock::time_point last_heartbeat_;
};

} // namespace r2r::core
