#include "r2r/collab/task_scheduler.hpp"
#include "r2r/collab/foreach_plan.hpp"
#include "r2r/collab/plan_validator.hpp"
#include "r2r/core/python_process_pool.hpp"
#include "r2r/transport/transport_manager.hpp"
#include <chrono>
#include <algorithm>
#include <set>
namespace r2r::collab {
using json=nlohmann::json;
namespace {
struct Snapshot {
    std::mutex mutex;
    std::string first;
    bool changed=false;
};
}
bool TaskScheduler::start_foreach(const json& plan,const std::string& name,const std::string& sid,const json& params) {
    if(!catalog_ || !params.empty()) {
        emit_session_failure(sid,name,"foreach requires catalog; runtime parameter overrides are not supported");return false;
    }
    auto valid=validate_plan(plan,*catalog_);
    if(!valid.valid) {emit_session_failure(sid,name,valid.to_json().dump());return false;}
    bool busy=false;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        if(foreach_stopping_ || cancel_token_ || !accepting_)return false;
        // v1 explicitly reserves one coordinator for one foreach task; no claim of
        // production cross-task hardware leases. Reject, never silently compete.
        busy=!active_sessions_.empty();
        if(!busy) {
            ActiveSession s;s.session_id=sid;s.task_name=name;s.foreach_managed=true;
            active_sessions_[sid]=s;
        }
    }
    if(busy) {emit_session_failure(sid,name,"foreach v1 needs an idle coordinator");return false;}
    TaskEvent start;start.session_id=sid;start.task_name=name;start.status="FOREACH_WAITING";
    start.step_id=parse_foreach(plan).group_id;start.node_uid=context_.manifest().uuid;
    start.timestamp_us=context_.time().get_time_us();
    if(plan.contains("metadata") && plan["metadata"].is_object()) {
        if(plan["metadata"].contains("context_id") && plan["metadata"]["context_id"].is_string())start.context_id=plan["metadata"]["context_id"];
        if(plan["metadata"].contains("description") && plan["metadata"]["description"].is_string())start.task_description=plan["metadata"]["description"];
    }
    emit_event(start);
    std::lock_guard<std::mutex> lock(foreach_mutex_);
    for(auto it=foreach_jobs_.begin();it!=foreach_jobs_.end();) {
        if(it->wait_for(std::chrono::seconds(0))==std::future_status::ready) {it->get();it=foreach_jobs_.erase(it);}else ++it;
    }
    foreach_jobs_.push_back(std::async(std::launch::async,[this,plan,name,sid]{run_foreach(plan,name,sid);}));
    return true;
}
void TaskScheduler::run_foreach(json plan,std::string name,std::string sid) {
    auto description=parse_foreach(plan);
    auto snapshot=std::make_shared<Snapshot>();
    const auto topic=sid+"/"+description.source_tunnel;
    bool subscribed=false;
    bool group_terminal=false;
    auto alive=[&] {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        return !foreach_stopping_ && !cancel_token_ && accepting_ && active_sessions_.count(sid) && active_sessions_[sid].foreach_managed;
    };
    auto event=[&](const std::string& status,const json& result) {
        TaskEvent e;e.session_id=sid;e.task_name=name;e.step_id=status.rfind("SESSION_",0)==0?"":description.group_id;
        if(status=="COMPLETED"||status=="FAILED"||status=="CANCELLED")group_terminal=true;
        e.status=status;e.result=result;
        if(status=="FAILED") {e.error_class=ErrorClass::Precondition;e.error_detail=result.value("detail","");}
        e.node_uid=context_.manifest().uuid;e.timestamp_us=context_.time().get_time_us();emit_event(e);
    };
    const auto debugger=debug_controller(sid);
    const auto now=[&] {return debugger?debugger->clock():std::chrono::steady_clock::now();};
    auto deadline=now()+std::chrono::milliseconds(description.timeout_ms);
    try {
        transport_->subscribe_control_snapshot(topic,[snapshot](std::string_view bytes) {
            std::lock_guard<std::mutex> lock(snapshot->mutex);
            if(bytes.size()>65536) {snapshot->changed=true;return;}
            if(snapshot->first.empty())snapshot->first=std::string(bytes);
            else if(snapshot->first!=bytes)snapshot->changed=true;
        });subscribed=true;
        // Shape compile declares stable producer topics and performs auctions, but
        // never dispatches finite actions before a batch is actually accepted.
        auto preview=expand_foreach(plan);
        for(auto& s:preview["steps"])if(s["step_id"]==description.source_step)s["params"]["__goal_kind"]="batch";
        auto bootstrap=compile_dag(preview,name,sid,{},true);
        if(bootstrap.empty())throw std::runtime_error("foreach bootstrap compilation failed");
        std::set<std::string> producers;
        for(const auto& s:description.backgrounds)producers.insert(s["step_id"].get<std::string>());
        std::vector<r2r::proto::DistributedTaskUnit> sources;
        for(const auto& [node,units]:bootstrap)for(const auto& u:units)if(producers.count(u.step_uuid()))sources.push_back(u);
        if(sources.size()!=producers.size())throw std::runtime_error("foreach bootstrap producers missing");
        if(!alive() || !handle_dispatch(sid,context_.manifest().uuid,sources,{},true))throw std::runtime_error("foreach bootstrap cancelled");
        std::string first;
        while(alive() && now()<deadline) {
            {std::lock_guard<std::mutex> lock(snapshot->mutex);if(snapshot->changed)throw std::runtime_error("batch snapshot changed");first=snapshot->first;}
            for(const auto& e:(debugger?journal_.state_events(sid):journal_.recent_events(sid)))if(e.status=="FAILED"||e.status=="TIMEOUT")throw std::runtime_error("foreach producer failed: "+e.step_id);
            if(!first.empty())break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if(!alive())throw std::runtime_error("foreach stopped before batch acceptance");
        if(first.empty())throw std::runtime_error("foreach goal timeout");
        // Reject duplicate JSON fields instead of accepting last-write-wins input.
        std::vector<std::set<std::string>> keys;
        auto callback=[&](int,json::parse_event_t type,json& parsed) {
            if(type==json::parse_event_t::object_start)keys.emplace_back();
            else if(type==json::parse_event_t::key && !keys.back().insert(parsed.get<std::string>()).second)throw std::runtime_error("duplicate batch JSON key");
            else if(type==json::parse_event_t::object_end)keys.pop_back();return true;
        };
        if(now()>=deadline)throw std::runtime_error("foreach deadline exceeded before materialization");
        auto batch=validate_foreach_batch(json::parse(first,callback),sid);
        auto expanded=expand_foreach(plan,batch,sid);
        for(auto& s:expanded["steps"])if(s["step_id"]==description.source_step)s["params"]["__goal_kind"]="batch";
        auto safe=expanded;
        for(auto& step:safe["steps"])if(step.contains("params")) {step["params"].erase("__foreach_goal");step["params"].erase("__goal_kind");}
        auto valid=validate_plan(safe,*catalog_);
        if(!valid.valid)throw std::runtime_error("materialized plan validation: "+valid.to_json().dump());
        auto compiled=compile_dag(expanded,name,sid,{},true);
        if(compiled.empty())throw std::runtime_error("foreach materialization failed");
        { json allocation;
          {std::lock_guard<std::mutex> lock(tasks_mutex_);if(active_sessions_.count(sid))allocation=active_sessions_[sid].compilation_result;}
          TaskEvent e;e.session_id=sid;e.task_name=name;e.status="COMPILATION_COMPLETED";e.result=allocation;
          e.node_uid=context_.manifest().uuid;e.timestamp_us=context_.time().get_time_us();emit_event(e);
        }
        event("RUNNING",{{"kind","foreach"},{"items",batch["items"].size()},{"batch_id",batch["request_id"]},{"batch_sha256",batch["goal_sha256"]}});
        std::vector<r2r::proto::DistributedTaskUnit> actions;
        for(const auto& [node,units]:compiled)for(const auto& u:units)if(!producers.count(u.step_uuid()))actions.push_back(u);
        if(now()>=deadline)throw std::runtime_error("foreach deadline exceeded before action dispatch");
        if(!alive() || !handle_dispatch(sid,context_.manifest().uuid,actions,{},true))throw std::runtime_error("foreach dispatch cancelled");
        std::set<std::string> completed,reported;
        std::set<std::string> required;
        for(const auto& u:actions)required.insert(u.step_uuid());
        bool group_done=false;
        while(alive() && now()<deadline) {
            {std::lock_guard<std::mutex> lock(snapshot->mutex);if(snapshot->changed)throw std::runtime_error("batch snapshot changed during execution");}
            // Local journal result is written before success signals: completion is
            // unique by physical ID, not by counting possibly repeated notifications.
            for(const auto& e:(debugger?journal_.state_events(sid):journal_.recent_events(sid))) {
                if(e.status=="FAILED" || e.status=="TIMEOUT")throw std::runtime_error("foreach required step/producer failed: "+e.step_id);
                if(e.status=="COMPLETED")completed.insert(e.step_id);
            }
            for(size_t i=0;i<batch["items"].size();++i) {
                auto tail=foreach_item_tail(description,i);
                if(completed.count(tail)&&reported.insert(tail).second)
                    event("FOREACH_ITEM_COMPLETED",{{"item_index",i},{"batch_id",batch["request_id"]}});
            }
            if(!group_done&&reported.size()==batch["items"].size()) {
                event("COMPLETED",{{"kind","foreach"},{"items",reported.size()},{"batch_id",batch["request_id"]}});group_done=true;
            }
            bool done=true;for(const auto& step:required)if(!completed.count(step))done=false;
            if(done) {
                // Finish task-owned producers before publishing session completion.
                // Otherwise an immediate next task can collide with the old WS port.
                r2r::core::PythonProcessPool::instance().cancel_session(sid);
                bool drained=false;
                auto cleanup_deadline=std::chrono::steady_clock::now()+std::min(deadline-now(),std::chrono::steady_clock::duration(std::chrono::seconds(5)));
                while(alive() && std::chrono::steady_clock::now()<cleanup_deadline) {
                    drained=true;
                    {std::lock_guard<std::mutex> lock(tasks_mutex_);
                     for(const auto& [id,task]:running_tasks_)if(task->unit.task_session_id()==sid)drained=false;}
                    if(drained)break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                if(!alive())throw std::runtime_error("foreach cancelled during producer cleanup");
                if(!drained)throw std::runtime_error("foreach producer cleanup timeout");
                bool claimed=false;
                {
                    std::lock_guard<std::mutex> lock(tasks_mutex_);
                    if(!cancel_token_ && active_sessions_.count(sid)) {active_sessions_.erase(sid);claimed=true;}
                }
                if(claimed) {
                    event("SESSION_COMPLETED",{{"items",batch["items"].size()}});
                    cleanup_session_blobs(sid);
                }
                if(subscribed)transport_->unsubscribe_control_snapshot(topic);return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if(alive())throw std::runtime_error("foreach deadline exceeded");
    }catch(const std::exception& e) {
        if(alive()) {
            event("FAILED",{{"kind","foreach"},{"detail",e.what()}});
            abort_session_internal(sid,true);
        }
    }
    if(!group_terminal) {
        auto summary=journal_.get_session(sid);
        bool cancelled=cancel_token_ || foreach_stopping_ || (summary && summary->status=="CANCELLED");
        event(cancelled?"CANCELLED":"FAILED",{{"kind","foreach"},{"detail","group stopped with session"}});
    }
    if(subscribed)transport_->unsubscribe_control_snapshot(topic);
}
}
