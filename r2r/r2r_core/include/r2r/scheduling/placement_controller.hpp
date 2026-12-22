#pragma once

#include "r2r/core/scheduling_contract.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace r2r::scheduling {
enum class PlacementKind { Keep, Migrate, ScaleOut, ScaleIn, PreemptAndPlace, Defer };

struct VirtualQueues {
    double violations = 0, backlog = 0, starvation = 0;
};
struct QueueObservation {
    uint64_t completed = 0, missed = 0, waiting = 0;
    double elapsed_s = 0;
    bool paused = false;
};
struct PlacementCandidate {
    PlacementKind kind = PlacementKind::Keep;
    std::string service, source_instance, target_node;
    std::vector<std::string> victims;
    bool contract_eligible = false;
    bool capacity_safe = false;
    bool source_drained = false;
    bool bound_streams = false;
    bool handoff_supported = false;
    int current_replicas = 0;
    double idle_s = 0, resident_s = 0;
    double warmup_s = 0, overlap_gb_s = 0, resident_delta_gb = 0;
    double violations_delta = 0, backlog_delta = 0, starvation_delta = 0;
};
struct Victim {
    std::string id;
    double weight = 0, starvation = 0;
    bool preemptible = false;
};
struct PlacementDecision {
    PlacementCandidate action;
    double drift = 0, penalty = 0, score = 0;
};

// Pure state-in/action-out controller. Runtime admission supplies feasibility and
// projected queue deltas; committing the decision still requires a capacity CAS.
class PlacementController {
public:
    struct Options {
        double V = 10, migration_cost = 1, overlap_cost = .5, preemption_cost = 5;
        double resident_cost = .01, cooldown_s = 30, dwell_s = 15;
    };
    PlacementController() : PlacementController(Options{}) {}
    explicit PlacementController(Options options) : options_(options) {
        for(double value:{options.V,options.migration_cost,options.overlap_cost,options.preemption_cost,
                          options.resident_cost,options.cooldown_s,options.dwell_s})
            if(!std::isfinite(value) || value<0)throw std::invalid_argument("Invalid placement controller options");
    }
    void observe(const std::string& service, const r2r::core::SchedulingContract& contract,
                 const QueueObservation& observation) {
        if(observation.missed>observation.completed || !std::isfinite(observation.elapsed_s) || observation.elapsed_s<0)
            throw std::invalid_argument("Invalid virtual queue observation");
        auto& queue=queues_[service];
        // An empty observation is not a successful period and cannot erase debt.
        queue.violations=std::max(0.0,queue.violations+observation.missed-contract.target_miss_rate*observation.completed);
        queue.backlog=observation.waiting;
        queue.starvation=observation.paused?queue.starvation+observation.elapsed_s:
            std::max(0.0,queue.starvation-observation.elapsed_s);
    }
    VirtualQueues queues(const std::string& service) const {
        const auto it=queues_.find(service);return it==queues_.end()?VirtualQueues{}:it->second;
    }
    PlacementDecision choose(const std::map<std::string,r2r::core::SchedulingContract>& contracts,
                             const std::map<std::string,Victim>& victims,
                             const std::vector<PlacementCandidate>& candidates) const {
        PlacementDecision best;
        for(const auto& action:candidates) {
            const auto contract_it=contracts.find(action.service);
            if(contract_it==contracts.end() || !action.contract_eligible || !action.capacity_safe)continue;
            const auto& contract=contract_it->second;
            bool finite=true;
            for(double value:{action.idle_s,action.resident_s,action.warmup_s,action.overlap_gb_s,
                action.resident_delta_gb,action.violations_delta,action.backlog_delta,action.starvation_delta})
                finite=finite && std::isfinite(value);
            if(!finite || action.idle_s<0 || action.resident_s<0 || action.warmup_s<0 || action.overlap_gb_s<0)continue;
            if(action.kind==PlacementKind::Keep || action.kind==PlacementKind::Defer)continue;
            if(action.kind==PlacementKind::ScaleIn &&
                (action.current_replicas<=contract.min_replicas || action.bound_streams ||
                 !action.source_drained || action.idle_s<options_.cooldown_s || !contract.preemptible))continue;
            if(action.kind==PlacementKind::ScaleOut &&
                (contract.routing_mode!="pool" || action.current_replicas>=contract.max_replicas))continue;
            if(action.kind==PlacementKind::Migrate &&
                (action.resident_s<options_.dwell_s || (contract.stateful_handoff && !action.handoff_supported)))continue;
            double victim_penalty=0;
            bool eligible=true;
            if(action.kind==PlacementKind::PreemptAndPlace) {
                if(action.victims.empty())continue;
                std::set<std::string> distinct;
                for(const auto& id:action.victims) {
                    auto victim=victims.find(id);
                    if(!distinct.insert(id).second || victim==victims.end() || !victim->second.preemptible ||
                       !std::isfinite(victim->second.weight) ||
                       !std::isfinite(victim->second.starvation) || victim->second.weight<=0 || victim->second.starvation<0 ||
                       victim->second.weight>=contract.weight()) {eligible=false;break;}
                    victim_penalty+=victim->second.weight*(1+victim->second.starvation);
                }
            }
            if(!eligible)continue;
            const auto queue=queues(action.service);
            const double drift=contract.weight()*(queue.violations*action.violations_delta+queue.backlog*action.backlog_delta)
                +queue.starvation*action.starvation_delta;
            const double penalty=options_.migration_cost*action.warmup_s+
                options_.overlap_cost*action.overlap_gb_s+options_.preemption_cost*victim_penalty+
                options_.resident_cost*action.resident_delta_gb;
            const double score=drift+options_.V*penalty;
            if(std::isfinite(score) && score<best.score)best={action,drift,penalty,score};
        }
        return best;
    }
private:
    Options options_;
    std::map<std::string,VirtualQueues> queues_;
};
}  // namespace r2r::scheduling
