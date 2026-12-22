#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace r2r::scheduling {
enum class InstanceState { Loading, Ready, Draining, Paused };

struct RouteCandidate {
    std::string instance_id;
    std::string service_key;
    InstanceState state = InstanceState::Loading;
    bool contract_eligible = false;
    double network_ms = std::numeric_limits<double>::infinity();
    double queue_ms = 0;
    double execution_ms = 0;
};
struct RouteResult {
    std::string instance_id;
    double completion_ms = std::numeric_limits<double>::infinity();
    bool deadline_risk = true;
    std::string reason = "NO_READY_INSTANCE";
};

// Hard eligibility is computed by the existing admission checks. A temporarily
// unavailable affinity owner causes waiting, never an implicit rebind.
inline RouteResult route_request(const std::string& service_key,
                                const std::optional<std::string>& affinity_owner,
                                double remaining_deadline_ms,
                                const std::vector<RouteCandidate>& candidates) {
    RouteResult result;
    if (!std::isfinite(remaining_deadline_ms) || remaining_deadline_ms <= 0) {
        result.reason = "DEADLINE_EXPIRED";
        return result;
    }
    for (const auto& candidate : candidates) {
        if (candidate.service_key != service_key || !candidate.contract_eligible ||
            candidate.state != InstanceState::Ready ||
            (affinity_owner && candidate.instance_id != *affinity_owner)) continue;
        if (!std::isfinite(candidate.network_ms) || candidate.network_ms < 0 ||
            !std::isfinite(candidate.queue_ms) || candidate.queue_ms < 0 ||
            !std::isfinite(candidate.execution_ms) || candidate.execution_ms <= 0) continue;
        const double ect = (affinity_owner ? candidate.network_ms+candidate.queue_ms :
                            std::max(candidate.network_ms,candidate.queue_ms))+candidate.execution_ms;
        if (ect < result.completion_ms ||
            (ect == result.completion_ms && candidate.instance_id < result.instance_id)) {
            result.instance_id = candidate.instance_id;
            result.completion_ms = ect;
        }
    }
    if (!result.instance_id.empty()) {
        result.deadline_risk = result.completion_ms > remaining_deadline_ms;
        result.reason = result.deadline_risk ? "DEADLINE_RISK" : "READY";
    } else if (affinity_owner) result.reason = "AFFINITY_UNAVAILABLE";
    return result;
}
}  // namespace r2r::scheduling
