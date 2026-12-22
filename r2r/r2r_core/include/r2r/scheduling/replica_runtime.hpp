#pragma once

#include "r2r/core/primitives.hpp"
#include "r2r/scheduling/stream_topology.hpp"
#include "r2r/scheduling/placement_controller.hpp"
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <chrono>

struct sqlite3;

namespace r2r::scheduling {
// Coordinator-owned membership and state cursors. Application hooks run only on
// the owning Worker; this class exchanges acknowledged control messages.
class ReplicaRuntime {
public:
    using Json=nlohmann::json;
    using Result=r2r::core::ExecutionResult;
    using Launch=std::function<bool(const std::string&,const std::string&,const std::string&,const Json&)>;
    using Stop=std::function<void(const std::string&,const std::string&)>;
    using Publish=std::function<void(const std::string&,const Json&)>;
    using Run=std::function<Result(const Json&)>;
    ~ReplicaRuntime();
    void set_recovery_directory(const std::string& directory);
    void set_recovery_context(const std::string& session,const std::string& service,const Json& context);
    Json recovery_contexts() const;
    void set_lifecycle(Launch launch,Stop stop,Publish publish);
    void configure(const std::string& session,const std::string& service,const Json& policy);
    bool contains(const std::string& session,const std::string& service) const;
    bool owns(const std::string& session,const std::string& step) const;
    Result invoke(const std::string& session,const std::string& step,const Json& params,
                  const std::shared_ptr<std::atomic<bool>>& cancelled,const Run& run);
    void event(const Json& event);
    void state_event(const Json& event);
    Json discovered(const std::string& session, const std::string& service,
                    const std::string& reporter, const Json& report);
    void tick();
    void lost(const std::string&,const std::string&,bool confirmed_stop=true);
    Json route_stream(const std::string& session, const std::string& service, const std::string& target);
    Json migrate(const std::string&,const std::string&,const std::string&,const std::string&);
    void close(const std::string& session);
    void shutdown();
    Json snapshot() const;
private:
    using Clock=std::chrono::steady_clock;
    struct Member {
        std::string instance,node_uid,requested_node;
        bool stopped=false,busy=false,retiring=false,draining=false,initialized=false;
        Clock::time_point seen=Clock::now(),used=Clock::now();
        double execution_ms=1;
        double stream_execution_ms=0;
        size_t stream_backlog=0;
        uint64_t stream_received=0,stream_completed=0,stream_cycle_samples=0;
        double stream_cycle_period_ms=0,stream_output_interval_ms=0;
        Json stream_cycle_targets=Json::array(),stream_routing_members=Json::array();
        std::string stream_routing_policy;
        uint64_t stream_applied_generation=0, stream_drained_generation=0;
        uint64_t stream_journal_revision=0,stream_peer_revision=0;
        bool stream_peer_seeded=false;
        uint64_t cursor=0;
    };
    struct Shard {
        std::string owner;
        Json state;
        uint64_t version=0,epoch=1;
        bool busy=false, faulted=false;
    };
    struct Waiter {
        std::string step, key;
    };
    struct Pool {
        std::string session,service;
        Json policy,recovery_context;
        std::string saved_checkpoint;
        Clock::time_point activate_after=Clock::now();
        std::map<std::string,Member> members;
        std::map<std::string,Shard> shards;
        std::mutex sync;
        std::deque<Waiter> waiting;
        Json initial,log=Json::array();
        std::unique_ptr<StreamTopology> stream_topology;
        std::string stream_root;
        uint64_t stream_generation=0;
        uint64_t stream_pending_generation=0;
        bool stream_committed=false;
        uint64_t stream_last_growth_completed=0;
        uint64_t observed_completed=0,observed_missed=0;
        Clock::time_point observed_at=Clock::now(),underloaded_since=Clock::now();
        Json discoveries=Json::object();
        std::string stream_retiring,stream_fault;
        uint64_t stream_retire_generation=0;
        PlacementController controller{PlacementController::Options{10,1,.5,5,.01,0,15}};
        std::string last_decision="keep";
        uint64_t cursor=0,snapshot_cursor=0,serial=0;
        size_t log_bytes=0, state_bytes=0;
        bool closed=false;
        Clock::time_point next_launch=Clock::now();
    };
    struct Pending {
        std::string session,service,instance;
        Json result;
    };
    void persist_locked(const std::shared_ptr<Pool>&);
    bool fresh(const Member&) const;
    void publish_topology_locked(const std::shared_ptr<Pool>&);
    bool launch_one(const std::shared_ptr<Pool>&, const std::string& node = {});
    Json control(const std::shared_ptr<Pool>&,const std::string&,const std::string&,Json,
                 Clock::time_point,const std::shared_ptr<std::atomic<bool>>&);
    void quarantine(const std::shared_ptr<Pool>&, const std::string&);
    void synchronize(const std::shared_ptr<Pool>&,const std::string&,Clock::time_point,
                     const std::shared_ptr<std::atomic<bool>>&);
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::pair<std::string,std::string>,std::shared_ptr<Pool>> pools_;
    std::map<std::string,Pending> pending_;
    Launch launch_;
    Stop stop_;
    Publish publish_;
    uint64_t correlation_=0;
    bool stopping_=false;
    sqlite3* recovery_db_=nullptr;
};
} // namespace r2r::scheduling
