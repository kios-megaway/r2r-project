#include "r2r/collab/task_scheduler.hpp"
#include "r2r/collab/task_control.hpp"
#include <future>
#include <chrono>
#include "r2r/transport/transport_manager.hpp"

namespace r2r::collab {
using Json=nlohmann::json;
std::shared_ptr<SessionDebugger> TaskScheduler::debug_controller(const std::string& sid) {
    if(!debug_session_count_.load(std::memory_order_relaxed))return {};
    std::lock_guard<std::mutex> lock(tasks_mutex_);auto it=debug_sessions_.find(sid);
    return it==debug_sessions_.end()?nullptr:it->second;
}
bool TaskScheduler::debug_enabled(const std::string& sid) {
    return bool(debug_controller(sid));
}
void TaskScheduler::observe_debug_log(const Json& data) {
    if(!debug_session_count_.load(std::memory_order_relaxed) && !data.contains("invocation_id"))return;
    // Every peer sees the legacy wildcard log topic. The originating daemon
    // alone journals/forwards it, preventing duplicate coordinator records.
    const auto origin=data.value("node_uid",std::string());
    if(!origin.empty() && origin!=context_.manifest().uuid)return;
    const auto sid=data.value("session_id",std::string());
    const auto step=data.value("step_id",std::string());
    std::string coordinator;
    if(!debug_enabled(sid)) {
        // Executor sessions have no controller: admission belongs to the remote
        // coordinator. Only tagged debug logs enter this lookup/forwarding path.
        if(!data.contains("invocation_id"))return;
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);
        if(session==active_sessions_.end())return;
        auto info=session->second.steps.find(step);
        if(info==session->second.steps.end())return;
        const auto params=Json::parse(info->second.last_unit.params_json());
        if(!params.value("__debug_trace",false))return;
        coordinator=session->second.coordinator_uid;
        if(coordinator==context_.manifest().uuid)return;
    }
    TaskEvent event;event.session_id=sid;event.step_id=step;
    event.status="LOG";event.node_uid=data.value("node_uid",context_.manifest().uuid);
    event.attempt=data.value("attempt",1);
    event.execution_binding=Json::object();for(const auto* key:{"invocation_id","parent_id","batch_id","instance_id","generation","service_id"})
        if(data.contains(key))event.execution_binding[key]=data[key];
    if(!coordinator.empty())event.execution_binding["__trace_coordinator"]=coordinator;
    event.action=data.value("primitive",std::string());event.result=data;
    event.timestamp_us=data.value("timestamp_us",int64_t(0));
    emit_event(event);
}
Json TaskScheduler::channel_capture(const Json& options) {
    if (!options.is_object()) throw std::invalid_argument("capture options must be an object");
    const std::set<std::string> fields = {"action", "session_id", "capture_id", "channels", "duration_ms", "max_hz", "max_sample_bytes", "max_storage_bytes", "max_frames", "queue_bytes", "capture_blobs", "offset", "limit", "after"};
    for (const auto& field : options.items()) if (!fields.count(field.key())) throw std::invalid_argument("unknown capture field: " + field.key());
    const auto stats = journal_.stats();
    const auto root = stats.value("persistent", false) ? stats.value("log_dir", std::string()) : std::string();
    if (options.value("action", "status") == "channels") {
        const auto sid = options.at("session_id").get<std::string>();
        const bool debug = debug_enabled(sid);
        Json channels = Json::array();
        std::lock_guard<std::mutex> lock(tasks_mutex_); auto session = active_sessions_.find(sid);
        if (session == active_sessions_.end()) throw std::invalid_argument("unknown active session");
        for (const auto& step : session->second.steps) {
            auto params = Json::parse(step.second.last_unit.params_json(), nullptr, false);
            if (!params.is_object()) continue;
            const auto tunnels = params.value("__tunnels", Json::object());
            for (const auto& entry : tunnels.items()) {
                const auto& channel = entry.value();
                if (channel.value("direction", entry.key().rfind("in:", 0) == 0 ? "input" : "output") != "output") continue;
                const auto colon = entry.key().find(':');
                channels.push_back({{"step_id", step.first}, {"port", channel.value("primitive_port", colon == std::string::npos ? entry.key() : entry.key().substr(colon + 1))},
                    {"transport", channel.value("type", Json("websocket"))}, {"producer_node_uid", step.second.current_node_uid}});
            }
        }
        return {{"session_id", sid}, {"debug_enabled", debug}, {"channels", channels}};
    }
    if (options.value("action", "status") != "start") return stream_captures_.command(root, options);
    const auto sid = options.at("session_id").get<std::string>();
    if (!debug_enabled(sid)) throw std::invalid_argument("capture requires an active debug session");
    const auto& selected = options.at("channels");
    if (!selected.is_array() || selected.empty() || selected.size() > 16) throw std::invalid_argument("select 1..16 channels");
    Json channels = Json::array(); std::set<std::string> seen;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session = active_sessions_.find(sid);
        if (session == active_sessions_.end()) throw std::invalid_argument("unknown active session");
        for (const auto& selection : selected) {
            const auto step = selection.at("step_id").get<std::string>(), port = selection.at("port").get<std::string>();
            auto found = session->second.steps.find(step);
            if (found == session->second.steps.end()) throw std::invalid_argument("unknown step");
            auto params = Json::parse(found->second.last_unit.params_json());
            auto tunnels = params.value("__tunnels", Json::object());
            auto stream = tunnels.find("out:" + port); if (stream == tunnels.end()) stream = tunnels.find(port);
            if (stream == tunnels.end() || stream->value("direction", std::string("output")) != "output") throw std::invalid_argument("unknown output stream port");
            const auto type = stream->value("type", Json("websocket")); bool mirror = type == "shm" || type == 1;
            auto topic = stream->at("topic").get<std::string>(); if (mirror) topic += "/__r2r_debug";
            if (!seen.insert(topic).second) throw std::invalid_argument("duplicate channel");
            channels.push_back({{"step_id", step}, {"port", port}, {"topic", topic}, {"mirror", mirror},
                {"collector_node_uid", context_.manifest().uuid}, {"producer_node_uid", found->second.current_node_uid}});
        }
    }
    auto recording_options = options;
    recording_options["collector_node_uid"] = context_.manifest().uuid;
    recording_options["collector_cluster_synced"] = context_.time().is_cluster_synced();
    recording_options["collector_ntp_synced"] = context_.time().is_ntp_synced();
    return stream_captures_.start(root, recording_options, channels,
        [transport = transport_](const std::string& topic, std::function<void(std::string_view)> cb) { return transport->tap_stream(topic, std::move(cb)); },
        [transport = transport_](const std::string& topic, const Json& lease) { transport->publish_task_control(topic + "/__capture", lease); },
        [transport = transport_](const std::string& key, int timeout, std::string& data) { return transport->capture_blob(key, timeout, data); });
}
Json TaskScheduler::capture_stream(const std::string& sid,const std::string& step,const std::string& port,int timeout,size_t max_bytes) {
    if(!debug_enabled(sid))throw std::invalid_argument("stream capture requires an active debug session");
    std::string topic;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);auto session=active_sessions_.find(sid);
        if(session==active_sessions_.end() || !session->second.steps.count(step))throw std::invalid_argument("unknown active step");
        const auto params=Json::parse(session->second.steps.at(step).last_unit.params_json());
        const auto tunnels=params.value("__tunnels",Json::object());
        auto selected=tunnels.find("out:"+port);if(selected==tunnels.end())selected=tunnels.find(port);
        if(selected==tunnels.end() || selected->value("direction",std::string("output"))!="output")throw std::invalid_argument("unknown output stream port");
        const auto type=selected->value("type",Json("websocket"));
        topic=selected->at("topic").get<std::string>();
        if(type=="shm" || type==1)topic+="/__r2r_debug";
    }
    auto sample=transport_->capture_stream(topic,timeout,max_bytes);
    if(!sample.received)return {{"available",false},{"reason","no_sample_in_window"}};
    auto artifact=journal_.store_artifact(sample.data);
    artifact["truncated"]=sample.truncated;artifact["capture_limit_bytes"]=1048576;artifact["capture_limit_reached"]=sample.truncated;artifact["original_size_bytes"]=sample.original_size;
    TaskEvent event;event.session_id=sid;event.step_id=step;event.status="STREAM_SAMPLE";
    event.result={{"port",port},{"sample",artifact}};event.node_uid=context_.manifest().uuid;
    event.timestamp_us=context_.time().get_time_us();const auto cursor=journal_.append(event);artifact["cursor"]=cursor;
    return artifact;
}
Json TaskScheduler::execution_readiness(const std::string& sid) {
    Json result={{"session_id",sid},{"pending",Json::array()},{"running",Json::array()},{"debug",debug_state(sid)}};
    std::lock_guard<std::mutex> lock(tasks_mutex_);
    result["observed_at_us"]=context_.time().get_time_us();
    for(const auto& task:pending_tasks_)if(task->unit.task_session_id()==sid)
        result["pending"].push_back({{"step_id",task->unit.step_uuid()},{"remaining_dependencies",task->remaining_dependencies},
            {"satisfied_signals",task->satisfied_signals},{"dependency_logic",task->dependency_logic},
            {"reason",task->awaiting_launch?"coordinator_admission":"dependencies"}});
    for(const auto& [_,task]:running_tasks_)if(task->unit.task_session_id()==sid)
        result["running"].push_back({{"step_id",task->unit.step_uuid()}});
    return result;
}
void TaskScheduler::debug_report(const std::string& sid,const std::shared_ptr<SessionDebugger>& controller) {
    auto state=controller->snapshot();
    if(state["state"]=="CLOSED")return;
    TaskEvent event;event.session_id=sid;event.status="DEBUG_STATE";event.result=std::move(state);
    event.node_uid=context_.manifest().uuid;event.timestamp_us=context_.time().get_time_us();emit_event(event);
}
Json TaskScheduler::debug_state(const std::string& sid) {
    std::shared_ptr<SessionDebugger> controller;
    {std::lock_guard<std::mutex> lock(tasks_mutex_);auto it=debug_sessions_.find(sid);if(it!=debug_sessions_.end())controller=it->second;}
    if(controller)return controller->snapshot();
    auto historical=journal_.snapshot(sid)["debug"];
    if(historical.is_object()){historical["state"]="CLOSED";return historical;}
    return Json{{"enabled",false},{"state","UNAVAILABLE"}};
}
Json TaskScheduler::debug_control(const std::string& sid,const std::string& action,const Json& params) {
    std::shared_ptr<SessionDebugger> controller;
    {std::lock_guard<std::mutex> lock(tasks_mutex_);auto it=debug_sessions_.find(sid);if(it!=debug_sessions_.end())controller=it->second;}
    if(!controller)throw std::invalid_argument("session is not an active debug session");
    auto result=controller->control(action,params);debug_report(sid,controller);return result;
}
r2r::core::ExecutionResult TaskScheduler::debug_service_call(const std::string& sid,const std::string& step,
        const Json& params,const std::shared_ptr<std::atomic<bool>>& flag) {
    auto controller=debug_controller(sid);
    if(!controller)return task_control_->run("R2R.Control.ServiceCall",sid,step,params,flag);
    auto admitted=std::make_shared<std::promise<void>>();auto ready=admitted->get_future();
    if(!controller->admit(step,false,[admitted]{admitted->set_value();},params.value("__definition_id",std::string()))) {
        debug_report(sid,controller);
        // Arbitration already owns a dedicated async decision thread, never a shared pool worker.
        while(ready.wait_for(std::chrono::milliseconds(20))!=std::future_status::ready) {
            if(flag->load() || controller->snapshot()["state"]=="CLOSED")return r2r::core::ExecutionResult::error("debug admission cancelled");
        }
    }
    auto guard=std::shared_ptr<void>(nullptr,[&](void*) {controller->settled(step);debug_report(sid,controller);});
    TaskEvent event;event.session_id=sid;event.step_id=step;event.action="R2R.Control.ServiceCall";
    event.execution_binding={{"invocation_id",sid+"/"+step},{"parent_id",""},{"batch_id",sid+"/arbitration"},
        {"definition_id",params.value("__definition_id",std::string())}};
    event.node_uid=context_.manifest().uuid;event.timestamp_us=context_.time().get_time_us();event.status="RUNNING";emit_event(event);
    const auto begin=std::chrono::steady_clock::now();
    auto debug_params=params;debug_params["__debug_trace"]=true;
    debug_params["__invocation"]={{"invocation_id",sid+"/"+step},{"parent_id",""},{"batch_id",sid+"/arbitration"}};
    bool capture=false;
    {std::lock_guard<std::mutex> lock(tasks_mutex_);capture=debug_capture_inputs_.count(sid)>0;}
    if(capture) {
        auto input=event;input.status="INPUT_RESOLVED";input.result={{"params",debug_params},{"blob_count",0}};emit_event(input);
    }
    r2r::core::ExecutionResult result;
    try {result=task_control_->run("R2R.Control.ServiceCall",sid,step,debug_params,flag);}
    catch(const std::exception& error) {result=r2r::core::ExecutionResult::error(error.what());}
    event.duration_ms=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-begin).count();
    event.status=result.success?"COMPLETED":"FAILED";event.timestamp_us=context_.time().get_time_us();
    event.result=result.data;event.error_detail=result.success?"":result.message;
    event.error_class=result.success?ErrorClass::None:flag->load()?ErrorClass::Cancelled:ErrorClass::PrimitiveError;
    emit_event(event);
    return result;
}
}
