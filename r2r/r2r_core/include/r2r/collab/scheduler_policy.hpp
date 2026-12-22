#pragma once

#include "r2r/types.hpp"
#include "r2r/core/r2r_context.hpp"
#include <nlohmann/json.hpp>
#include <string>
#include <vector>
#include <functional>
#include <map>

namespace r2r::collab {

// Outcome of competitive decision-making
struct PolicyDecision {
    double score = 0.0;
    std::string selected_impl;
    std::string selected_profile;
    nlohmann::json metadata;
};

class ISchedulerPolicy {
public:
    virtual ~ISchedulerPolicy() = default;

    virtual std::string name() const = 0;
    virtual bool init(const nlohmann::json& config) = 0;
    virtual void feedback(const std::string& task_id, double actual_cost, bool success) {}

    // Mono-evaluation
    virtual PolicyDecision evaluate(
        const TaskRequest& task,
        const r2r::ResourceStatus& hardware_status,
        const r2r::LinkState& network_status,
        const r2r::core::R2RContext& context
    ) = 0;

    // [ Core Change ] Oracle now returns to full PolicyDecision, not just double
    using BidOracle = std::function<PolicyDecision(const TaskRequest& req, const PeerNode& node)>;

    // Alliance assessment
    virtual AuctionResult evaluate_coalition(
        const TaskRequest& base_req,
        const std::vector<std::string>& anchors,
        const std::map<std::string, std::map<std::string, std::string>>& anchor_constraints,
        const std::vector<PeerNode>& candidates,
        int required_actors,
        const r2r::core::R2RContext& ctx,
        BidOracle ask_bid // [Modified] uses the new Oracle signature
    ) {
        return AuctionResult{false};
    }
};

typedef ISchedulerPolicy* (*CreatePolicyFunc)();
typedef void (*DestroyPolicyFunc)(ISchedulerPolicy*);

} // namespace r2r::collab
