#pragma once

#include "r2r/core/r2r_context.hpp"
#include "r2r/collab/scheduler_policy.hpp"
#include "r2r/types.hpp"
#include <vector>
#include <functional>
#include <optional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <mutex>

namespace r2r::collab {

// [ has removed ] BidResult ( from the types.hpp definition of )

enum class CoalitionPolicy { STANDARD, FORCE_DISTINCT, PREFER_LOCAL };

class CollaborationManager {
public:
    using PeerLookup = std::function<std::vector<PeerNode>()>;
    using BidSender = std::function<std::optional<BidResult>(const std::string&, int, const TaskRequest&)>;
    using LinkStatusProvider = std::function<std::optional<r2r::LinkState>(const std::string& peer_uid)>;

    explicit CollaborationManager(r2r::core::R2RContext& context,
                                  std::shared_ptr<ISchedulerPolicy> policy = nullptr);

    void switch_policy(std::shared_ptr<ISchedulerPolicy> new_policy);
    void submit_feedback(const std::string& task_id, double cost, bool success);

    void set_peer_lookup(PeerLookup pl) { peer_lookup_ = pl; }
    void set_bid_sender(BidSender bs) { bid_sender_ = bs; }
    void set_link_status_provider(LinkStatusProvider lsp) { link_provider_ = lsp; }

    void set_local_info(const std::string& ip, int port) { local_ip_ = ip; local_port_ = port; }

    void set_silent_threshold(double threshold) { silent_threshold_ = threshold; }
    void set_primitive_resolver(std::function<bool(const std::string&)> resolver) { primitive_resolver_=std::move(resolver); }
    void set_primitive_admission(std::function<void(const TaskRequest&)> admission) { primitive_admission_=std::move(admission); }

    using DecisionAdjustment = std::function<void(const TaskRequest&,const ResourceStatus&,PolicyDecision&)>;
    void set_decision_adjustment(DecisionAdjustment adjustment) { decision_adjustment_=std::move(adjustment); }

    void set_primitive_provisioner(std::function<bool(const TaskRequest&)> provisioner) {
        std::lock_guard<std::mutex> lock(provisioner_mutex_);
        primitive_provisioner_=std::move(provisioner);
    }

    BidResult handle_bid_request(const TaskRequest& request, const std::string& requester_uid);

    AuctionResult auction_task(const TaskRequest& task);

    AuctionResult auction_coalition(const TaskRequest& base_req,
                                    const std::vector<std::string>& anchors,
                                    const std::map<std::string, std::map<std::string, std::string>>& anchor_constraints,
                                    int required_actors,
                                    CoalitionPolicy policy = CoalitionPolicy::STANDARD);

private:
    PolicyDecision evaluate_local(const TaskRequest& request, const ResourceStatus& resources, const LinkState& link);
    DecisionAdjustment decision_adjustment_;
    std::function<bool(const std::string&)> primitive_resolver_;
    std::function<void(const TaskRequest&)> primitive_admission_;
    std::function<bool(const TaskRequest&)> primitive_provisioner_;
    std::mutex provisioner_mutex_;
    std::function<bool(const TaskRequest&)> primitive_provisioner() {
        std::lock_guard<std::mutex> lock(provisioner_mutex_);return primitive_provisioner_;
    }
    r2r::core::R2RContext& context_;
    std::shared_ptr<ISchedulerPolicy> policy_;

    PeerLookup peer_lookup_;
    BidSender bid_sender_;
    LinkStatusProvider link_provider_;

    std::string local_ip_ = "127.0.0.1";
    int local_port_ = 0;

    double silent_threshold_ = 0.05;
};

} // namespace r2r::collab
