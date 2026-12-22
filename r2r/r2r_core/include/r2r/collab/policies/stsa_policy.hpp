#pragma once

#include "r2r/collab/scheduler_policy.hpp"
#include "r2r/collab/stsa_bidder.hpp"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <sstream>
#include <iomanip>
#include <set>

namespace r2r::collab {

class StsaPolicy : public ISchedulerPolicy {
public:
    std::string name() const override { return "StsaRuleBased"; }

    bool init(const nlohmann::json& config) override {
        if (config.contains("weights")) {
            auto w = config["weights"];
            weights_.alpha = w.value("latency", 0.3);
            weights_.beta = w.value("energy", 0.2);
            weights_.gamma = w.value("semantic", 0.2);
            weights_.delta = w.value("mobility", 0.2);
            weights_.epsilon = w.value("reliability", 0.1);
            spdlog::info("[StsaPolicy] Weights updated from config.");
        }
        return true;
    }

    // --- Single Evaluation ---
    PolicyDecision evaluate(
        const TaskRequest& task,
        const r2r::ResourceStatus& hw,
        const r2r::LinkState& net,
        const r2r::core::R2RContext& ctx
    ) override {
        double tflops = 10.0;
        double comm_range = 100.0;
        const auto& manifest = ctx.manifest();

        if (manifest.brain.precision_performance.count("fp16_tflops")) {
            tflops = manifest.brain.precision_performance.at("fp16_tflops");
        } else if (manifest.brain.precision_performance.count("int8_tops")) {
            tflops = manifest.brain.precision_performance.at("int8_tops") * 0.5;
        }

        StsaBidder bidder(const_cast<r2r::core::R2RContext&>(ctx), weights_);
        bidder.set_hardware_params(tflops, comm_range);

        MatchResult match = bidder.calculate_bid(task, hw, net);

        PolicyDecision decision;
        decision.score = match.score;
        decision.selected_impl = match.impl_name;
        decision.selected_profile = match.profile_name;
        decision.metadata["algo"] = "stsa_v1";
        decision.metadata["hw_tflops"] = tflops;

        return decision;
    }

    // --- Alliance team assessment ---
    AuctionResult evaluate_coalition(
        const TaskRequest& base_req,
        const std::vector<std::string>& anchors,
        const std::map<std::string, std::map<std::string, std::string>>& anchor_constraints,
        const std::vector<PeerNode>& candidates,
        int required_actors,
        const r2r::core::R2RContext& ctx,
        BidOracle ask_bid // [Modified] Use new signatures
    ) override {

        AuctionResult result;
        if (anchors.empty()) return result;

        spdlog::info("[StsaPolicy] Evaluating Coalition. Anchors: {}, Candidates: {}", anchors.size(), candidates.size());

        auto build_req = [&](const std::string& anchor) {
            TaskRequest req = base_req;
            req.model_selector = anchor;
            if (anchor_constraints.count(anchor)) {
                req.requirements = anchor_constraints.at(anchor);
            }
            return req;
        };

        // --- Phase 1: Super-Node Optimization ---
        std::vector<AuctionResult::Winner> super_nodes;

        for (const auto& node : candidates) {
            double total_score = 0.0;
            bool all_capable = true;
            std::stringstream score_log;

            for(const auto& anchor : anchors) {
                TaskRequest req = build_req(anchor);
                // [Modified] Access to full decision-making
                PolicyDecision d = ask_bid(req, node);

                double s = d.score;
                score_log << anchor << "=" << std::fixed << std::setprecision(2) << s << " ";
                if(s <= 0.001) { all_capable = false; break; }
                total_score += s;
            }

            if (all_capable) {
                double avg_score = total_score / anchors.size();
                AuctionResult::Winner w;
                w.uid = node.uuid; w.ip = node.ip; w.port = node.port; w.score = avg_score;
                super_nodes.push_back(w);
                spdlog::debug("  [StsaPolicy] SuperNode Candidate {}: Avg={:.2f} [{}]", node.uuid, avg_score, score_log.str());
            }
        }

        if (!super_nodes.empty()) {
            std::sort(super_nodes.begin(), super_nodes.end(), [](const auto& a, const auto& b){ return a.score > b.score; });
            result.successful = true;
            auto& best = super_nodes[0];

            spdlog::info("[StsaPolicy] >>> Winner: {} (Super-Node) <<<", best.uid);

            for(int i = 0; i < required_actors; ++i) {
                std::string current_anchor = anchors[i % anchors.size()];
                TaskRequest req = build_req(current_anchor);

                AuctionResult::Winner role_winner = best;

                // [Modified] asks again to get accurate Impl/Profile (, both on-line and remote )
                // Remote node returned to its promised impl/profile via ask_bid
                PolicyDecision d = ask_bid(req, {best.uid, best.ip, best.port});

                role_winner.score = d.score;
                role_winner.selected_impl = d.selected_impl;
                role_winner.selected_profile = d.selected_profile;

                result.coalition_winners.push_back(role_winner);
            }
            return result;
        }

        // --- Phase 2: Greedy Allocation ---
        spdlog::info("[StsaPolicy] Super-node failed. Trying greedy allocation...");
        std::set<std::string> selected_uids;
        std::vector<AuctionResult::Winner> final_winners;

        for (int i = 0; i < required_actors; ++i) {
            std::string current_anchor = anchors[i % anchors.size()];
            TaskRequest req = build_req(current_anchor);

            struct CandScore { PeerNode n; PolicyDecision d; };
            std::vector<CandScore> ranked;

            for (const auto& node : candidates) {
                // [Modified] Access to full decision-making
                PolicyDecision d = ask_bid(req, node);
                if (d.score > 0.001) ranked.push_back({node, d});
            }

            std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b){ return a.d.score > b.d.score; });

            if (!ranked.empty()) {
                auto& best = ranked[0];
                AuctionResult::Winner w;
                w.uid = best.n.uuid; w.ip = best.n.ip; w.port = best.n.port;
                w.score = best.d.score;

                // [Modified] directly uses ask_bid returned commitment configurations, both on-line and remote
                w.selected_impl = best.d.selected_impl;
                w.selected_profile = best.d.selected_profile;

                final_winners.push_back(w);
                selected_uids.insert(w.uid);
                spdlog::info("  [StsaPolicy] Role_{} ({}) -> {} (Score: {:.2f})", i, current_anchor, w.uid, w.score);
            } else {
                spdlog::warn("[StsaPolicy] Failed to fill Role_{}", i);
                return result;
            }
        }

        result.successful = true;
        result.coalition_winners = final_winners;
        return result;
    }

private:
    StsaWeights weights_;
};

extern "C" {
    inline ISchedulerPolicy* create_policy() { return new StsaPolicy(); }
    inline void destroy_policy(ISchedulerPolicy* p) { delete p; }
}

} // namespace
