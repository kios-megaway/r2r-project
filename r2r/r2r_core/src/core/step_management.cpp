#include "r2r/core/daemon_server.hpp"
#include "r2r/core/resource_store.hpp"
#include "r2r/core/r2r_context.hpp"
#include "r2r/collab/task_scheduler.hpp"
#include "r2r/transport/transport_manager.hpp"
#include <chrono>
#include <future>
#include <mutex>
#include <regex>
#include <atomic>
#include <map>

namespace r2r::core {
struct StepManagementReplies {
    struct Pending {
        std::string topic, request_id;
        std::promise<json> promise;
        bool done=false;
    };
    std::mutex mutex;
    std::map<std::string,std::shared_ptr<Pending>> pending;
};
void DaemonServer::close_step_management() {
    std::lock_guard<std::mutex> lock(step_management_mutex_);
    if(step_management_replies_ && transport_mgr_)
        transport_mgr_->unsubscribe_control_snapshot("r2r/pubsub/step_management/*/*/reply");
    step_management_replies_.reset();
}
DaemonResponse DaemonServer::handle_step_management(const DaemonCommand& cmd) {
    if(!transport_mgr_ || !task_scheduler_)return DaemonResponse::error("runtime unavailable",json::object(),"RUNTIME_UNAVAILABLE");
    auto p=cmd.params;
    static const std::regex id("[A-Za-z0-9_-]{1,128}");
    if(cmd.command=="step_list") {
        if(!p.contains("session_id") || !p["session_id"].is_string() || !std::regex_match(p["session_id"].get<std::string>(),id))
            return DaemonResponse::error("invalid session_id",json::object(),"INVALID_ARGUMENT");
        const auto sid=p["session_id"].get<std::string>();
        if(!task_scheduler_->journal().get_session(sid))return DaemonResponse::error("unknown session",json::object(),"SESSION_NOT_FOUND");
        return DaemonResponse::ok("Step inventory",{{"accepted",true},{"steps",task_scheduler_->step_inventory(sid)}});
    }
    for(const auto* key:{"session_id","step_id"})
        if(!p.contains(key) || !p[key].is_string() || !std::regex_match(p[key].get<std::string>(),id))
            return DaemonResponse::error(std::string("invalid ")+key,json::object(),"INVALID_ARGUMENT");
    const auto sid=p["session_id"].get<std::string>(), step=p["step_id"].get<std::string>();
    const auto summary=task_scheduler_->journal().get_session(sid);
    if(!summary)return DaemonResponse::error("unknown session",json::object(),"SESSION_NOT_FOUND");
    const auto row=task_scheduler_->flow_step_state(sid,step);
    if(!row.is_null()) {
        if(cmd.command!="step_get")return DaemonResponse::error("this flow has no instance-level mutation capability; query children and manage the resident owner",{{"capabilities",row["capabilities"]}},"UNSUPPORTED_OPERATION");
        auto state=row;state["schema_version"]="r2r.step.state.v1";state["session_id"]=sid;
        state["mode"]=row["kind"];state["instance_id"]=sid+"/"+step;
        state["config"]=json::object();state["applied_config"]=json::object();
        state["config_schema"]=nullptr;state["generation"]=0;state["desired_revision"]=0;state["applied_revision"]=0;
        state["restart_required"]=false;state["operation"]=nullptr;state["error"]=row.value("error_detail",json());
        state["health"]={{"state",row.value("state",std::string("UNKNOWN"))}};
        return DaemonResponse::ok("Flow step state",{{"accepted",true},{"live",summary->status=="RUNNING"},{"state",state}});
    }
    auto journal_state=[&](bool unavailable) -> DaemonResponse {
        const auto events=task_scheduler_->journal().get_events(sid);
        for(auto it=events.rbegin();it!=events.rend();++it)if(it->step_id==step) {
            const bool terminal=it->status=="COMPLETED" || it->status=="FAILED" || it->status=="CANCELLED" || it->status=="TIMEOUT";
            const auto state=terminal?it->status:"UNKNOWN";
            json snapshot={{"schema_version","r2r.step.state.v1"},{"session_id",sid},{"step_id",step},
                {"state",state},{"last_observed_state",it->status},{"session_state",summary->status},
                {"error_detail",it->error_detail},{"updated_at_us",it->timestamp_us},{"endpoint_unavailable",unavailable},
                {"kind","primitive"},{"mode","step"},{"instance_id",sid+"/"+step},{"config",json::object()},{"applied_config",json::object()},
                {"config_schema",nullptr},{"generation",0},{"desired_revision",0},{"applied_revision",0},{"restart_required",false},{"operation",nullptr},{"error",nullptr},
                {"children",json::array()},{"parent_step_id",""},{"interface",json::object()},
                {"capabilities",{{"query",true},{"children",false},{"configure",false},{"restart",false},{"bind_resource",false}}}};
            for(const auto& entry:task_scheduler_->step_inventory(sid))if(entry.value("step_id",std::string())==step)
                for(const auto* key:{"interface","parent_step_id","children","service_id"})if(entry.contains(key))snapshot[key]=entry[key];
            return DaemonResponse::ok("Journal step state",{{"accepted",true},{"live",false},{"state",snapshot}});
        }
        return DaemonResponse::ok("No runtime state observed",{{"accepted",false},{"code","STATE_UNAVAILABLE"},
            {"live",false},{"session_id",sid},{"step_id",step}});
    };
    if(summary->status!="RUNNING") {
        if(cmd.command!="step_get")return DaemonResponse::error("session is not running; completed actions cannot be replayed",json::object(),"SESSION_NOT_RUNNING");
        // Cancellation acknowledgement is not proof that device cleanup ended.
        // Keep querying the live owner until its endpoint actually closes.
    }
    const bool mutation=cmd.command!="step_get";
    if(cmd.command=="step_bind_resource") {
        if(!p.contains("field") || !p["field"].is_string() || !std::regex_match(p["field"].get<std::string>(),std::regex("[A-Za-z_][A-Za-z0-9_]{0,127}")))
            return DaemonResponse::error("field must name a top-level string property in config_schema",json::object(),"INVALID_ARGUMENT");
        try {
            auto package=ResourceStore().get(p.at("package_id").get<std::string>());
            p["reference"]=package["reference"];
        } catch(const ResourceStoreError& e) {return DaemonResponse::error(e.what(),json::object(),e.code);}
          catch(const std::exception& e) {return DaemonResponse::error(e.what(),json::object(),"INVALID_ARGUMENT");}
        // Resource stores are node-local. Do not silently bind another node to a local path.
        bool local=false;
        for(const auto& row:task_scheduler_->step_inventory(sid))if(row.value("step_id",std::string())==step)
            local=context_ && row.value("node_uid",std::string())==context_->manifest().uuid;
        if(!local)return DaemonResponse::error("connect to the owner node Daemon and import the package there",json::object(),"RESOURCE_NODE_MISMATCH");
    }
    static std::atomic<uint64_t> next{0};
    // Distinct exchange identities let callers reuse idempotency keys concurrently.
    const auto exchange=std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+"_"+std::to_string(++next);
    if(p.contains("request_id") && !p["request_id"].is_string())return DaemonResponse::error("request_id must be a string",json::object(),"INVALID_ARGUMENT");
    auto request_id=p.value("request_id",std::string("query_"+exchange));
    if(!std::regex_match(request_id,id))return DaemonResponse::error("invalid request_id",json::object(),"INVALID_ARGUMENT");
    if(mutation && (!p.contains("request_id") || !p.contains("instance_id") || !p["instance_id"].is_string() ||
                    !p.contains("expected_revision") || !p["expected_revision"].is_number_integer()))
        return DaemonResponse::error("mutation requires request_id, instance_id and expected_revision from step_get",json::object(),"INVALID_ARGUMENT");
    const auto root="r2r/pubsub/step_management/"+sid+"/"+step;
    // One bounded reply multiplexer. Polling does not create a publisher per query
    // in the resident Worker, or collide with another caller's subscription.
    std::shared_ptr<StepManagementReplies> replies;
    {
        std::lock_guard<std::mutex> lock(step_management_mutex_);
        if(!step_management_replies_) {
            auto state=std::make_shared<StepManagementReplies>();
            transport_mgr_->subscribe_task_control("r2r/pubsub/step_management/*/*/reply",
                [state](const std::string& topic,std::string_view raw) {
                    try {
                        auto value=json::parse(raw);
                        if(!value.is_object())return;
                        const auto exchange_id=value.value("reply_id",std::string());
                        std::lock_guard<std::mutex> lock(state->mutex);
                        auto it=state->pending.find(exchange_id);
                        if(it==state->pending.end())return;
                        auto& pending=*it->second;
                        if(pending.done || pending.topic!=topic || pending.request_id!=value.value("request_id",std::string()))return;
                        pending.done=true;pending.promise.set_value(std::move(value));
                    }catch(const std::exception&){}
                });
            step_management_replies_=state;
        }
        replies=step_management_replies_;
    }
    auto reply=std::make_shared<StepManagementReplies::Pending>();
    reply->topic=root+"/reply";reply->request_id=request_id;
    auto future=reply->promise.get_future();
    const auto reply_id="exchange_"+exchange;
    {
        std::lock_guard<std::mutex> lock(replies->mutex);
        if(replies->pending.size()>=128)return DaemonResponse::error("step management request limit reached",json::object(),"BUSY");
        replies->pending[reply_id]=reply;
    }
    auto remove_pending=[&]{std::lock_guard<std::mutex> lock(replies->mutex);replies->pending.erase(reply_id);};
    json request={{"schema_version","r2r.step.command.v1"},{"session_id",sid},{"step_id",step},
        {"request_id",request_id},{"reply_id",reply_id},{"command",cmd.command.substr(5)}};
    for(const auto* key:{"instance_id","expected_revision","expected_generation","config","field","reference"})if(p.contains(key))request[key]=p[key];
    try {
        transport_mgr_->publish_task_control(root+"/command",request);
        const bool received=future.wait_for(std::chrono::milliseconds(1000))==std::future_status::ready;
        remove_pending();
        if(received) {
            auto value=future.get();value.erase("reply_id");value["live"]=true;
            return DaemonResponse::ok("Step management response",value);
        }
    }catch(...) {remove_pending();throw;}
    if(!mutation)return journal_state(true);
    // Never interpret transport timeout as a failed mutation or retry a physical action.
    return DaemonResponse::ok("Step endpoint did not acknowledge; query before retry",
        {{"accepted",false},{"code",mutation?"OUTCOME_UNKNOWN":"STATE_UNAVAILABLE"},
         {"request_id",request_id},{"live",false},{"session_id",sid},{"step_id",step}});
}
} // namespace r2r::core
