#include "r2r/collab/collaboration_manager.hpp"
#include "r2r/core/primitive_spec.hpp"
#include "r2r/collab/policies/stsa_policy.hpp"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <vector>
#include <set>
#include <iomanip>
#include <thread>
#include <chrono>

namespace r2r::collab {

// -----------------------------------------------------------------------------
// Lifecycle
// -----------------------------------------------------------------------------

CollaborationManager::CollaborationManager(r2r::core::R2RContext& context, std::shared_ptr<ISchedulerPolicy> policy)
    : context_(context) {

    if (policy) {
        policy_ = policy;
    } else {
        spdlog::info("[Collab] No policy provided, using default StsaRuleBased Policy.");
        auto stsa = std::make_shared<StsaPolicy>();
        nlohmann::json default_conf;
        stsa->init(default_conf);
        policy_ = stsa;
    }
    spdlog::info("[Collab] Manager initialized with Policy: {}", policy_->name());
}

PolicyDecision CollaborationManager::evaluate_local(const TaskRequest& request, const ResourceStatus& resources, const LinkState& link) {
    auto provision=primitive_provisioner();
    auto normalized=request;
    normalized.model_selector=r2r::core::primitive_base_id(request.model_selector);
    bool installed=false;
    if(primitive_resolver_) {
        try { installed=primitive_resolver_(request.model_selector); } catch(const std::exception&) {}
        if(!installed && !(request.allow_primitive_transfer && provision))return {};
    } else if(request.model_selector.find('@')!=std::string::npos)return {};
    auto decision=policy_->evaluate(normalized,resources,link,context_);
    if(decision.score<=0.0)return decision;
    if(primitive_resolver_ && !installed) {
        const auto& caps=context_.manifest().capabilities;
        const bool declared=std::any_of(caps.begin(),caps.end(),[&](const auto& cap){return cap.id==normalized.model_selector;});
        if(declared)try { installed=provision(request) && primitive_resolver_(request.model_selector); }
        catch(const std::exception& error){spdlog::warn("[PrimitiveDistribution] {}",error.what());}
        if(!installed)return {};
    }
    if (primitive_admission_) try { primitive_admission_(request); }
    catch (const std::exception& error) {
        spdlog::warn("[Collab] Declining {}: {}", request.task_id, error.what());
        return {};
    }
    if(decision_adjustment_)try {
        auto adjusted=decision;
        decision_adjustment_(request,resources,adjusted);
        if(!std::isfinite(adjusted.score))throw std::invalid_argument("Nonfinite profile score");
        decision.score=std::clamp(adjusted.score,0.0,decision.score);
        decision.metadata=std::move(adjusted.metadata);
    } catch(const std::exception& error) {
        spdlog::warn("[Scheduler] Skipping profile adjustment: {}",error.what());
    }
    return decision;
}

void CollaborationManager::switch_policy(std::shared_ptr<ISchedulerPolicy> new_policy) {
    if (new_policy) {
        spdlog::warn("[Collab] Switching Scheduler Policy: {} -> {}", policy_->name(), new_policy->name());
        policy_ = new_policy;
    }
}

void CollaborationManager::submit_feedback(const std::string& task_id, double cost, bool success) {
    if (policy_) {
        policy_->feedback(task_id, cost, success);
    }
}

// -----------------------------------------------------------------------------
// Worker Mode ( passive bid )
// -----------------------------------------------------------------------------

BidResult CollaborationManager::handle_bid_request(const TaskRequest& request, const std::string& requester_uid) {
    if (!context_.project_ready()) return BidResult::none();
    // [Identity Check] Identity check
    // If the task has been assigned to be performed by a UUID, it is not directly denied.
    if (request.requirements.count("uuid")) {
        std::string required_uuid = request.requirements.at("uuid");
        if (required_uuid != context_.manifest().uuid) {
            return BidResult::none();
        }
    }

    // [Check 2] blacklist check ( exclusion point )
    if (request.requirements.count("__exclude_node")) {
        std::string excluded_uuid = request.requirements.at("__exclude_node");
        if (excluded_uuid == context_.manifest().uuid) {
            spdlog::debug("[Collab] I am excluded from this task ({})", request.task_id);
            return BidResult::none(); // Directly Reject
        }
    }

    // [Check 3] group constraints (deep defense). The candidate filter has been made in auction_task.
    // But the requested party is checking itself out here: even if one of the sponsors broadcast it without filtering, it's not in the requested group.
    // Node is also self-rejected and not priced.
    if (request.requirements.count("group")) {
        const std::string& req_group = request.requirements.at("group");
        const auto& my_groups = context_.manifest().groups;
        if (!req_group.empty() &&
            std::find(my_groups.begin(), my_groups.end(), req_group) == my_groups.end()) {
            spdlog::debug("[Collab] Not in required group '{}', declining task ({})",
                          req_group, request.task_id);
            return BidResult::none();
        }
    }

    // [Check 3b] Name Orientation (Deep Defense, with uuid): requirements.name recognizes only its own robot.name.
    if (request.requirements.count("name")) {
        const std::string& want = request.requirements.at("name");
        if (!want.empty() && want != context_.manifest().robot_name) return BidResult::none();
    }

    // [Check 4] (Deep Defense with group): requirements.robot is a list of compatible machines.
    // This machine manifest robot doesn't have a price in it.
    if (request.requirements.count("robot")) {
        try { r2r::core::require_robot_admission({}, context_.manifest().robot, request.requirements); }
        catch (const std::exception& error) {
            spdlog::warn("[Collab] Declining {}: {}", request.task_id, error.what());
            return BidResult::none();
        }
    }

    std::string owner_to_check = request.original_requester_uid.empty() ? requester_uid : request.original_requester_uid;

    if (!context_.is_available_for(owner_to_check)) {
        return BidResult::none();
    }

    ResourceStatus my_res = context_.get_resource_status();
    LinkState link;
    link.rtt_ms = 100.0;
    link.packet_loss_rate = 0.1;
    link.bandwidth_mbps = 10.0;

    if (link_provider_) {
        auto real_link_opt = link_provider_(requester_uid);
        if (real_link_opt.has_value()) {
            const auto& measured = real_link_opt.value();
            if (measured.measured) {
                link.rtt_ms = measured.rtt_ms;
                link.jitter_ms = measured.jitter_ms;
                link.packet_loss_rate = measured.packet_loss_rate;
            }
            if (measured.bandwidth_measured) link.bandwidth_mbps = measured.bandwidth_mbps;
        } else if (requester_uid == context_.manifest().uuid) {
            link.rtt_ms = 0.0;
            link.packet_loss_rate = 0.0;
            link.bandwidth_mbps = 10000.0;
        }
    }

    // Call Policy Engine
    PolicyDecision decision = evaluate_local(request, my_res, link);
    double my_score = decision.score;
    bool local_capable = (my_score > silent_threshold_);

    // If we can do this locally, (my_score > 0), we won't bother the neighbors anymore.
    if (!local_capable && request.ttl > 0 && peer_lookup_ && bid_sender_) {
        auto peers = peer_lookup_();
        double best_relay_score = 0.0;
        TaskRequest sub_req = request;
        sub_req.ttl = request.ttl - 1;
        if (sub_req.original_requester_uid.empty()) sub_req.original_requester_uid = requester_uid;

        for (const auto& peer : peers) {
            if (peer.uuid == requester_uid || peer.uuid == sub_req.original_requester_uid) continue;
            auto score_opt = bid_sender_(peer.uuid, peer.port, sub_req);
            if (score_opt.has_value()) {
                double s = score_opt.value().score;
                if (s > best_relay_score) best_relay_score = s;
            }
        }
        double penalized = best_relay_score * 0.8;
        if (penalized > my_score) my_score = penalized;
    }

    if (my_score > 0.0) {
        spdlog::debug("[Collab] Bidding for {}: Score={:.3f} (Impl: {})",
                      requester_uid, my_score, decision.selected_impl);
    }

    return { my_score, decision.selected_impl, decision.selected_profile };
}

// -----------------------------------------------------------------------------
// Actioneer Mode (active bid)
// -----------------------------------------------------------------------------

AuctionResult CollaborationManager::auction_task(const TaskRequest& task) {
    AuctionResult result;
    // Explicit local UUID needs no discovery snapshot. Evaluate current local
    // capability/load below on every request, so no stale placement cache is used.
    const auto requested_uuid = task.requirements.find("uuid");
    const auto requested_name = task.requirements.find("name");
    const bool local_only = requested_uuid != task.requirements.end() &&
        requested_uuid->second == context_.manifest().uuid &&
        (requested_name == task.requirements.end() || requested_name->second.empty());
    auto peers = !local_only && peer_lookup_ ? peer_lookup_() : std::vector<PeerNode>{};

    spdlog::info("[STSA] >>> Single Task Auction Start | Task: {} | Peers: {} <<<", task.task_id, peers.size());

    // UUID ( if there's a )
    std::string target_uuid = "";
    if (task.requirements.count("uuid")) target_uuid = task.requirements.at("uuid");

    // Draw group requirements (if any). Only the groups node with that value is bided -
    // Zero = open-ended group (return to old behavior).
    std::string req_group = "";
    if (task.requirements.count("group")) req_group = task.requirements.at("group");
    auto in_group = [&req_group](const std::vector<std::string>& groups) {
        if (req_group.empty()) return true;
        return std::find(groups.begin(), groups.end(), req_group) != groups.end();
    };

    // Name orientation (if any): requirements.name by the user's own named robot.name node,
    // In addition to uuid (both must be written together).
    // It's worse not to pick one at random — to send a task to another station with the same name than not.
    std::string target_name = "";
    if (task.requirements.count("name")) target_name = task.requirements.at("name");
    if (!target_name.empty()) {
        std::vector<std::string> holders;
        if (context_.manifest().robot_name == target_name) holders.push_back(context_.manifest().uuid);
        for (const auto& peer : peers)
            if (peer.robot_name == target_name) holders.push_back(peer.uuid);
        if (holders.size() > 1) {
            std::string list;
            for (const auto& h : holders) list += (list.empty() ? "" : ", ") + h;
            result.failure_reason = "Robot name '" + target_name + "' is ambiguous (held by " + list +
                                    "); rename nodes or use requirements.uuid";
            spdlog::warn("[STSA] {}: {}", task.task_id, result.failure_reason);
            return result;
        }
        if (holders.empty()) {
            result.failure_reason = "No node named '" + target_name + "'";
            spdlog::warn("[STSA] {}: {}", task.task_id, result.failure_reason);
            return result;
        }
        // Only hit: equal to nailing uuid to death (already and inconsistently required by uuid).
        if (target_uuid.empty()) target_uuid = holders.front();
        else if (target_uuid != holders.front()) {
            result.failure_reason = "requirements.name '" + target_name + "' and uuid '" + target_uuid + "' refer to different nodes";
            return result;
        }
    }

    // Type requirements (if any): compatible is injected by a dispatcher into requirements.robot in its primitive spec.
    // Hard filters, like group, at the candidate stage. No matching nodes will receive the Bid request.
    std::vector<r2r::core::RobotModel> req_robots;
    try {
        if (task.requirements.count("robot")) req_robots = r2r::core::robot_models_from_requirement(task.requirements.at("robot"));
    } catch (const std::exception& error) {
        result.failure_reason = error.what();
        return result;
    }
    auto robot_ok = [&req_robots](const std::string& vendor, const std::string& product) {
        return r2r::core::robot_compatible(req_robots, r2r::core::RobotModel{vendor, product});
    };

    const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    std::set<std::string> pending_startup;
    auto relevant_starting = [&] {
        for (const auto& peer : peers) {
            if (!target_uuid.empty() && peer.uuid != target_uuid) continue;
            if (peer.starting && (peer.groups.empty() || in_group(peer.groups))) pending_startup.insert(peer.uuid);
            else if (!peer.starting) pending_startup.erase(peer.uuid);
        }
        // Discovery TTL expiry is not a readiness transition. Retain previously
        // seen starting identities until ready/failed or the bounded deadline.
        return !pending_startup.empty() ||
            ((target_uuid.empty() || target_uuid == context_.manifest().uuid) &&
             context_.project_starting() && (context_.manifest().groups.empty() || in_group(context_.manifest().groups)));
    };
    while (relevant_starting()) {
        if (task.cancelled && task.cancelled()) {
            result.failure_reason = "Task cancelled while waiting for node readiness";
            return result;
        }
        if (std::chrono::steady_clock::now() >= ready_deadline) {
            result.failure_reason = "Node readiness timeout (15s): project loading or heartbeat unavailable";
            spdlog::warn("[STSA] {}: {}", result.failure_reason, task.task_id);
            return result;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!local_only && peer_lookup_) peers = peer_lookup_();
    }
    if (task.cancelled && task.cancelled()) {
        result.failure_reason = "Task cancelled before auction";
        return result;
    }

    const auto excluded=task.requirements.find("__exclude_node");
    const auto node_allowed=[&](const std::string& id) {
        return excluded==task.requirements.end() || excluded->second!=id;
    };
    // 1. Self-assessment
    // If the target is specified and not on the machine, the self-assessment is skipped; the same goes for groups that do not match.
    bool try_self = context_.project_ready() && node_allowed(context_.manifest().uuid) && (target_uuid.empty() || target_uuid == context_.manifest().uuid)
                    && in_group(context_.manifest().groups)
                    && r2r::core::robot_compatible(req_robots, context_.manifest().robot);

    if (try_self && context_.is_available_for(context_.manifest().uuid)) {
        LinkState link; link.rtt_ms = 0.0;
        PolicyDecision decision = evaluate_local(task, context_.get_resource_status(), link);

        spdlog::debug("  [Local] Self-Bid evaluation: Score={:.3f} for task '{}'", decision.score, task.model_selector);

        if (decision.score > 0.0) {
            result.winning_score = decision.score;
            result.winner_uid = context_.manifest().uuid;

            // [Fix] fills local IP/Port ( for Python SDK to connect with )
            result.winner_ip = local_ip_;
            result.winner_port = local_port_;

            result.winner_impl = decision.selected_impl;
            result.winner_profile = decision.selected_profile;
            result.successful = true;
            spdlog::info("  [Local] Self-Bid: Score={:.3f}", decision.score);
        } else {
            spdlog::warn("  [Local] Self-Bid rejected: Score={:.3f} (too low)", decision.score);
        }
    }

    // 2. Neighbors Assessment
    for (const auto& peer : peers) {
        if(task.cancelled && task.cancelled()) {
            result.successful=false;result.failure_reason="Task cancelled during auction";return result;
        }
        if (!bid_sender_ || !peer.ready || !node_allowed(peer.uuid)) continue;

        // [Optimization], if a target is specified, only to the target, not to the irrelevant node.
        if (!target_uuid.empty() && peer.uuid != target_uuid) continue;

        // Group filter: group is requested, but the peer is not in the group, skips directly and does not bid on it.
        // It's the key to constricting the auction broadcasting radius -- the mismatched nodes don't even receive the bid request.
        if (!in_group(peer.groups)) continue;
        // Machine filter: Idem, incompatible Peer does not bid.
        if (!robot_ok(peer.robot_vendor, peer.robot_product)) continue;

        auto res_opt = bid_sender_(peer.uuid, peer.port, task);

        if (res_opt.has_value()) {
            auto res = res_opt.value();
            spdlog::info("  [Peer] {} Score={:.3f} (Impl: {})", peer.uuid, res.score, res.proposed_impl);

            if (res.score > result.winning_score + 0.05) {
                result.winning_score = res.score;
                result.winner_uid = peer.uuid;
                result.winner_ip = peer.ip;
                result.winner_port = peer.port;

                // Record the commitment configuration for remote nodes
                result.winner_impl = res.proposed_impl;
                result.winner_profile = res.proposed_profile;

                result.successful = true;
            }
        }
    }

    if(!result.successful && !task.allow_primitive_transfer && primitive_provisioner()) {
        auto retry=task;retry.allow_primitive_transfer=true;retry.ttl=0;
        spdlog::info("[PrimitiveDistribution] Retrying placement with peer installation for {}",task.model_selector);
        return auction_task(retry);
    }

    if(task.cancelled && task.cancelled()) {
        result.successful=false;result.failure_reason="Task cancelled during auction";return result;
    }
    if(!result.successful && result.failure_reason.empty())
        result.failure_reason="No eligible node can execute primitive "+task.model_selector+
            (task.allow_primitive_transfer ? " after automatic primitive distribution; inspect target node PrimitiveDistribution logs" : "");

    if (result.successful) {
        spdlog::info("[STSA] >>> Winner: {} (Score: {:.3f}) <<<", result.winner_uid, result.winning_score);
    } else {
        spdlog::warn("[STSA] >>> No Winner Found <<<");
    }
    return result;
}

// -----------------------------------------------------------------------------
// Coalition Auction
// -----------------------------------------------------------------------------

AuctionResult CollaborationManager::auction_coalition(const TaskRequest& base_req,
                                                      const std::vector<std::string>& anchors,
                                                      const std::map<std::string, std::map<std::string, std::string>>& anchor_constraints,
                                                      int required_actors,
                                                      CoalitionPolicy policy_enum) {

    std::vector<PeerNode> candidates_pool;
    // [Fix] uses configured local info
    if (context_.project_ready()) candidates_pool.push_back({context_.manifest().uuid, local_ip_, local_port_, context_.manifest().groups});

    if (peer_lookup_) {
        auto neighbors = peer_lookup_();
        for (const auto& peer : neighbors) if (peer.ready) candidates_pool.push_back(peer);
    }

    ISchedulerPolicy::BidOracle oracle = [&](const TaskRequest& req, const PeerNode& node) -> PolicyDecision {
        PolicyDecision d;
        if (node.uuid == context_.manifest().uuid) {
            if (!context_.is_available_for(base_req.original_requester_uid)) return d;

            LinkState l; l.rtt_ms = 0.0;
            return evaluate_local(req, context_.get_resource_status(), l);
        } else {
            if (bid_sender_) {
                auto opt = bid_sender_(node.uuid, node.port, req);
                if (opt) {
                    d.score = opt->score;
                    d.selected_impl = opt->proposed_impl;
                    d.selected_profile = opt->proposed_profile;
                }
            }
            return d;
        }
    };

    return policy_->evaluate_coalition(
        base_req,
        anchors,
        anchor_constraints,
        candidates_pool,
        required_actors,
        context_,
        oracle
    );
}

} // namespace r2r::collab
