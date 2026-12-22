#pragma once

#include "r2r/scheduling/capacity_ledger.hpp"
#include <functional>
#include <stdexcept>
#include <string>

namespace r2r::scheduling {
enum class HandoffPhase { Created, Reserved, Warming, Synchronizing, Ready, Switched, Draining, Complete, RollingBack, RolledBack };

// Driven by serialized lifecycle acknowledgements on the coordinator. Warmup and
// state transfer happen outside this class; only a confirmed target may receive
// traffic. The source allocation survives until the final drain acknowledgement.
class Handoff {
public:
    Handoff(CapacityLedger& ledger, std::string source, std::string target,
            std::string node, Memory footprint, std::string contract, uint64_t generation,
            bool stateful)
        : ledger_(ledger),source_(std::move(source)),target_(std::move(target)),node_(std::move(node)),
          footprint_(footprint),contract_(std::move(contract)),generation_(generation),stateful_(stateful) {
        if(source_.empty() || target_.empty() || source_==target_ || contract_.empty())
            throw std::invalid_argument("Invalid handoff identity");
    }
    Handoff(const Handoff&)=delete;
    Handoff& operator=(const Handoff&)=delete;
    ~Handoff() {
        // Once warmup starts a target may own real memory. Only a teardown
        // acknowledgement can release it, even when coordination is abandoned.
        if(phase_==HandoffPhase::Reserved)ledger_.release(target_);
    }
    bool reserve(uint64_t revision) {
        require(HandoffPhase::Created);
        if(!ledger_.reserve(target_,node_,footprint_,revision,source_))return false;
        phase_=HandoffPhase::Reserved;return true;
    }
    void warming() {require(HandoffPhase::Reserved);phase_=HandoffPhase::Warming;}
    void target_ready(const std::string& contract,uint64_t generation) {
        require(HandoffPhase::Warming);identity(contract,generation);
        phase_=stateful_?HandoffPhase::Synchronizing:HandoffPhase::Ready;
    }
    void state_imported(const std::string& contract,uint64_t generation) {
        require(HandoffPhase::Synchronizing);identity(contract,generation);phase_=HandoffPhase::Ready;
    }
    void switch_traffic(const std::function<bool(const std::string&,const std::string&,uint64_t)>& compare_exchange_route) {
        require(HandoffPhase::Ready);
        if(!compare_exchange_route(source_,target_,generation_)) {
            rollback();throw std::runtime_error("Handoff route generation changed");
        }
        phase_=HandoffPhase::Switched;
    }
    void draining() {require(HandoffPhase::Switched);phase_=HandoffPhase::Draining;}
    void source_drained() {
        require(HandoffPhase::Draining);
        if(!ledger_.release(source_))throw std::logic_error("Handoff source reservation disappeared");
        phase_=HandoffPhase::Complete;
    }
    void rollback() {
        if(phase_==HandoffPhase::Switched || phase_==HandoffPhase::Draining || phase_==HandoffPhase::Complete)
            throw std::logic_error("Switched handoff requires explicit recovery");
        if(phase_==HandoffPhase::RolledBack || phase_==HandoffPhase::RollingBack)return;
        if(phase_==HandoffPhase::Created) {phase_=HandoffPhase::RolledBack;return;}
        if(phase_==HandoffPhase::Reserved) {
            ledger_.release(target_);phase_=HandoffPhase::RolledBack;return;
        }
        phase_=HandoffPhase::RollingBack;
    }
    void target_stopped() {
        require(HandoffPhase::RollingBack);
        if(!ledger_.release(target_))throw std::logic_error("Handoff target reservation disappeared");
        phase_=HandoffPhase::RolledBack;
    }
    HandoffPhase phase() const {return phase_;}
private:
    void require(HandoffPhase expected) const {
        if(phase_!=expected)throw std::logic_error("Invalid handoff phase");
    }
    void identity(const std::string& contract,uint64_t generation) const {
        if(contract!=contract_ || generation!=generation_)throw std::invalid_argument("Handoff contract or generation mismatch");
    }
    CapacityLedger& ledger_;
    std::string source_,target_,node_;
    Memory footprint_;
    std::string contract_;
    uint64_t generation_;
    bool stateful_;
    HandoffPhase phase_=HandoffPhase::Created;
};
}  // namespace r2r::scheduling
