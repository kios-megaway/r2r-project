#include "r2r/collab/task_scheduler.hpp"
#include "r2r/collab/task_control.hpp"
#include "r2r/collab/task_arbitration.hpp"
#include "r2r/transport/transport_manager.hpp"
#include <algorithm>
#include <set>

namespace r2r::collab {
using Json=nlohmann::json;
using r2r::core::ExecutionResult;
using Clock=std::chrono::steady_clock;

void TaskScheduler::observe_stream_aggregator(const Json& event) {
    if(!event.is_object() || event.value("schema_version",std::string())!="r2r.operation.v1" ||
       event.value("node_uid",std::string())!=context_.manifest().uuid ||
       (event.value("status",std::string())!="STREAM_STATUS" && event.value("status",std::string())!="READY"))return;
    const auto status=event.value("stream_status",Json());
    const auto sid=event.value("session_id",std::string()),step=event.value("service_id",std::string());
    if(!status.is_object() || status.value("aggregator",std::string())!=step ||
       status.value("generation",uint64_t(0))==0 ||
       status.value("committed_generation",uint64_t(0))!=status.value("generation",uint64_t(0)))return;
    std::lock_guard<std::mutex> lock(replica_discovery_mutex_);
    const auto key=std::make_pair(sid,step);
    if(replica_discovery_.size()>=128 && !replica_discovery_.count(key))return;
    auto& observation=replica_discovery_[key];
    if(!observation.event.is_null() && observation.event.value("instance_id",std::string())!=event.value("instance_id",std::string()))
        observation.scanned.clear();
    // Retain only metadata needed for discovery; image and result data stay on the data plane.
    observation.event={{"session_id",sid},{"service_id",step},{"instance_id",event.value("instance_id",std::string())},
        {"generation",status.at("generation")},{"routing_policy",status.value("routing_policy",std::string())},
        {"members",status.value("routing_members",Json::array())}};
    observation.seen=Clock::now();

}

void TaskScheduler::discover_stream_replicas() {
    struct Scan {std::pair<std::string,std::string> key;ReplicaDiscoveryObservation observation;};
    std::vector<Scan> scans;
    {
        std::lock_guard<std::mutex> lock(replica_discovery_mutex_);
        for(auto it=replica_discovery_.begin();it!=replica_discovery_.end();) {
            if(Clock::now()-it->second.seen>std::chrono::seconds(3))it=replica_discovery_.erase(it);
            else {scans.push_back({it->first,it->second});++it;}
        }
    }
    const auto peers=transport_->get_peers();
    std::set<std::string> ready;
    for(const auto& peer:peers)if(peer.ready)ready.insert(peer.uuid);
    {
        std::lock_guard<std::mutex> lock(replica_discovery_mutex_);
        for(auto& [_,observation]:replica_discovery_)
            for(auto entry=observation.scanned.begin();entry!=observation.scanned.end();)
                if(!ready.count(entry->first))entry=observation.scanned.erase(entry);else ++entry;
    }
    for(const auto& scan:scans) {
        if(!watchdog_running_ || !accepting_)return;
        const auto& [sid,step]=scan.key;
        Json policy;std::string coordinator;
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            const auto session=active_sessions_.find(sid);
            if(session==active_sessions_.end() || closed_sessions_.count(sid))continue;
            const auto member=session->second.steps.find(step);
            if(member==session->second.steps.end() || member->second.current_node_uid!=context_.manifest().uuid)continue;
            const auto params=Json::parse(member->second.last_unit.params_json());
            policy=params.value("__replica_policy",Json());coordinator=session->second.coordinator_uid;
        }
        if(!policy.is_object() || scan.observation.event["routing_policy"]=="fixed" ||
           scan.observation.event["members"].size()>=size_t(policy.at("scheduling").value("max_replicas",3)))continue;
        const auto expected=primitive_capability_contract(policy.at("contract"));
        for(const auto& peer:peers) {
            if(!watchdog_running_ || !accepting_)return;
            if(!peer.ready || peer.uuid==context_.manifest().uuid)continue;
            const auto old=scan.observation.scanned.find(peer.uuid);
            if(old!=scan.observation.scanned.end() && Clock::now()-old->second<std::chrono::seconds(5))continue;
            {
                std::lock_guard<std::mutex> lock(replica_discovery_mutex_);
                auto it=replica_discovery_.find(scan.key);
                if(it==replica_discovery_.end())break;
                for(auto entry=it->second.scanned.begin();entry!=it->second.scanned.end();)
                    if(!ready.count(entry->first))entry=it->second.scanned.erase(entry);else ++entry;
                if(it->second.scanned.size()>=128 && !it->second.scanned.count(peer.uuid))continue;
                it->second.scanned[peer.uuid]=Clock::now();
            }
            // Query only the required primitive, using the existing authenticated control RPC.
            const auto query=Json{{"op","capability_catalog"},{"session_id",""},
                {"params",{{"primitive_id",expected.at("id")},{"limit",128}}}};
            const auto catalog=transport_->call_remote_primitive(peer.uuid,"__task_result_v1__",query.dump(),context_.manifest().uuid);
            if(!catalog.success || !catalog.data.is_object())continue;
            bool compatible=false;
            for(auto item:catalog.data.value("items",Json::array())) {
                item.erase("node_uid");item.erase("availability");
                if(item==expected){compatible=true;break;}
            }
            if(!compatible)continue;
            const auto probe=transport_->call_remote_primitive(peer.uuid,"__task_result_v1__",
                Json{{"op","dynamic_probe"},{"session_id",""}}.dump(),context_.manifest().uuid);
            if(!probe.success || probe.data.value("dynamic_execution",0)!=2)continue;
            Json report={{"aggregator_step_id",step},{"aggregator_instance",scan.observation.event.at("instance_id")},
                {"generation",scan.observation.event.at("generation")},{"node_uid",peer.uuid},
                {"executor_incarnation",probe.data.at("incarnation")}};
            const Json request={{"op","replica_discovered"},{"session_id",sid},
                {"service_id",policy.at("owner")},{"report",report}};
            if(coordinator==context_.manifest().uuid)accept_replica_discovery(request,context_.manifest().uuid);
            else transport_->call_remote_primitive(coordinator,"__task_result_v1__",request.dump(),context_.manifest().uuid);
        }
    }
}

r2r::core::ExecutionResult TaskScheduler::accept_replica_discovery(const Json& request,const std::string& caller) {
    const auto sid=request.at("session_id").get<std::string>();
    const auto service=request.at("service_id").get<std::string>();
    const auto report=request.at("report");
    const auto node=report.at("node_uid").get<std::string>();
    Json expected;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        const auto session=active_sessions_.find(sid);
        if(session==active_sessions_.end() || closed_sessions_.count(sid) || session->second.coordinator_uid!=context_.manifest().uuid)
            return ExecutionResult::error("replica discovery requires an active coordinator session");
        const auto owner=session->second.steps.find(service);
        if(owner==session->second.steps.end())return ExecutionResult::error("unknown replica service");
        const auto params=Json::parse(owner->second.last_unit.params_json());
        if(!params.contains("__replica_policy"))return ExecutionResult::error("service does not support replicas");
        expected=primitive_capability_contract(params.at("__replica_policy").at("contract"));

    }
    const auto pools=task_control_->replicas().snapshot();
    auto pool=std::find_if(pools.begin(),pools.end(),[&](const Json& p) {
        return p.at("session_id")==sid && p.at("service_id")==service;
    });
    if(pool==pools.end() || !pool->at("topology_committed").get<bool>() ||
       pool->at("aggregator_node")!=caller || pool->at("aggregator_step_id")!=report.at("aggregator_step_id") ||
       pool->at("aggregator_instance")!=report.at("aggregator_instance") ||
       pool->at("topology_generation")!=report.at("generation"))
        return ExecutionResult::error("stale or unauthorized aggregator discovery report");
    if(node.empty() || node.size()>256 || report.at("executor_incarnation").get<std::string>().size()>256)
        return ExecutionResult::error("invalid discovered node identity");
    const bool local=node==context_.manifest().uuid;
    bool ready=local && accepting_;
    for(const auto& peer:transport_->get_peers())if(peer.uuid==node && peer.ready)ready=true;
    if(!ready)return ExecutionResult::error("discovered replica node is no longer ready");
    // Discovery is advisory. The coordinator rechecks the installed contract;
    // the targeted auction and Worker still enforce requirements and capacity.
    const auto catalog=capability_catalog({{"node_uid",node},{"primitive_id",expected.at("id")},{"limit",128}});
    bool compatible=false;
    for(auto item:catalog.at("items")) {
        item.erase("node_uid");item.erase("availability");
        if(item==expected){compatible=true;break;}
    }
    if(!compatible)return ExecutionResult::error("discovered replica primitive contract differs");
    const Json probe_request={{"op","dynamic_probe"},{"session_id",sid}};
    const auto probe=local ? handle_task_result(probe_request,context_.manifest().uuid) :
        transport_->call_remote_primitive(node,"__task_result_v1__",probe_request.dump(),context_.manifest().uuid);
    if(!probe.success || probe.data.value("dynamic_execution",0)!=2 ||
       probe.data.value("incarnation",std::string())!=report.at("executor_incarnation"))
        return ExecutionResult::error("discovered replica executor changed");
    return ExecutionResult::ok("Replica discovery recorded",task_control_->replicas().discovered(sid,service,caller,report));
}
} // namespace r2r::collab
