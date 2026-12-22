#include <r2r/collab/task_composition.hpp>
#include <r2r/collab/task_data.hpp>
#include <r2r/collab/task_arbitration.hpp>
#include <r2r/collab/conversation.hpp>
#include <r2r/collab/device_authority.hpp>
#include <random>
#include <r2r/collab/task_scheduler.hpp>
#include <r2r/core/request_contract.hpp>
#include <r2r/collab/task_control.hpp>
#include <r2r/collab/plan_validator.hpp>
#include <r2r/core/primitive_catalog.hpp>
#include <r2r/core/python_process_pool.hpp>
#include <r2r/transport/transport_manager.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <regex>

namespace r2r::collab {
using Json=nlohmann::json;
using Clock=std::chrono::steady_clock;
namespace {
enum class HarnessAblationMode { Full, NoUs, NoFreshness, PessimisticLock };
HarnessAblationMode harness_ablation_mode() {
    const char* raw = std::getenv("R2R_HARNESS_ABLATION_MODE");
    if (!raw || !*raw) return HarnessAblationMode::Full;
    if (std::strcmp(raw, "no_us") == 0) return HarnessAblationMode::NoUs;
    if (std::strcmp(raw, "no_freshness") == 0) return HarnessAblationMode::NoFreshness;
    if (std::strcmp(raw, "pessimistic_lock") == 0) return HarnessAblationMode::PessimisticLock;
    return HarnessAblationMode::Full;
}
bool harness_timing_enabled() {
    const char* raw = std::getenv("R2R_HARNESS_TIMING");
    return raw && raw[0] == '1';
}
int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
}
using TriggerSamples = std::map<std::string, std::shared_ptr<const Json>>;
struct ServiceTrigger {
    std::string service;
    std::shared_ptr<const Json> event;
    TriggerSamples matched;
};
struct ArbitrationSession {
    std::string sid,name;
    Json blueprint;
    Json runtime=Json::object();
    std::mutex mutex;
    std::mutex admission;
    std::unique_ptr<Conversation> conversation;
    std::condition_variable changed;
    std::deque<Json> inbox;
    std::deque<ServiceTrigger> triggers;
    std::map<std::string, std::vector<std::string>> trigger_services;
    std::map<std::string, TriggerSamples> trigger_rounds;
    std::map<std::string,std::deque<Json>> samples;
    std::deque<TaskEvent> terminals;
    std::map<std::string,std::string> seen;
    std::map<std::string,std::string> bindings;
    uint64_t sequence=0;
    bool closed=false;
    bool decision_in_flight=false;
    std::string phase="STARTING";
    std::map<std::string,uint64_t> streams;
    uint64_t stream_revision=0;
};
namespace {
bool ident(const Json& v) {return v.is_string() && std::regex_match(v.get<std::string>(),std::regex("[A-Za-z0-9_-]{1,128}"));}
int64_t now_ms() {return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();}
std::optional<TriggerSamples> match_trigger(const Json& rule, const TriggerSamples& round,
                                            const std::string& source, const std::shared_ptr<const Json>& event,
                                            const Json& definitions, int64_t now) {
    if (rule.is_string()) {
        const auto& id=rule.get_ref<const std::string&>();
        if (id==source) return TriggerSamples{{id,event}};
        auto found=round.find(id);
        if (found==round.end() || now-found->second->at("timestamp_ms").get<int64_t>()>
            definitions.at(id).value("max_age_ms",60000)) return std::nullopt;
        return TriggerSamples{{id,found->second}};
    }
    const bool all=rule.contains("and");
    std::optional<TriggerSamples> matched;
    if (all) matched.emplace();
    for (const auto& operand:rule.begin().value()) {
        auto branch=match_trigger(operand,round,source,event,definitions,now);
        if (all) {
            if (!branch) return std::nullopt;
            matched->merge(*branch);
        } else if (branch) {
            if (branch->count(source)) return branch;
            if (!matched) matched=std::move(branch);
        }
    }
    return matched;
}
void rename_values(Json& v,const std::map<std::string,std::string>& names) {
    if(v.is_object() && (v.contains("from") || v.contains("$ref"))) {
        auto key=v.contains("from")?"from":"$ref";
        if(v[key].is_string()) {auto path=v[key].get<std::string>();if(path.rfind("steps.",0)==0) {
            auto end=path.find('.',6);auto id=path.substr(6,end-6);
            if(names.count(id))v[key]="steps."+names.at(id)+(end==std::string::npos?"":path.substr(end));
        }}
    } else if(v.is_object()) {
        for(auto& item:v.items())if(item.key()!="__composition" && item.key()!="__composition_services" && item.key()!="__composition_request" && item.key()!="__composition_event" && item.key()!="__composition_sources")rename_values(item.value(),names);
    } else if(v.is_array())for(auto& c:v)rename_values(c,names);
}
void rename_logic(Json& v,const std::map<std::string,std::string>& names) {
    if(v.is_string()) {auto text=v.get<std::string>();auto dot=text.find('.');auto id=text.substr(0,dot);if(names.count(id))v=names.at(id)+(dot==std::string::npos?"":text.substr(dot));}
    else if(v.is_structured())for(auto& c:v)rename_logic(c,names);
}
Json check_slots(const Json& scope,const Json& slots) {
    if(!slots.is_object())throw std::invalid_argument("Intent slots must be an object");
    if(!scope.contains("slots_schema"))return slots;
    return r2r::core::normalize_request_value(slots,scope["slots_schema"],"slots");
}
struct Frame {
    std::string id,key,intent,scope_parent,member,parent_id,business_id,return_to;
    Json trace_origin=Json::object();
    Json slots=Json::object(),resume=Json(),results=Json::object(),public_result=Json::object(),checkpoints=Json::object(),resume_contracts=Json::object(),bound_context=Json::object();
    std::map<std::string,r2r::proto::DistributedTaskUnit> units;
    std::map<std::string,std::string> physical;
    std::set<std::string> running,done,skipped;
    std::map<std::string,TaskEvent> returned;
    std::string status="RUNNING",waiting_source,paused_status="RUNNING";
    size_t round=1,attempt=0;
    bool compiled=false,structural=false,entry_started=false,pending_refresh=false;
    Clock::time_point began=Clock::now();
};
}
namespace {
Json data_snapshot(const std::shared_ptr<ArbitrationSession>& state,const Json& event,Json result,bool pinned_event=false) {
    std::lock_guard<std::mutex> lock(state->mutex);
    const auto stamp=event.value("timestamp_ms",now_ms());
    for(const auto& item:state->samples) {
        const auto& def=state->blueprint["sources"][item.first];const auto& samples=item.second;if(samples.empty())continue;
        Json selected;
        const bool anchor=event.value("source",std::string())==item.first;
        if(anchor)selected=event;
        else if(def.value("delivery","event")=="snapshot") {
            int64_t distance=INT64_MAX;
            for(const auto& sample:samples) {auto delta=std::abs(sample["timestamp_ms"].get<int64_t>()-stamp);if(delta<distance){distance=delta;selected=sample;}}
            if(distance>def.value("max_skew_ms",300))continue;
        }else if(def.value("delivery","event")=="event")continue;
        else selected=*std::max_element(samples.begin(),samples.end(),[](const Json& a,const Json& b){return a["timestamp_ms"]<b["timestamp_ms"];});
        if(!(pinned_event && anchor) && now_ms()-selected["timestamp_ms"].get<int64_t>()>def.value("max_age_ms",60000))continue;
        result[item.first]=selected;
    }
    return result;
}
}
Json TaskScheduler::inspect_session(const std::string& sid,bool include_data) {
    Json result={{"session_id",sid},{"live",false},{"data_sources",Json::object()},
                 {"services",Json::object()},{"arbitration",nullptr}};
    std::shared_ptr<ArbitrationSession> state;
    {std::lock_guard<std::mutex> lock(arbitration_mutex_);auto it=arbitration_sessions_.find(sid);if(it!=arbitration_sessions_.end())state=it->second;}
    { std::lock_guard<std::mutex> lock(tasks_mutex_); result["live"]=active_sessions_.count(sid)>0; }
    if (state) {
        std::lock_guard<std::mutex> lock(state->mutex);
        result["live"]=result["live"].get<bool>() && !state->closed;
        for (const auto& source:state->blueprint["sources"].items()) {
            auto item=source.value();
            if(!item.contains("schema"))item["schema"]={{"type","object"}};
            if(!item.contains("delivery"))item["delivery"]="event";
            if(!item.contains("capacity"))item["capacity"]=32;
            if(!item.contains("max_age_ms"))item["max_age_ms"]=60000;
            item["buffered"]=state->samples.count(source.key())?state->samples.at(source.key()).size():0;
            if(include_data) {
                const auto samples=state->samples.find(source.key());
                item["latest"]=samples!=state->samples.end() && !samples->second.empty()?samples->second.back():Json();
            }
            result["data_sources"][source.key()]=std::move(item);
        }
        for (const auto& service:state->blueprint["services"].items()) {
            Json item=Json::object();
            for(const auto* field:{"name","primitive","on_event","publish","timeout_ms"})
                if(service.value().contains(field))item[field]=service.value()[field];
            result["services"][service.key()]=std::move(item);
        }
        result["arbitration"]={{"pending_events",state->inbox.size()},
            {"pending_service_triggers",state->triggers.size()},{"accepted_event_ids",state->seen.size()},
            {"last_event_sequence",state->sequence},{"context",state->runtime}};
        if(state->conversation)result["conversation"]=state->conversation->snapshot();
    }
    result["steps"]=step_inventory(sid);
    return result;
}
Json TaskScheduler::conversation_query(const std::string& command,const Json& params) {
    const auto sid=params.at("session_id").get<std::string>();
    std::shared_ptr<ArbitrationSession> state;
    {std::lock_guard<std::mutex> lock(arbitration_mutex_);auto it=arbitration_sessions_.find(sid);
        if(it==arbitration_sessions_.end())throw std::invalid_argument("conversation session not found");state=it->second;}
    if(!state->conversation)throw std::invalid_argument("Task has no v2 conversation");
    std::lock_guard<std::mutex> admission(state->admission);
    std::lock_guard<std::mutex> lock(state->mutex);
    if(command=="conversation_snapshot") {
        const auto scope=params.value("scope_path",std::string("/task"));
        bool known=false;for(const auto& contract:state->blueprint["contracts"])if(contract["scope_path"]==scope)known=true;
        if(!known)throw std::invalid_argument("unknown conversation scope_path");return state->conversation->snapshot(scope);
    }
    if(command=="conversation_status") {

        auto phase=state->phase;
        const auto& runtime=state->runtime;
        if(state->closed && phase!="FAILED" && phase!="COMPLETED")phase="CANCELLED";
        else if(phase=="IDLE" || phase=="STARTING") {
            if(runtime.value("held",false))phase="BLOCKED";
            else if(state->conversation->awaiting_input())phase="WAITING_INPUT";
            else if(state->conversation->awaiting_dependency())phase="WAITING_RESOURCE";
            else if(runtime.contains("current") && !runtime["current"].is_null()) {
                auto active=runtime["current"].value("status",std::string("RUNNING"));
                phase=active=="PAUSING"?"STOPPING":active=="PAUSED"?"PAUSED":active=="WAITING"?"WAITING_INPUT":"RUNNING";
            }
            else if(runtime.contains("paused") && !runtime["paused"].empty())phase="PAUSED";
            else if(state->conversation->unresolved_count())phase="QUEUED";
            else phase="IDLE";
        }
        return {{"state",phase},{"closed",state->closed},{"pending_inputs",state->conversation->unresolved_count()},
                {"input_revision",state->conversation->input_revision()}};
    }
    if(command=="conversation_events") {
        auto after=params.value("after",Json(0)),limit=params.value("limit",Json(100));
        if(!after.is_number_integer() || after<0 || !limit.is_number_integer() || limit<1 || limit>256)throw std::invalid_argument("invalid conversation cursor/limit");
        return state->conversation->events(after.get<uint64_t>(),limit.get<size_t>());
    }
    if(state->closed)throw std::invalid_argument("conversation session closed");
    if(command=="conversation_reset") {
        auto expected=params.at("expected_input_revision");
        if(!expected.is_number_integer() || expected<0)throw std::invalid_argument("expected_input_revision must be nonnegative integer");
        auto result=state->conversation->reset(params.at("request_id").get<std::string>(),expected.get<uint64_t>());state->changed.notify_all();return result;
    }
    if(command=="conversation_output_receipt")return state->conversation->receipt(params.at("output_id").get<std::string>(),params.at("status").get<std::string>());
    throw std::invalid_argument("unknown conversation command");
}
Json TaskScheduler::describe_arbitration(const std::string& sid,const std::string& path,const std::string& after,size_t limit,bool details) {
    if(limit<1 || limit>128)throw std::invalid_argument("limit must be 1..128");
    std::shared_ptr<ArbitrationSession> state;
    {std::lock_guard<std::mutex> lock(arbitration_mutex_);auto it=arbitration_sessions_.find(sid);
        if(it==arbitration_sessions_.end())throw std::invalid_argument("arbitration session not found");state=it->second;}
    // Blueprints are immutable once the session is published.
    const auto& contracts=state->blueprint.at("contracts");
    for(const auto& contract:contracts)if(contract.at("scope_path")==path) {
        auto result=contract;result["intents"]=Json::object();
        const auto& intents=contract.at("intents");
        if(!after.empty() && !intents.contains(after))throw std::invalid_argument("unknown intent cursor");
        size_t count=0;std::string last;bool more=false;
        for(const auto& intent:intents.items())if(after.empty() || intent.key()>after) {
            if(count==limit){more=true;break;}
            auto value=intent.value();if(!details)value.erase("bindings");
            result["intents"][intent.key()]=value;last=intent.key();++count;
        }
        result["total"]=intents.size();result["next_after"]=more?Json(last):Json();
        result["complete"]=after.empty() && !more && details;
        return result;
    }
    throw std::invalid_argument("unknown arbitration scope_path");
}
Json TaskScheduler::submit_task_event(const std::string& sid,const std::string& source,const Json& input,bool internal_monitor) {
    const int64_t ingress_t0_ns = harness_timing_enabled() ? steady_ns() : 0;
    std::shared_ptr<ArbitrationSession> state;
    {std::lock_guard<std::mutex> lock(arbitration_mutex_);auto it=arbitration_sessions_.find(sid);if(it==arbitration_sessions_.end())throw std::invalid_argument("no active arbitration Task");state=it->second;}
    if(source.rfind("__",0)==0)throw std::invalid_argument("event source is framework owned");
    if(!state->blueprint["sources"].contains(source))throw std::invalid_argument("unknown Task event source");
    const auto monitor_sources=state->blueprint.value("monitor_sources",Json::array());
    const bool monitor_source=std::find(monitor_sources.begin(),monitor_sources.end(),source)!=monitor_sources.end();
    if(monitor_source!=internal_monitor)throw std::invalid_argument("monitor events use a private runtime route");
    if(!input.is_object() || !ident(input.value("event_id",Json())) || !input.value("data",Json::object()).is_object() || input.dump().size()>60000)throw std::invalid_argument("Task event requires event_id and object data, at most 60000 bytes");
    for(const auto& field:input.items())if(field.key()!="event_id" && field.key()!="type" && field.key()!="data" && field.key()!="timestamp_ms" && field.key()!="correlation")throw std::invalid_argument("event envelope field is framework owned: "+field.key());
    if(input.contains("type") && !input["type"].is_string())throw std::invalid_argument("event type must be string");
    if(input.contains("correlation") && !input["correlation"].is_object())throw std::invalid_argument("event correlation must be object");
    auto stamp=input.value("timestamp_ms",Json(now_ms()));
    if(!stamp.is_number_integer())throw std::invalid_argument("event timestamp_ms must be integer");
    auto age=now_ms()-stamp.get<int64_t>();auto max_age=state->blueprint["sources"][source].value("max_age_ms",60000);
    if(age>max_age || age< -5000)return {{"accepted",false},{"reason","stale_event"}};
    validate_data_value(input.value("data",Json::object()),state->blueprint["sources"][source].value("schema",Json::object()));
    if (harness_ablation_mode() == HarnessAblationMode::PessimisticLock) {
        // Pessimistic locking baseline: block incoming user arbitration events while an LLM decision is in flight.
        // Non-arbitration service triggers (e.g., background hardware occupancy) remain asynchronous.
        bool is_arb_source = false;
        for(const auto& scope:state->blueprint["scopes"].items())
            if(scope.value().contains("arbitration"))
                for(const auto& src:scope.value()["arbitration"].value("event_sources",Json::array()))
                    if(src==source) is_arb_source = true;
        if (is_arb_source) {
            std::unique_lock<std::mutex> wait_lock(state->mutex);
            state->changed.wait(wait_lock, [&]{ return state->closed || !state->decision_in_flight; });
        }
    }
    std::unique_lock<std::mutex> admission(state->admission,std::defer_lock);if(state->conversation)admission.lock();
    std::unique_lock<std::mutex> lock(state->mutex);
    if(state->closed)return {{"accepted",false},{"reason","closed"}};
    auto id=source+":"+input["event_id"].get<std::string>();
    if(state->seen.count(id)) {
        if(state->seen.at(id)!=input.dump())return {{"accepted",false},{"reason","event_identity_conflict"}};
        return {{"accepted",true},{"duplicate",true}};
    }
    if(state->conversation && !state->conversation->accepts_clarification(input.value("correlation",Json::object())))return {{"accepted",false},{"reason","stale_clarification"}};
    if(state->inbox.size()>=state->blueprint["limits"]["pending_events"].get<size_t>())return {{"accepted",false},{"reason","event_backpressure"}};
    if(state->seen.size()>=65536)return {{"accepted",false},{"reason","event_identity_limit"}};
    if(state->conversation && !state->conversation->capacity())return {{"accepted",false},{"reason","conversation_backpressure"}};
    if(state->conversation && input["event_id"].get<std::string>().size()>80)throw std::invalid_argument("v2 event_id exceeds 80 characters");
    auto event=input;event["session_id"]=sid;event["sequence"]=state->sequence+1;event["source"]=source;event["timestamp_ms"]=stamp;
    event["type"]=input.value("type",state->blueprint["sources"][source].value("type",source));event["data"]=input.value("data",Json::object());
    auto subscribers=state->trigger_services.find(source);
    if (subscribers!=state->trigger_services.end()) {
        auto sample=std::make_shared<const Json>(event);
        std::vector<ServiceTrigger> ready;
        std::vector<TriggerSamples*> waiting;
        const auto now=now_ms();
        for (const auto& service:subscribers->second) {
            auto round=state->trigger_rounds.find(service);
            if (round==state->trigger_rounds.end()) {
                ready.push_back({service,sample,{}});
                continue;
            }
            const auto& rule=state->blueprint["services"][service]["on_event"]["trigger"];
            auto matched=match_trigger(rule,round->second,source,sample,state->blueprint["sources"],now);
            if (matched) ready.push_back({service,sample,std::move(*matched)});
            else waiting.push_back(&round->second);
        }
        if (state->triggers.size()+ready.size()>state->blueprint["limits"]["pending_events"].get<size_t>())
            return {{"accepted",false},{"reason","event_backpressure"}};
        for (auto* round:waiting) (*round)[source]=sample;
        for (auto& trigger:ready) {
            auto round=state->trigger_rounds.find(trigger.service);
            if (round!=state->trigger_rounds.end()) round->second.clear();
            state->triggers.push_back(std::move(trigger));
        }
    }
    ++state->sequence;
    state->seen.emplace(id,input.dump());
    auto& samples=state->samples[source];
    const bool latest=state->blueprint["sources"][source].value("delivery","")=="latest";
    if(!latest || samples.empty() || samples.back()["timestamp_ms"]<=event["timestamp_ms"])samples.push_back(event);
    while(samples.size()>(state->blueprint["sources"][source].value("delivery","")=="latest"?1u:state->blueprint["sources"][source].value("capacity",32u)))samples.pop_front();
    bool subscribed=false,conversational=false;
    for(const auto& scope:state->blueprint["scopes"].items())if(scope.value().contains("arbitration"))for(const auto& src:scope.value()["arbitration"].value("event_sources",Json::array()))if(src==source) {
        subscribed=true;if(scope.value().value("protocol",std::string())=="r2r.arbitration.v2")conversational=true;
    }
    if(conversational && state->conversation)state->conversation->input(event);
    if(subscribed)state->inbox.push_back(event);
    state->changed.notify_all();
    const auto sequence=state->sequence;
    lock.unlock();if(admission.owns_lock())admission.unlock();
    record_task_io(sid,source,event);
    if(auto debugger=debug_controller(sid)) {
        bool capture=false;{std::lock_guard<std::mutex> guard(tasks_mutex_);capture=debug_capture_inputs_.count(sid);}
        TaskEvent trace;trace.session_id=sid;trace.status="TASK_INPUT";trace.action=source;
        trace.node_uid=context_.manifest().uuid;trace.timestamp_us=context_.time().get_time_us();
        trace.result={{"source",source},{"event_id",event["event_id"]},{"sequence",sequence}};
        if(capture)trace.result["event"]=event;
        emit_event(trace);
    }
    Json out={{"accepted",true},{"duplicate",false},{"sequence",sequence}};
    if(ingress_t0_ns>0)out["ingress_us"]=(steady_ns()-ingress_t0_ns)/1000.0;
    return out;
}
void TaskScheduler::arbitration_signal(const std::string& sid,const std::string& step,const std::string& name,const Json& data,const std::string& id) {
    if(id.empty())return;
    std::shared_ptr<ArbitrationSession> state;
    {std::lock_guard<std::mutex> lock(arbitration_mutex_);auto it=arbitration_sessions_.find(sid);if(it==arbitration_sessions_.end())return;state=it->second;}
    for(const auto& source:state->blueprint["sources"].items())if(source.value().value("kind","")=="signal" && source.value().value("binding","")==step+"."+name) {
        try {submit_task_event(sid,source.key(),{{"event_id",id},{"data",data},{"type",source.value().value("type",source.key())}});}catch(...){}
    }
}
void TaskScheduler::close_arbitration_session(const std::string& sid) {
    std::shared_ptr<ArbitrationSession> state;
    {std::lock_guard<std::mutex> lock(arbitration_mutex_);auto it=arbitration_sessions_.find(sid);if(it==arbitration_sessions_.end())return;state=it->second;}
    std::unique_lock<std::mutex> admission(state->admission,std::defer_lock);if(state->conversation)admission.lock();
    std::lock_guard<std::mutex> lock(state->mutex);state->closed=true;if(state->conversation)state->conversation->discard_streams("session_closed");state->changed.notify_all();
}
void TaskScheduler::arbitration_terminal(const TaskEvent& e) {
    if(e.status!="COMPLETED" && e.status!="FAILED" && e.status!="TIMEOUT" && e.status!="CANCELLED" && e.status!="KILLED" && e.status!="SKIPPED")return;
    std::shared_ptr<ArbitrationSession> state;
    {std::lock_guard<std::mutex> lock(arbitration_mutex_);auto it=arbitration_sessions_.find(e.session_id);if(it==arbitration_sessions_.end())return;state=it->second;}
    std::lock_guard<std::mutex> lock(state->mutex);if(state->closed)return;
    // At most one terminal per dispatched execution; bounded by admitted activations.
    state->terminals.push_back(e);state->changed.notify_all();
}
bool TaskScheduler::start_arbitration(const Json& plan,const std::string& name,const std::string& sid,const Json& params) {
    try {
        if(!catalog_ || !transport_ || !task_control_ || !params.empty())throw std::invalid_argument("arbitration requires local catalog/transport; put per-session data in input/context, not runtime overrides");
        auto blueprint=arbitration_blueprint(plan,[&](const std::string& action){auto spec=catalog_->describe(action);return spec?spec->to_json():Json();});
        auto valid=validate_plan(plan,*catalog_);if(!valid.valid)throw std::invalid_argument(valid.to_json().dump());
        if(plan.contains("finish_when")) {
            const auto& finish=plan["finish_when"];
            if(!finish.is_object() || finish.size()!=1 || !finish.contains("intent") || !finish["intent"].is_string() || !blueprint["scopes"]["task"]["groups"].contains(finish["intent"].get<std::string>()))throw std::invalid_argument("finish_when requires a root Intent completed successfully");
        }
        auto state=std::make_shared<ArbitrationSession>();state->sid=sid;state->name=name;state->blueprint=blueprint;
        for (const auto& service:blueprint["services"].items()) {
            if (!service.value().contains("on_event")) continue;
            const auto& rule=service.value()["on_event"]["trigger"];
            for (const auto& id:task_event_trigger_sources(rule)) state->trigger_services[id].push_back(service.key());
            if (!rule.is_string()) state->trigger_rounds.try_emplace(service.key());
        }
        for(const auto& scope:blueprint["scopes"])if(scope.value("protocol",std::string())=="r2r.arbitration.v2") {
            static const auto runtime=[] {std::random_device random;std::string id="runtime_";const char* hex="0123456789abcdef";for(int i=0;i<32;++i)id+=hex[random()&15];return id;}();
            state->conversation=std::make_unique<Conversation>(runtime,sid);break;
        }
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            if(arbitration_stopping_ || cancel_token_ || !accepting_)return false;
            // Current stage compiler requires an idle local coordinator, like foreach.
            if(!active_sessions_.empty())throw std::runtime_error("arbitration v1 requires an idle local coordinator");
            ActiveSession session;session.session_id=sid;session.task_name=name;session.coordinator_uid=context_.manifest().uuid;session.foreach_managed=true;session.arbitration_managed=true;active_sessions_[sid]=session;
        }
        // Record admission before starting the runner so a successful launch is immediately queryable.
        TaskEvent started;started.session_id=sid;started.task_name=name;
        started.node_uid=context_.manifest().uuid;started.status="SESSION_STARTED";
        started.timestamp_us=context_.time().get_time_us();emit_event(started);
        {
            std::lock_guard<std::mutex> lock(arbitration_mutex_);arbitration_sessions_[sid]=state;
            for(auto it=arbitration_jobs_.begin();it!=arbitration_jobs_.end();) {
                if(it->wait_for(std::chrono::seconds(0))==std::future_status::ready){it->get();it=arbitration_jobs_.erase(it);}else ++it;
            }
            arbitration_jobs_.push_back(std::async(std::launch::async,[this,state]{run_arbitration(state);}));
        }
        return true;
    }catch(const std::exception& e) {emit_session_failure(sid,name,e.what());return false;}
}
void TaskScheduler::run_arbitration(std::shared_ptr<ArbitrationSession> state) {
    const auto sid=state->sid,name=state->name;
    const auto bp=state->blueprint,source=bp["source"],scopes=bp["scopes"],limits=bp["limits"];
    const bool dag=source.value("graph_version",1)==2;
    auto execution_scope=[&](const std::string& key) {return scopes.at(key).value("execution_scope",key);};
    auto owns_scope=[&](const std::string& endpoint,std::string key) {
        if(!scopes.at(endpoint).contains("execution_scope"))return true;
        const auto owner=execution_scope(endpoint);
        while(!key.empty() && key!=owner) {
            for(const auto& group:scopes.at(endpoint).at("groups"))if(group==key)return true;
            key=scopes.at(key).at("parent").get<std::string>();
        }
        return false;
    };
    std::vector<std::string> subscriptions;
    // v2 stores the active execution tree in preorder; v1 retains its stack.
    std::vector<std::shared_ptr<Frame>> path;
    std::vector<std::shared_ptr<Frame>> paused;
    std::deque<Json> queued;
    std::set<std::string> owners;
    size_t execution_count=0;
    uint64_t version=1,activation=0,decision_id=0;
    bool held=false,finished=false;
    const auto debugger=debug_controller(sid);
    const auto session_now=[&] {return debugger?debugger->clock():Clock::now();};
    auto deadline=session_now()+std::chrono::milliseconds(limits["session_timeout_ms"].get<int>());
    auto alive=[&] {std::lock_guard<std::mutex> lock(tasks_mutex_);return !arbitration_stopping_ && !cancel_token_ && accepting_ && active_sessions_.count(sid);};
    auto report=[&](const std::string& status,const Json& result,const std::string& step=std::string()) {
        if(state->conversation) {
            std::lock_guard<std::mutex> lock(state->mutex);
            if(status=="ARBITRATION_DECIDING")state->phase="THINKING";
            else if(status=="ARBITRATION_OBSERVING")state->phase="OBSERVING";
            else if(status=="ACTIVITY_UNKNOWN")state->phase="UNKNOWN";
            else if(status=="ARBITRATION_SWITCH_BLOCKED")state->phase="BLOCKED";
            else if(status=="ACTIVITY_FAILED")state->phase="FAILED";
            else if(status=="ARBITRATION_ERROR" || status=="ARBITRATION_FAILED")state->phase="FAILED";
            else if(status=="ARBITRATION_ADMITTED")state->phase="IDLE";
        }
        TaskEvent e;e.session_id=sid;e.task_name=name;e.step_id=step;e.status=status;e.result=result;
        e.execution_binding={{"trace_id",sid},{"invocation_id",step.empty()?sid:sid+"/"+step},{"parent_id",std::string()}};
        for(const auto* field:{"event_id","decision_id","observation_id","output_id","state_version","scope","turn_id","instance_id","contract_sha256","model","revision"})
            if(result.contains(field) && !result[field].is_structured())e.execution_binding[field]=result[field];
        if(result.contains("decision_id") && result["decision_id"].is_string())e.execution_binding["invocation_id"]=sid+"/"+result["decision_id"].get<std::string>();
        if(result.contains("parent_step_id") && result["parent_step_id"].is_string())e.execution_binding["parent_id"]=sid+"/"+result["parent_step_id"].get<std::string>();
        const auto& details=result.contains("activity")?result["activity"]:result;
        if(details.is_object() && details.contains("trace_origin"))e.execution_binding.update(details["trace_origin"]);
        e.node_uid=context_.manifest().uuid;e.timestamp_us=context_.time().get_time_us();emit_event(e);
    };
    auto activity=[&](const std::shared_ptr<Frame>& f) {
        auto parent_id=f->parent_id;
        if(f->structural && !f->member.empty()) {
            for(const auto& parent:path)if(parent->id==f->parent_id && parent->units.count(f->member))parent_id=parent->units.at(f->member).step_uuid();
            for(const auto& parent:paused)if(parent->id==f->parent_id && parent->units.count(f->member))parent_id=parent->units.at(f->member).step_uuid();
        }
        return Json{{"trace_origin",f->trace_origin},{"instance_id",f->id},{"scope",f->key},{"definition_id",scopes[f->key].value("definition",std::string())},{"parent_step_id",parent_id},{"interface",{{"request_schema",scopes[f->key].value("request_schema",Json())},{"result_channels",scopes[f->key].value("result_channels",Json())}}},{"intent",f->intent},{"slots",f->slots},{"status",f->status},{"round",f->round},{"waiting",f->waiting_source},{"turn_id",f->id+"_turn_"+std::to_string(f->round)}};
    };
    auto snapshot=[&](const std::string& endpoint) {
        const auto scope=execution_scope(endpoint);
        std::string instance=sid;
        for(const auto& f:path)if(f->key==scope)instance=f->id;
        for(const auto& f:paused)if(f->key==scope)instance=f->id;
        Json ctx={{"session_id",sid},{"scope_instance_id",instance},{"state_version",version},{"allowed_intents",Json::array()},{"paused",Json::array()},{"queued",queued}};
        for(const auto& i:scopes[endpoint]["groups"].items())ctx["allowed_intents"].push_back(i.key());
        ctx["current"]=path.size()>1?activity(path.back()):Json();
        if(dag) {
            if(scope!="task") {
                ctx["current"]=Json();
                for(auto it=path.rbegin();it!=path.rend();++it) {
                    auto key=(*it)->key;bool visible=false;
                    while(!key.empty()) {if(key==scope){visible=true;break;}key=scopes[key]["parent"].get<std::string>();}
                    if(visible) {ctx["current"]=activity(*it);break;}
                }
            }
            ctx["active"]=Json::array();
            for(const auto& frame:path)if(frame!=path.front()) {auto item=activity(frame);item["parent_instance_id"]=frame->parent_id;item["structural"]=frame->structural;ctx["active"].push_back(item);}
        }
        for(const auto& f:paused)ctx["paused"].push_back(activity(f));
        if(scopes.at(endpoint).contains("execution_scope")) {
            if(!ctx["current"].is_null() && !owns_scope(endpoint,ctx["current"]["scope"]))ctx["current"]=nullptr;
            for(const auto* field:{"paused","active","queued"})if(ctx.contains(field)) {
                auto filtered=Json::array();
                for(const auto& item:ctx[field])if(owns_scope(endpoint,item.at(std::string(field)=="queued"?"key":"scope")))filtered.push_back(item);
                ctx[field]=std::move(filtered);
            }
            ctx["arbiter"]=scopes[endpoint]["arbiter"];
        }
        return ctx;
    };
    auto descendant=[&](const std::shared_ptr<Frame>& child,const std::shared_ptr<Frame>& parent) {
        auto id=child->parent_id;
        for(size_t guard=0;!id.empty() && guard<=path.size();++guard) {
            if(id==parent->id)return true;
            auto next=std::find_if(path.begin(),path.end(),[&](auto f){return f->id==id;});
            if(next==path.end())break;
            id=(*next)->parent_id;
        }
        return false;
    };
    auto subtree_end=[&](size_t first) {
        size_t end=first+1;
        while(end<path.size() && descendant(path[end],path[first]))++end;
        return end;
    };
    auto attach=[&](const std::shared_ptr<Frame>& frame) {
        if(!dag || frame->parent_id.empty()) {path.push_back(frame);return;}
        auto parent=std::find_if(path.begin(),path.end(),[&](auto f){return f->id==frame->parent_id;});
        if(parent==path.end())throw std::runtime_error("active group parent is missing");
        const auto end=subtree_end(size_t(parent-path.begin()));path.insert(path.begin()+end,frame);
    };
    Json pending_trace_origin=Json::object();
    auto make_frame=[&](const std::string& key,const std::string& intent,const Json& slots,const std::string& parent,bool structural=false) {
        if(++activation>limits["total_activations"].get<uint64_t>())throw std::runtime_error("activity activation limit reached");
        auto f=std::make_shared<Frame>();f->began=session_now();f->id="activity_"+std::to_string(activation);f->key=key;f->business_id=f->id;f->intent=intent;f->slots=check_slots(scopes[key],slots);f->scope_parent=parent;f->structural=structural;
        if(dag)for(const auto& owner:path)if(owner->key==parent){f->parent_id=owner->id;if(structural)f->trace_origin=owner->trace_origin;}
        return f;
    };
    std::function<Json(const std::shared_ptr<Frame>&)> runtime_context;
    runtime_context=[&](const std::shared_ptr<Frame>& f) {
        auto ctx=source.value("context",Json::object());
        std::shared_ptr<Frame> parent;
        if(dag && !f->parent_id.empty()) {
            for(const auto& frame:path)if(frame->id==f->parent_id)parent=frame;
            if(!parent)for(const auto& frame:paused)if(frame->id==f->parent_id)parent=frame;
            if(parent)ctx=runtime_context(parent);
        }
        if(!dag && scopes[f->key].contains("context"))ctx.update(scopes[f->key]["context"]);
        if(dag)ctx.update(f->bound_context);
        ctx["intent"]={{"name",f->intent},{"slots",f->slots},{"instance_id",f->id}};ctx["resume"]=f->resume;
        // Structural DAG inputs were already bound at dependency admission. An
        // intent entry binds the same named input map against its activation.
        if(dag && (!f->structural || f->member=="__entry") && scopes[f->key].contains("context")) {
            Json roots={{"context",ctx},{"input",source.value("input",Json::object())},{"steps",Json::object()},{"sources",data_snapshot(state,Json::object(),task_io_snapshot(state->sid,Json::object()))}};
            if(parent)for(const auto& result:parent->results.items())roots["steps"][result.key()]={{"result",result.value()}};
            auto inputs=bind_task_value(scopes[f->key]["context"],roots);
            if(scopes[f->key].contains("request_schema"))inputs=r2r::core::normalize_request_value(inputs,scopes[f->key]["request_schema"]);
            ctx.update(inputs);
        }
        ctx["turn_id"]=f->id+"_turn_"+std::to_string(f->round);return ctx;
    };
    auto compile_frame=[&](const std::shared_ptr<Frame>& f) {
        if(++execution_count>limits["total_activations"].get<size_t>())throw std::runtime_error("Task execution activation limit");
        const auto& body=scopes[f->key]["body"];
        Json plan={{"name",name},{"graph_version",2},{"input",source.value("input",Json::object())},{"context",runtime_context(f)},{"steps",bp["owners"]}};
        std::map<std::string,std::string> names;
        auto prefix="a"+std::to_string(activation)+"_"+f->id+"_r"+std::to_string(f->round)+"_v"+std::to_string(++f->attempt)+"_";
        for(const auto& s:body)names[s["step_id"]]=prefix+s["step_id"].get<std::string>();
        for(auto s:body) {
            if(s.contains("__group")) {s.erase("__group");s["action"]="R2R.Control.Barrier";if(!s.contains("params"))s["params"]=Json::object();}
            auto local=s["step_id"].get<std::string>();s["step_id"]=names.at(local);rename_values(s,names);
            for(const auto* key:{"depends_on","waits","emits","signals"})if(s.contains(key))rename_logic(s[key],names);
            if(f->resume_contracts.contains(local) && !f->done.count(local) && !f->resume_contracts[local].contains("node_uid")) {
                auto action=s.contains("service")?Json():s.value("action",Json());
                if(s.contains("service"))for(const auto& owner:bp["owners"])if(owner["step_id"]==s["service"])action=owner["action"];
                if(action.is_string()) {
                    auto spec=catalog_->describe(action.get<std::string>());
                    if(!spec || f->resume_contracts[local]!=Json{{"id",spec->id},{"version",spec->version},{"author",spec->author},{"resumption",spec->resumption}})
                        throw std::runtime_error("checkpoint primitive contract changed before resume");
                }
            }
            auto& params=s["params"];if(params.is_null())params=Json::object();
            if(f->resume_contracts.contains(local) && !f->done.count(local) && f->resume_contracts[local].contains("node_uid")) {
                const auto& contract=f->resume_contracts[local];
                s["target"]=contract.at("node_uid");
                s["action"]=contract.at("primitive_reference");
                params["__resume_contract"]=contract;
            }
            if(debugger)params["__definition_id"]=local;
            params["__parent_step_id"]=f->id;params["__trace_origin"]=f->trace_origin;
            params["__dynamic_task"]=true;params["__scope"]=f->id;params["__stop_timeout_ms"]=limits["stop_timeout_ms"];
            params["__stop_confirmation"]=s.contains("devices")?"receipt":"return";
            params["__activation"]={{"scope_id",f->id},{"round",f->round},{"step_id",local},{"activation_id",names.at(local)}};
            plan["steps"].push_back(s);
        }
        // A scope containing only nested groups still has resident owners.
        if(source.contains("__io"))plan["__io"]=source["__io"];
        auto compiled=compile_dag(plan,name,sid,{},true);
        if(compiled.empty())throw std::runtime_error("arbitration activity compilation failed: "+f->key);
        f->units.clear();f->physical.clear();f->returned.clear();
        for(const auto& [node,units]:compiled)for(const auto& unit:units) {
            if(owners.count(unit.step_uuid()))continue;
            for(const auto& [local,physical]:names)if(unit.step_uuid()==physical) {f->units[local]=unit;f->physical[physical]=local;}
        }
        if(f->units.size()!=names.size())throw std::runtime_error("arbitration body requires named finite steps; expand role ALL into explicit steps");
        Json interfaces=Json::array();
        for(const auto& [local,unit]:f->units) {
            auto params=Json::parse(unit.params_json());
            std::string assigned;
            {std::lock_guard<std::mutex> lock(tasks_mutex_);assigned=active_sessions_.at(sid).steps.at(unit.step_uuid()).current_node_uid;}
            Json entry={{"step_id",unit.step_uuid()},{"action",unit.primitive_name()},{"assigned_node",assigned}};
            for(const auto* key:{"__flow_interface","__flow_members","__parent_step_id","__flow_hidden"})if(params.contains(key))entry[key]=params[key];
            if(params.contains("service"))entry["service"]=params["service"];
            interfaces.push_back(entry);
        }
        report("FLOW_COMPILED",interfaces);
        // Restore locked historical data into this fresh request namespace.
        for(const auto& local:f->done)if(f->units.count(local)) {
            const auto& u=f->units.at(local);task_control_->record_result(sid,u.step_uuid(),f->results.at(local));
            task_control_->emit(sid,u.step_uuid(),"__success__",f->results.at(local));
            auto p=Json::parse(u.params_json());if(p.contains("__branches")) {
                task_control_->emit(sid,u.step_uuid(),selected_task_branch(p["__branches"],f->results.at(local)),f->results.at(local));
                task_control_->emit(sid,u.step_uuid(),"__selection__",f->results.at(local));
            }
            task_control_->emit(sid,u.step_uuid(),"__settled__",{{"status","COMPLETED"}});
            handle_signal(u.emit_success_uuid(),true,context_.manifest().uuid);
        }
        if(dag)for(const auto& local:f->skipped)if(f->units.count(local)) {
            auto skipped=std::make_shared<RuntimeTask>();skipped->unit=f->units.at(local);
            task_control_->register_execution(sid,skipped->unit.step_uuid(),skipped->cancel_flag);skip_scope_step(skipped);
        }
        f->compiled=true;
    };
    auto availability=[&](const std::string& key) {
        const auto& contract=bp["contracts"][key];std::set<std::string> services;
        for(const auto& intent:contract["intents"])for(const auto& binding:intent["bindings"])if(binding.contains("service_id"))services.insert(binding["service_id"].get<std::string>());
        auto ready=task_control_->service_availability(sid,services);
        auto held_devices=device_authority_?device_authority_->held():Json::array();
        Json result=Json::object();
        for(const auto& intent:contract["intents"].items()) {
            bool waiting=false,blocked=false,unknown=false,external=false;Json reasons=Json::array(),instances=Json::array(),devices=Json::array();
            for(const auto& binding:intent.value()["bindings"]) {
                if(binding.contains("service_id")) {
                    const auto& status=ready[binding["service_id"].get<std::string>()];
                    if(!status["instance_id"].is_null()) {
                        auto item=status;item["node_id"]=context_.manifest().uuid;
                        std::lock_guard<std::mutex> lock(tasks_mutex_);
                        auto session=active_sessions_.find(sid);
                        if(session!=active_sessions_.end()) {
                            const auto info=session->second.steps.find(binding["service_id"].get<std::string>());
                            if(info!=session->second.steps.end())item["node_id"]=info->second.current_node_uid;
                        }
                        instances.push_back(item);
                    }
                    if(status["status"]=="WAITING")waiting=true;else if(status["status"]!="AVAILABLE")unknown=true;
                } else unknown=true;
                if(!binding.value("resolved",false))unknown=true;
                if(binding.contains("dependencies") && !binding["dependencies"].empty()){unknown=true;external=true;}
                for(const auto& device:binding["devices"])for(const auto& action:held_devices)if(std::find(action["devices"].begin(),action["devices"].end(),device)!=action["devices"].end()) {
                    devices.push_back({{"device",device},{"activation_id",action["activation_id"]},{"state",action["state"]}});
                    if(action["state"]=="UNKNOWN")blocked=true;else waiting=true;
                }
                if(!device_authority_ && !binding["devices"].empty())unknown=true;
            }
            auto reason=[&](const char* code,const char* detail) {
                reasons.push_back({{"code",code},{"dependency",intent.key()},{"detail",detail}});
            };
            if(external)reason("ADAPTER_EVIDENCE_REQUIRED","external deployment dependencies require adapter evidence");
            if(waiting)reason("RESOURCE_BUSY","required service or device is occupied");
            if(blocked)reason("STOP_UNCONFIRMED","device stop requires authoritative confirmation");
            if(unknown)reason("DEPENDENCY_UNKNOWN","some dependency state is unknown");
            result[intent.key()]={{"status",blocked?"BLOCKED":waiting?"WAITING":unknown?"UNKNOWN":"AVAILABLE"},
                {"reasons",reasons},{"age_ms",0},{"valid_for_ms",1000},{"instances",instances},{"devices",devices}};
        }
        return result;
    };
    std::map<std::string,std::string> observed_availability;
    auto next_availability_check=Clock::now();
    using Preparation=std::optional<r2r::core::ExecutionResult>;
    std::map<std::pair<std::string,std::string>,std::shared_ptr<Preparation>> preparation_cache;
    auto clear_preparation=[&](const Json& event) {
        auto id=event.at("source").get<std::string>()+":"+event.at("event_id").get<std::string>();
        for(auto it=preparation_cache.begin();it!=preparation_cache.end();)if(it->first.first==id)it=preparation_cache.erase(it);else ++it;
    };
    struct Decision {Json event;std::vector<std::string> scopes;size_t cursor=0;uint64_t version=0;Json base;std::future<r2r::core::ExecutionResult> future;std::shared_ptr<std::atomic<bool>> cancel;double snapshot_us=0.0;int64_t dispatched_ns=0;};
    std::optional<Decision> decision;
    const auto ablation_mode = harness_ablation_mode();
    const bool timing_enabled = harness_timing_enabled();
    auto set_decision_in_flight = [&](bool active) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->decision_in_flight = active;
        if (!active) state->changed.notify_all();
    };
    struct Switch {Json decision;std::string scope,key;Clock::time_point deadline;bool cancelled=false;size_t boundary=1,end=0;std::shared_ptr<Frame> existing;};
    std::optional<Switch> switching;
    auto lifecycle=[&](const std::string& type,const std::shared_ptr<Frame>& f) {
        Json e={{"event_id","lifecycle_"+std::to_string(++decision_id)},{"source","__lifecycle"},{"type",type},{"data",activity(f)},{"owner_scope",f->scope_parent.empty()?"task":f->scope_parent}};
        if(type=="activity.completed")e["data"]["result"]=f->public_result;
        std::lock_guard<std::mutex> lock(state->mutex);e["session_id"]=sid;e["sequence"]=++state->sequence;e["timestamp_ms"]=now_ms();state->inbox.push_front(e);
    };
    auto dispatch_decision=[&](Decision& pending) {
        const int64_t snap_t0 = timing_enabled ? steady_ns() : 0;
        const auto& key=pending.scopes.at(pending.cursor);const auto& scope=scopes[key];const auto& binding=scope["arbitration"];
        auto request_id="decision_"+std::to_string(++decision_id);
        if(++execution_count>limits["total_activations"].get<size_t>())throw std::runtime_error("Task execution activation limit");
        auto ctx=snapshot(key);auto event=pending.event;event["scope_instance_id"]=ctx["scope_instance_id"];
        pending.base=nullptr;
        if(scope.value("protocol",std::string())=="r2r.arbitration.v2") {
            {std::lock_guard<std::mutex> lock(state->mutex);ctx=state->conversation->freeze(ctx,bp["contracts"][key],event,request_id);}
            ctx["availability"]=availability(key);ctx["base"]["availability_revision"]=arbitration_contract_digest(ctx["availability"]);pending.base=ctx["base"];
            observed_availability[key]=ctx["base"]["availability_revision"].get<std::string>();
        }
        if(binding.contains("observations")) {
            ctx["observations"]=Json::object();ctx["evidence"]=Json::array();
            for(const auto& item:binding["observations"].items())ctx["observations"][item.key()]={
                {"description",item.value().value("description",item.key())},{"max_age_ms",item.value().value("max_age_ms",5000)}};
        }
        if(!pending.base.is_null()) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->streams.clear();state->streams[request_id]=0;state->stream_revision=ctx["base"]["input_revision"].get<uint64_t>();
        }
        if(timing_enabled) {
            pending.snapshot_us = (steady_ns() - snap_t0) / 1000.0;
            pending.dispatched_ns = steady_ns();
        }
        set_decision_in_flight(true);
        Json p={{"service",scope["owner"]},{"request",{{"event",event},{"context",ctx}}},{"request_timeout_ms",binding.value("timeout_ms",5000)},
                {"__call_interface","arbitrate"},{"__dynamic_task",true}};
        if(debugger)p["__definition_id"]="arbitration:"+key;
        task_control_->register_step(sid,request_id,p);auto flag=std::make_shared<std::atomic<bool>>(false);task_control_->register_execution(sid,request_id,flag);
        pending.version=version;pending.cancel=flag;
        auto sources=data_snapshot(state,event,task_io_snapshot(state->sid,event));
        if(!sources.empty())p["request"]["context"]["sources"]=sources;
        auto services=bp["services"];
        std::shared_ptr<Preparation> preparation;
        if(!pending.base.is_null() && (binding.contains("steps") || binding.contains("inputs"))) {
            auto identity=std::make_pair(event.at("source").get<std::string>()+":"+event.at("event_id").get<std::string>(),key);
            auto found=preparation_cache.find(identity);
            if(found!=preparation_cache.end())preparation=found->second;
            else {
                if(preparation_cache.size()>=128)throw std::runtime_error("arbitration preparation cache limit");
                preparation=std::make_shared<Preparation>();preparation_cache[identity]=preparation;
            }
        }
        pending.future=std::async(std::launch::async,[this,sid,request_id,p,flag,binding,services,event,ctx,sources,dag,debugger,preparation,report,state]() mutable {
            const auto decision_now=[&] {return debugger?debugger->clock():Clock::now();};
            auto end=decision_now()+std::chrono::milliseconds(p["request_timeout_ms"].get<int>());
            if(binding.contains("steps") || binding.contains("inputs")) {
                Json graph={{"steps",binding.value("steps",Json::array({{{"step_id","input"},{"action","R2R.Control.Barrier"}}}))},{"result",binding.value("inputs",Json::object())}};
                Json args={{"__graph_version",dag?2:1},{"__composition",graph},{"__composition_id","arbitration_dependencies"},{"__composition_services",services},{"__composition_timeout_ms",p["request_timeout_ms"]},
                    {"__composition_event",event},{"__task_context",ctx},{"__composition_sources",sources}};
                auto result=preparation && preparation->has_value()?preparation->value():run_composition(sid,request_id+"_inputs",args,flag);
                if(preparation && !preparation->has_value()) {
                    if(result.data.dump().size()>65536)result=r2r::core::ExecutionResult::error("arbitration prepared inputs exceed 65536 bytes");
                    *preparation=result;
                }
                if(!result.success)return result;
                p["request"]["context"]["inputs"]=result.data;
            }
            auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(end-decision_now()).count();
            if(remaining<=0)return r2r::core::ExecutionResult::error("arbitration dependency deadline exceeded");
            p["request_timeout_ms"]=remaining;
            if(p["request"]["context"].value("schema_version",std::string())=="r2r.arbitration.context.v2")p["request"]["context"]["budget_ms"]=remaining;
            for(int observation_count=0;;) {
                auto result=debug_service_call(sid,request_id,p,flag);
                const auto kind=result.data.is_object()?result.data.value("decision",Json::object()).value("kind",std::string()):std::string();
                if(result.success && (kind=="intent" || kind=="update")) {
                    for(const auto& evidence:p["request"]["context"].value("evidence",Json::array()))
                        if(evidence.value("success",false) && now_ms()-evidence.at("observed_at_ms").get<int64_t>()>evidence.at("max_age_ms").get<int64_t>())
                            return r2r::core::ExecutionResult::error("observation expired before decision admission");
                }
                if(!result.success || kind!="observe")return result;
                try {
                    r2r::arbitration::admit(result.data,p["request"]["context"]["base"]);
                    const auto name=result.data["decision"].at("observation").get<std::string>();
                    if(!binding.contains("observations"))throw std::invalid_argument("observations are not authorized");
                    if(!binding["observations"].contains(name))throw std::invalid_argument("observation is not authorized");
                    if(++observation_count>binding.value("max_observations",3))throw std::invalid_argument("observation budget exhausted");
                    {std::lock_guard<std::mutex> lock(state->mutex);
                        if(state->closed || flag->load() || state->conversation->input_revision()!=ctx["base"]["input_revision"])return r2r::core::ExecutionResult::error("observation input superseded");}
                    const auto& definition=binding["observations"][name];
                    const auto before=Clock::now();
                    const auto requested_at=now_ms();
                    const auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(end-decision_now()).count();
                    if(remaining<=0)throw std::invalid_argument("observation deadline exceeded");
                    auto observation_id=request_id+"_observation_"+std::to_string(observation_count);
                    Json args={{"service",definition["service"]},{"request",definition.value("request",Json::object())},
                        {"request_timeout_ms",remaining},{"__dynamic_task",true}};
                    task_control_->register_step(sid,observation_id,args);task_control_->register_execution(sid,observation_id,flag);
                    report("ARBITRATION_OBSERVING",{{"decision_id",request_id},{"observation",name},{"observation_id",observation_id}});
                    auto observed=debug_service_call(sid,observation_id,args,flag);
                    Json evidence={{"evidence_id",observation_id},{"observation",name},{"received_at_ms",now_ms()},
                        {"success",observed.success},{"data",observed.data},{"max_age_ms",definition.value("max_age_ms",5000)}};
                    if(!observed.success)evidence["error"]="observation failed";
                    if(evidence.dump().size()>65536)throw std::invalid_argument("observation exceeds evidence budget");
                    const auto sampled=observed.data.is_object()?observed.data.value("observed_at_ms",Json()):Json();
                    const bool fresh=sampled.is_number_integer() && sampled.get<int64_t>()>=requested_at-definition.value("max_age_ms",5000) && sampled.get<int64_t>()<=now_ms()+1000;
                    evidence["fresh"]=fresh;evidence["observed_at_ms"]=sampled;
                    if(!fresh){evidence["success"]=false;evidence["error"]="missing or stale observation timestamp";}
                    if(Clock::now()-before>std::chrono::milliseconds(definition.value("max_age_ms",5000))) {
                        evidence["success"]=false;evidence["data"]=nullptr;evidence["error"]="observation exceeded freshness budget";
                    }
                    {std::lock_guard<std::mutex> lock(state->mutex);state->conversation->observation(evidence);}
                    report("ARBITRATION_EVIDENCE",evidence);
                    if(!p["request"]["context"].contains("evidence"))p["request"]["context"]["evidence"]=Json::array();
                    p["request"]["context"]["evidence"].push_back(evidence);
                    const auto budget=std::chrono::duration_cast<std::chrono::milliseconds>(end-decision_now()).count();
                    if(budget<=0 || flag->load())throw std::invalid_argument("observation deadline exceeded");
                    p["request"]["context"]["budget_ms"]=budget;p["request_timeout_ms"]=budget;
                    request_id+="_next";
                    task_control_->register_step(sid,request_id,p);task_control_->register_execution(sid,request_id,flag);
                    // A round uses a fresh service request ID but retains the frozen decision identity.
                    {std::lock_guard<std::mutex> lock(state->mutex);state->streams.clear();state->streams[ctx["base"]["decision_id"].get<std::string>()]=0;}
                    report("ARBITRATION_DECIDING",{{"decision_id",request_id},{"after_observation",name}});
                } catch(const std::exception& error) {return r2r::core::ExecutionResult::error(error.what());}
            }
        });
        Json decision_metadata={{"event_id",event["event_id"]},{"decision_id",request_id},{"state_version",version},{"scope",key},
            {"contract_sha256",bp["contracts"][key].value("contract_sha256",std::string())}};
        const auto model=binding.value("params",Json::object()).value("model",Json::object());
        if(model.is_object())for(const auto* field:{"model","revision"})if(model.contains(field))decision_metadata[field]=model[field];
        report("ARBITRATION_DECIDING",decision_metadata);
    };
    auto structural_member=[&](const std::shared_ptr<Frame>& parent,const std::string& local) {
        auto matches=[&](const auto& child){return child->structural && child->parent_id==parent->id && child->member==local;};
        return std::any_of(path.begin(),path.end(),matches) || std::any_of(paused.begin(),paused.end(),matches);
    };
    auto update_frame=[&](const std::shared_ptr<Frame>& f,const Json& slots) {
        const bool executing=std::any_of(f->running.begin(),f->running.end(),[&](const auto& local){return f->units.count(local) && !structural_member(f,local);});
        const bool answering=scopes[f->key].contains("repeat") && decision &&
            scopes[f->key]["repeat"].value("wait_for",std::string())==decision->event.value("source",std::string());
        if((executing && !answering) || f->status=="PAUSING" || f->status=="FAILED" || f->status=="UNKNOWN") {
            throw std::invalid_argument("activity_update_window_closed");
        }
        auto merged=f->slots;merged.update(slots);merged=check_slots(scopes[f->key],merged);
        for(const auto& other:path)if(other->business_id==f->business_id)check_slots(scopes[other->key],merged);
        for(const auto& other:paused)if(other->business_id==f->business_id)check_slots(scopes[other->key],merged);
        f->slots=merged;
        for(const auto& other:path)if(other->business_id==f->business_id) {
            other->slots=merged;
            if(scopes[other->key].contains("repeat") && !other->running.empty())other->pending_refresh=true;
        }
        for(const auto& other:paused)if(other->business_id==f->business_id)other->slots=merged;
        ++version;
        report("ACTIVITY_UPDATED",activity(f),f->id);
    };
    auto wake_waiter=[&](const Json& event) {
        auto candidates=dag?path:std::vector<std::shared_ptr<Frame>>{path.back()};
        for(const auto& f:candidates)if(f!=path.front() && f->status=="WAITING" && f->waiting_source==event.value("source",std::string())) {
            const auto correlation=event.value("correlation",Json::object());
            if(correlation.contains("turn_id") && correlation["turn_id"]!=f->id+"_turn_"+std::to_string(f->round))continue;
            f->status="RUNNING";f->waiting_source.clear();++f->round;f->done.clear();f->skipped.clear();f->results=Json::object();f->checkpoints=Json::object();f->resume_contracts=Json::object();f->compiled=false;++version;
        }
    };
    auto restore_children=[&](bool wake) {
        for(;;) {
            auto parent=path.back();auto found=std::find_if(paused.begin(),paused.end(),[&](auto child){
                if(!dag)return child->structural && child->parent_id==parent->id && parent->running.count(child->member);
                return child->structural && std::any_of(path.begin(),path.end(),[&](auto owner){return owner->id==child->parent_id && owner->running.count(child->member);});
            });
            if(found==paused.end())break;
            auto child=*found;paused.erase(found);child->status=child->paused_status;child->compiled=false;
            if(wake && child->status=="WAITING") {child->status="RUNNING";child->waiting_source.clear();++child->round;child->done.clear();child->skipped.clear();child->results=Json::object();}
            attach(child);
        }
    };
    auto begin_switch=[&](const Json& d,const std::string& endpoint,const std::string& key,bool cancel=false,std::shared_ptr<Frame> existing=nullptr) {
        const auto scope=execution_scope(endpoint);
        switching=Switch{d,scope,key,Clock::now()+std::chrono::milliseconds(limits["stop_timeout_ms"].get<int>()),cancel};
        switching->existing=existing;switching->decision["__trace_origin"]=d.value("__trace_origin",pending_trace_origin);
        switching->end=path.size();
        if(dag && cancel)for(size_t i=1;i<path.size();++i)if(path[i]->key==key) {switching->boundary=i;switching->end=subtree_end(i);break;}
        for(size_t i=0;i<path.size();++i)if((!dag || !cancel) && path[i]->key==scope) {
            switching->boundary=std::max(size_t(1),i);
            if(dag && i>0)switching->end=subtree_end(i);
        }
        if(dag && !cancel && scope!="task" && switching->boundary==1)for(size_t i=1;i<path.size();++i)if(path[i]->scope_parent==scope) {
            switching->boundary=i;switching->end=subtree_end(i);break;
        }
        if(path.size()>switching->boundary) {
            for(size_t i=switching->boundary;i<switching->end;++i) {
                auto& f=path[i];f->paused_status=f->status;if(f->status!="UNKNOWN")f->status="PAUSING";report("ACTIVITY_PAUSING",activity(f),f->id);
                auto mode=scopes[f->key].value("resume",Json::object()).value("mode","after_step");
                if(cancel || mode!="after_step") {
                    std::vector<std::string> ids;for(const auto& local:f->running)if(f->units.count(local) && !std::any_of(path.begin(),path.end(),[&](auto child){return child->structural && child->scope_parent==f->key && child->member==local && child->parent_id==f->id;}))ids.push_back(f->units.at(local).step_uuid());
                    task_control_->interrupt_executions(sid,ids);interrupt_scope(sid,ids);
                }
            }
        }
        ++version;
    };
    auto decision_error=[&](const std::string& endpoint,const std::string& why) {
        const auto scope=execution_scope(endpoint);
        if(state->conversation){std::lock_guard<std::mutex> lock(state->mutex);state->conversation->discard_streams("arbitration_error");state->streams.clear();}
        Json error={{"scope",scope},{"detail",why},{"state_version",version}};
        if(scopes[endpoint].contains("arbiter")) {
            error["arbiter"]=scopes[endpoint]["arbiter"];
            error["scope_path"]=bp["contracts"][endpoint]["scope_path"];
        }
        report("ARBITRATION_ERROR",error);
        if(scopes[endpoint]["arbitration"].value("on_error","hold")=="hold") {held=true;return;}
        if(scope=="task")throw std::runtime_error("arbitration fail_scope: "+why);
        // Close only this nested arbitration scope; its caller retains its own
        // paused progress. Any executing descendants still require stop proof.
        begin_switch(Json{{"kind","cancel"}},scope,scope,true);
        size_t boundary=path.size();
        for(size_t i=1;i<path.size();++i) {
            auto key=path[i]->key;
            while(!key.empty()) {if(key==scope){boundary=std::min(boundary,i);break;}key=scopes[key]["parent"].get<std::string>();}
        }
        switching->boundary=boundary;
        if(dag && boundary<path.size())switching->end=subtree_end(boundary);
        paused.erase(std::remove_if(paused.begin(),paused.end(),[&](const std::shared_ptr<Frame>& frame){
            auto key=frame->key;while(!key.empty()){if(key==scope){frame->status="CANCELLED";report("ACTIVITY_CANCELLED",activity(frame),frame->id);return true;}key=scopes[key]["parent"].get<std::string>();}return false;
        }),paused.end());
    };
    struct TriggerJob {ServiceTrigger trigger;std::future<r2r::core::ExecutionResult> future;std::shared_ptr<std::atomic<bool>> cancel;};
    std::vector<TriggerJob> trigger_jobs;
    struct OutputJob {std::string id;uint64_t speech_revision;std::future<r2r::core::ExecutionResult> future;std::shared_ptr<std::atomic<bool>> cancel;};
    std::vector<OutputJob> output_jobs;
    try {
        report("ARBITRATION_WAITING",{{"state_version",version},{"kind","task_arbitration"}});
        for(const auto& owner:bp["owners"])owners.insert(owner["step_id"].get<std::string>());
        // Subscribe once; ASR/observation adapters share these session inputs.
        if(state->conversation) {
            const auto topic="r2r/pubsub/arbitration_stream/"+sid;
            transport_->subscribe_control_snapshot(topic,[state](std::string_view raw) {
                if(raw.size()>8192)return;
                try {
                    const auto item=Json::parse(raw);
                    const auto id=item.at("decision_id").get<std::string>();
                    auto seq=item.at("sequence").get<uint64_t>();
                    const auto text=item.at("text").get<std::string>();
                    std::lock_guard<std::mutex> lock(state->mutex);
                    auto found=state->streams.find(id);
                    if(state->closed || found==state->streams.end() || state->stream_revision!=state->conversation->input_revision())return;
                    if(seq!=found->second+1)return;
                    state->conversation->stream(id,seq,text);found->second=seq;
                } catch(const std::exception&) {}
            });subscriptions.push_back(topic);
        }
        for(const auto& item:bp["sources"].items()) {
            auto kind=item.value().value("kind","");
            if(kind=="signal")continue;
            std::string topic;
            if(kind=="event")topic="r2r/pubsub/task_events/"+sid+"/"+item.key();
            else {
                topic=item.value()["binding"].get<std::string>();size_t at=0;
                while((at=topic.find("{session}",at))!=std::string::npos){topic.replace(at,9,sid);at+=sid.size();}
                if(topic.rfind("r2r/pubsub/",0)!=0)topic="r2r/pubsub/"+topic;
            }
            transport_->subscribe_control_snapshot(topic,[this,sid,source=item.key(),internal=[&]{const auto values=bp.value("monitor_sources",Json::array());return std::find(values.begin(),values.end(),item.key())!=values.end();}()](std::string_view raw) {
                if(raw.size()>60000)return;
                try {
                    auto admission=submit_task_event(sid,source,Json::parse(raw),internal);
                    if(!admission.value("accepted",false)) {
                        TaskEvent e;e.session_id=sid;e.status="ARBITRATION_EVENT_REJECTED";e.result={{"source",source},{"admission",admission}};
                        e.timestamp_us=context_.time().get_time_us();emit_event(e);
                    }
                }catch(const std::exception& error) {
                    TaskEvent e;e.session_id=sid;e.status="ARBITRATION_EVENT_REJECTED";e.result={{"source",source},{"reason",error.what()}};
                    e.timestamp_us=context_.time().get_time_us();emit_event(e);
                }
            });subscriptions.push_back(topic);
        }
        Json bootstrap={{"steps",bp["owners"]},{"input",source.value("input",Json::object())},{"context",source.value("context",Json::object())}};
        if(source.contains("__io"))bootstrap["__io"]=source["__io"];
        auto compiled=compile_dag(bootstrap,name,sid,{},true);if(compiled.empty())throw std::runtime_error("arbiter/service bootstrap failed");
        std::vector<r2r::proto::DistributedTaskUnit> owner_units;
        for(const auto& [node,units]:compiled) {
            if(node==context_.manifest().uuid)owner_units.insert(owner_units.end(),units.begin(),units.end());
            else {
                for(const auto& unit:units) {
                    const auto p=Json::parse(unit.params_json());
                    if(!p.value("__background",false) || p.value("channel",std::string())!="task_services" || p.value("__arbitration_only",false))
                        throw std::runtime_error("only service owners may bootstrap remotely");
                }
                if(!transport_->dispatch_plan(node,sid,context_.manifest().uuid,units) || !transport_->start_session(node,sid))
                    throw std::runtime_error("remote service bootstrap not confirmed");
            }
        }
        if(!alive() || (!owner_units.empty() && !handle_dispatch(sid,context_.manifest().uuid,owner_units,{},true)))throw std::runtime_error("arbitration bootstrap cancelled");
        handle_signal(sid+"_START",true,context_.manifest().uuid);
        auto root=make_frame("task","",Json::object(),"");root->structural=true;path.push_back(root);
        while(alive() && !finished && session_now()<deadline) {
            auto view=snapshot("task");
            view["held"]=held;
            view["observed_at_ms"]=now_ms();
            {std::lock_guard<std::mutex> lock(state->mutex);state->runtime=std::move(view);}
            if(state->conversation && !decision && !switching && Clock::now()>=next_availability_check) {
                next_availability_check=Clock::now()+std::chrono::milliseconds(100);
                for(const auto& scope:scopes.items())if(scope.value().value("protocol",std::string())=="r2r.arbitration.v2") {
                    Json event;{std::lock_guard<std::mutex> lock(state->mutex);event=state->conversation->dependency_event(bp["contracts"][scope.key()]["scope_path"].get<std::string>());}
                    if(event.is_null())continue;
                    auto revision=arbitration_contract_digest(availability(scope.key()));
                    if(observed_availability[scope.key()]==revision)continue;observed_availability[scope.key()]=revision;
                    std::lock_guard<std::mutex> lock(state->mutex);
                    bool queued=std::any_of(state->inbox.begin(),state->inbox.end(),[&](const auto& item){return item["source"]==event["source"] && item["event_id"]==event["event_id"];});
                    if(!queued && state->inbox.size()<limits["pending_events"].get<size_t>())state->inbox.push_back(event);
                }
            }
            if(state->conversation) {
                uint64_t speech_revision;Json pending;
                {std::lock_guard<std::mutex> lock(state->mutex);state->conversation->tick();speech_revision=state->conversation->speech_revision();pending=state->conversation->pending_outputs();}
                for(auto it=output_jobs.begin();it!=output_jobs.end();) {
                    if(speech_revision>it->speech_revision)it->cancel->store(true);
                    if(it->future.wait_for(std::chrono::milliseconds(0))!=std::future_status::ready){++it;continue;}
                    auto result=it->future.get();std::string status="UNKNOWN";
                    if(result.data.is_object() && result.data.value("output_id",std::string())==it->id) {
                        auto claimed=result.data.value("status",std::string());
                        if(claimed=="COMPLETED" || claimed=="CANCELLED" || claimed=="FAILED" || claimed=="UNKNOWN")status=claimed;
                    }
                    try {std::lock_guard<std::mutex> lock(state->mutex);state->conversation->receipt(it->id,status);}
                    catch(const std::exception& error){report("CONVERSATION_RECEIPT_CONFLICT",{{"output_id",it->id},{"detail",error.what()}});}
                    report("CONVERSATION_OUTPUT_RECEIPT",{{"output_id",it->id},{"status",status}});it=output_jobs.erase(it);
                }
                if(output_jobs.empty() && !pending.empty()) {
                    const auto output=pending.front();auto id=output["output_id"].get<std::string>();
                    {std::lock_guard<std::mutex> lock(state->mutex);if(!state->conversation->submitted(id))continue;}
                    auto flag=std::make_shared<std::atomic<bool>>(false);
                    Json request={{"output_id",id},{"conversation_id",output["conversation_id"]},{"decision_id",output["decision_id"]},{"text",output["text"]},{"kind",output["kind"]}};
                    Json args={{"service",output["service_id"]},{"request",request},{"request_timeout_ms",output["timeout_ms"]},{"__await_cancel_receipt",true},{"__stop_timeout_ms",1000},{"__dynamic_task",true}};
                    task_control_->register_step(sid,id,args);task_control_->register_execution(sid,id,flag);
                    output_jobs.push_back({id,output["speech_revision"].get<uint64_t>(),std::async(std::launch::async,[this,sid,id,args,flag]{return debug_service_call(sid,id,args,flag);}),flag});
                }
            }
            for(auto it=trigger_jobs.begin();it!=trigger_jobs.end();) {
                if(it->future.wait_for(std::chrono::milliseconds(0))!=std::future_status::ready){++it;continue;}
                auto result=it->future.get();auto trigger=std::move(it->trigger);it=trigger_jobs.erase(it);
                const auto& definition=bp["services"][trigger.service];
                if(result.success && definition.contains("publish")) {
                    const auto& event=*trigger.event;auto out=definition["publish"]["source"].get<std::string>();
                    auto correlation=event.value("correlation",Json::object());correlation["root_event_id"]=correlation.value("root_event_id",event["event_id"]);correlation["parent_event_id"]=event["event_id"];
                    Json published={{"event_id","derived_"+std::to_string(++decision_id)},{"data",result.data},{"timestamp_ms",event["timestamp_ms"]},{"correlation",correlation}};
                    if(definition["publish"].contains("type"))published["type"]=definition["publish"]["type"];
                    try {
                        auto accepted=submit_task_event(sid,out,published);if(!accepted.value("accepted",false))report("COMPOSITION_EVENT_REJECTED",{{"source",out},{"admission",accepted}});
                    }catch(const std::exception& e) {report("COMPOSITION_EVENT_FAILED",{{"service",trigger.service},{"event_id",event["event_id"]},{"detail",e.what()}});}
                }else if(!result.success)report("COMPOSITION_EVENT_FAILED",{{"service",trigger.service},{"event_id",trigger.event->at("event_id")},{"detail",result.message}});
            }
            while(trigger_jobs.size()<16) {
                ServiceTrigger trigger;{std::lock_guard<std::mutex> lock(state->mutex);
                    auto next=std::find_if(state->triggers.begin(),state->triggers.end(),[&](const ServiceTrigger& candidate){return std::none_of(trigger_jobs.begin(),trigger_jobs.end(),[&](const auto& job){return job.trigger.service==candidate.service;});});
                    if(next==state->triggers.end())break;trigger=std::move(*next);state->triggers.erase(next);
                }
                if(++execution_count>limits["total_activations"].get<size_t>())throw std::runtime_error("Task execution activation limit");
                const auto id=trigger.service;const auto definition=bp["services"][id];const auto& event=*trigger.event;
                auto flag=std::make_shared<std::atomic<bool>>(false);auto request_id="event_call_"+std::to_string(++decision_id);
                auto values=data_snapshot(state,event,task_io_snapshot(state->sid,event),true);
                for (const auto& sample:trigger.matched) if(sample.second!=trigger.event)values[sample.first]=*sample.second;
                trigger.matched.clear();
                Json request;
                try {request=bind_task_value(definition["on_event"]["request"],{{"event",event},{"sources",values}});}
                catch(const std::exception& e) {report("COMPOSITION_EVENT_FAILED",{{"service",id},{"event_id",event["event_id"]},{"detail",e.what()}});continue;}
                auto implementation=definition;
                if(definition.contains("primitive")) {
                    // Enter the same finite request scope as a composite. The
                    // existing resident owner handles the actual primitive call.
                    implementation={{"steps",Json::array({{{"step_id","invoke"},{"service",id},{"request",{{"from","request"}}}}})},
                                    {"result",{{"from","steps.invoke.result"}}}};
                }
                Json args={{"__graph_version",dag?2:1},{"request",request},{"__composition",implementation},{"__composition_id",id},{"__composition_services",bp["services"]},{"__composition_timeout_ms",definition.value("timeout_ms",30000)},
                    {"__composition_event",event},{"__composition_sources",values},{"__task_input",source.value("input",Json::object())},{"__task_context",source.value("context",Json::object())}};
                trigger_jobs.push_back({std::move(trigger),std::async(std::launch::async,[this,sid,request_id,args,flag]{return run_composition(sid,request_id,args,flag);}),flag});
            }
            std::deque<TaskEvent> terminals;
            {std::lock_guard<std::mutex> lock(state->mutex);terminals.swap(state->terminals);}
            for(const auto& t:terminals) {
                if(owners.count(t.step_id))throw std::runtime_error("resident owner terminated: "+t.step_id+" "+t.status);
                bool matched=false;
                for(auto& f:path)if(f->physical.count(t.step_id)) {f->returned.emplace(f->physical.at(t.step_id),t);matched=true;break;}
                if(!matched && t.step_id.rfind("c",0)!=0)report("ARBITRATION_LATE_TERMINAL",{{"step_id",t.step_id},{"status",t.status}});
            }
            // A journal terminal precedes all scheduler signals. Wait for its
            // publication fence before dispatching or reusing any resource.
            for(auto& f:path)for(auto it=f->returned.begin();it!=f->returned.end();) {
                auto unit=f->units.find(it->first);if(unit==f->units.end()){++it;continue;}
                const auto status=task_control_->execution_state(sid,unit->second.step_uuid());
                if(status.is_null() || !status.value("published",false)){++it;continue;}
                auto t=it->second;auto local=it->first;it=f->returned.erase(it);f->running.erase(local);
                ++version;
                if(t.status=="COMPLETED") {f->done.insert(local);f->results[local]=t.result;}
                else if(t.status=="SKIPPED")f->skipped.insert(local);
                else if(switching && f->status=="PAUSING") {
                    if(!status.value("confirmed",false)) {f->status="UNKNOWN";held=true;report("ACTIVITY_UNKNOWN",activity(f),f->id);}
                    else {
                        auto mode=scopes[f->key].value("resume",Json::object()).value("mode","after_step");
                        if(!switching->cancelled && mode=="checkpoint" && !t.execution_binding.contains("checkpoint"))throw std::runtime_error("paused execution omitted checkpoint: "+local);
                        if(!switching->cancelled && mode=="restart_step" && unit->second.primitive_name()=="R2R.Control.ServiceCall") {
                            auto p=Json::parse(unit->second.params_json());if(p.contains("__devices"))throw std::runtime_error("device commands cannot be automatically restarted");
                        }
                        if(t.execution_binding.contains("checkpoint"))f->checkpoints[local]=t.execution_binding["checkpoint"];
                        if(t.execution_binding.contains("checkpoint") || (!switching->cancelled && mode=="restart_step")) {
                            auto action=unit->second.primitive_name();auto p=Json::parse(unit->second.params_json());
                            if(p.contains("service"))for(const auto& owner:bp["owners"])if(owner["step_id"]==p["service"])action=owner["action"].get<std::string>();
                            if(t.execution_binding.contains("execution_contract")) {
                                const auto& contract=t.execution_binding["execution_contract"];
                                const auto resumption=contract.value("resumption",Json::object());
                                if(mode=="checkpoint" && !resumption.contains("checkpoint_version"))throw std::runtime_error("executor has no checkpoint contract");
                                if(mode=="restart_step" && !resumption.value("restartable",false))throw std::runtime_error("executor cannot restart step");
                                f->resume_contracts[local]=contract;
                            } else {
                                if(unit->second.primitive_name()!="R2R.Control.ServiceCall")throw std::runtime_error("checkpoint executor contract not attested");
                                auto spec=catalog_->describe(action);if(!spec || !spec->resumption.is_object())throw std::runtime_error("missing checkpoint capability");
                                f->resume_contracts[local]={{"id",spec->id},{"version",spec->version},{"author",spec->author},{"resumption",spec->resumption}};
                            }
                        }
                        f->compiled=false;
                    }
                } else {f->status=(Json::parse(unit->second.params_json()).contains("__devices") && !status.value("confirmed",false))?"UNKNOWN":"FAILED";held=true;report("ACTIVITY_FAILED",{{"activity",activity(f)},{"step",local},{"detail",t.error_detail}},f->id);lifecycle("activity.failed",f);}
            }
            if(switching) {
                bool running=false,unknown=false;
                for(size_t i=switching->boundary;i<switching->end;++i) {
                    auto f=path[i];running|=std::any_of(f->running.begin(),f->running.end(),[&](const auto& local){return f->units.count(local) && !structural_member(f,local);});unknown|=f->status=="UNKNOWN";
                }
                if(unknown || (running && Clock::now()>switching->deadline)) {
                    held=true;report("ARBITRATION_SWITCH_BLOCKED",{{"reason",unknown?"stop_unconfirmed":"boundary_timeout"}});switching.reset();
                } else if(!running) {
                    auto sw=*switching;switching.reset();auto mode=sw.cancelled?"replace":scopes[sw.key].value("transition",Json::object()).value("mode","insert");
                    size_t pause_count=paused.size()+sw.end-sw.boundary;
                    if(dag) {
                        pause_count=std::count_if(paused.begin(),paused.end(),[&](auto frame){return !frame->structural && frame!=sw.existing;});
                        for(size_t i=sw.boundary;i<sw.end;++i)if(!path[i]->structural)++pause_count;
                    }
                    if(mode=="insert" && pause_count>limits["paused_depth"].get<size_t>())throw std::runtime_error("paused activity stack limit");
                    std::vector<std::shared_ptr<Frame>> new_paused;
                    if(sw.existing)paused.erase(std::remove(paused.begin(),paused.end(),sw.existing),paused.end());
                    auto displaced=sw.boundary<path.size()?path[sw.boundary]:std::shared_ptr<Frame>();
                    while(sw.end>sw.boundary) {
                        auto f=path[--sw.end];path.erase(path.begin()+sw.end);f->status=mode=="insert"?"PAUSED":"CANCELLED";report("ACTIVITY_"+f->status,activity(f),f->id);
                        if(mode=="insert")new_paused.push_back(f);else lifecycle("activity.cancelled",f);
                    }
                    // Parent frames precede their structural children; pop restores
                    // the outer frame before rebuilding its suspended child path.
                    for(const auto& f:new_paused)paused.push_back(f);
                    if(!sw.cancelled) {
                        auto next=sw.existing?sw.existing:make_frame(sw.key,sw.decision["intent"],sw.decision.value("slots",Json::object()),sw.scope);
                        if(!sw.existing)next->trace_origin=sw.decision.value("__trace_origin",Json::object());
                        if(sw.existing) {
                            next->status=next->paused_status;next->compiled=false;
                            if(next->status=="WAITING") {next->status="RUNNING";next->waiting_source.clear();++next->round;next->done.clear();next->skipped.clear();next->results=Json::object();}
                        }
                        if(dag && displaced) {
                            next->parent_id=displaced->parent_id;next->return_to=mode=="insert"?displaced->id:displaced->return_to;
                            if(mode=="replace" && displaced->structural) {next->structural=true;next->member=displaced->member;next->business_id=displaced->business_id;}
                        }
                        attach(next);restore_children(bool(sw.existing));
                    }
                    if(dag && sw.cancelled && displaced && displaced->structural) {
                        auto parent=std::find_if(path.begin(),path.end(),[&](auto owner){return owner->id==displaced->parent_id;});
                        if(parent!=path.end()) {
                            (*parent)->running.erase(displaced->member);(*parent)->skipped.insert(displaced->member);
                            if((*parent)->units.count(displaced->member)) {auto skipped=std::make_shared<RuntimeTask>();skipped->unit=(*parent)->units.at(displaced->member);task_control_->register_execution(sid,skipped->unit.step_uuid(),skipped->cancel_flag);skip_scope_step(skipped);}
                        }
                    }
                    if(sw.cancelled && !paused.empty()) {
                        auto previous=dag?std::find_if(paused.begin(),paused.end(),[&](auto frame){return displaced && frame->id==displaced->return_to;}):std::prev(paused.end());
                        if(previous!=paused.end()) {auto parent=*previous;paused.erase(previous);parent->status=parent->paused_status;parent->compiled=false;
                        attach(parent);restore_children(false);report("ACTIVITY_RESUMED",activity(parent),parent->id);}
                    }
                    held=false;++version;
                }
            }
            if(decision && decision->future.valid() && decision->future.wait_for(std::chrono::seconds(0))==std::future_status::ready) {
                const int64_t check_t0 = timing_enabled ? steady_ns() : 0;
                std::unique_lock<std::mutex> admission(state->admission,std::defer_lock);
                if(!decision->base.is_null())admission.lock();
                auto result=decision->future.get();auto current_scope=decision->scopes[decision->cursor];
                bool version_stale = (decision->version != version);
                bool u_stale = false;
                bool a_stale = false;
                bool closed_stale = false;
                if(!decision->base.is_null()) {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    closed_stale = state->closed;
                    u_stale = (decision->base["input_revision"] != state->conversation->input_revision());
                }
                if(!decision->base.is_null() && decision->base["availability_revision"]!=arbitration_contract_digest(availability(current_scope))) a_stale = true;
                bool is_stale = false;
                if (ablation_mode == HarnessAblationMode::NoFreshness) {
                    is_stale = closed_stale;
                } else if (ablation_mode == HarnessAblationMode::NoUs) {
                    is_stale = closed_stale || version_stale || a_stale;
                } else {
                    is_stale = closed_stale || version_stale || u_stale || a_stale;
                }
                if(is_stale) {
                    report("ARBITRATION_STALE_DECISION",{{"event_id",decision->event["event_id"]},{"based_on",decision->version},{"current",version},
                        {"stale_reasons",{{"v_s",version_stale},{"u_s",u_stale},{"a_s",a_stale}}}});
                    // Re-evaluate the unconsumed event against the new active path.
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if(state->conversation)state->conversation->discard_streams("stale_decision");
                    if(!decision->base.is_null() && decision->event.value("source",std::string())=="__lifecycle")
                        state->inbox.push_back(decision->event);
                    else state->inbox.push_front(decision->event);
                    state->decision_in_flight = false;
                    state->changed.notify_all();
                    decision.reset();
                } else if(!result.success) {decision_error(current_scope,result.message);set_decision_in_flight(false);decision.reset();}
                else try {
                    std::optional<Conversation::Prepared> prepared;
                    auto d=result.data;
                    if(!decision->base.is_null()) {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        prepared=state->conversation->prepare(d,decision->base,bp["contracts"][current_scope],decision->event);
                        if(!prepared->output.is_null() && scopes[current_scope]["arbitration"].contains("interaction")) {
                            const auto& binding=scopes[current_scope]["arbitration"]["interaction"];
                            prepared->output["service_id"]=binding["service"];
                            prepared->output["timeout_ms"]=binding.value("timeout_ms",5000);
                        }
                        d=prepared->value["decision"];
                    } else validate_arbitration_decision(d);
                    const int64_t commit_t0 = timing_enabled ? steady_ns() : 0;
                    const double check_us = timing_enabled ? (commit_t0 - check_t0) / 1000.0 : 0.0;
                    auto commit=[&] {
                        clear_preparation(decision->event);
                        if(!prepared) {
                            if(state->conversation){std::lock_guard<std::mutex> lock(state->mutex);state->conversation->consume_legacy(decision->event);}
                            return;
                        }
                        {std::lock_guard<std::mutex> lock(state->mutex);state->conversation->commit(*prepared,decision->event);state->streams.clear();}
                        Json admitted_payload={{"decision_id",prepared->decision_id},{"base",prepared->base},{"decision",prepared->value["decision"]}};
                        if(ablation_mode!=HarnessAblationMode::Full || version_stale || u_stale || a_stale) {
                            admitted_payload["stale_bypassed"]={{"v_s",version_stale},{"u_s",u_stale},{"a_s",a_stale}};
                        }
                        if(timing_enabled) {
                            admitted_payload["timing_us"]={
                                {"snapshot_us",decision->snapshot_us},
                                {"check_us",check_us},
                                {"commit_dispatch_us",(steady_ns()-commit_t0)/1000.0},
                                {"worker_turn_us",(check_t0-decision->dispatched_ns)/1000.0}
                            };
                        }
                        report("ARBITRATION_ADMITTED",admitted_payload);
                        if(timing_enabled) {
                            const double total_commit_us = (steady_ns()-commit_t0)/1000.0;
                            report("ARBITRATION_TIMING",{{"decision_id",prepared->decision_id},
                                {"event_id",decision->event["event_id"]},
                                {"snapshot_us",decision->snapshot_us},
                                {"check_us",check_us},
                                {"commit_dispatch_us",total_commit_us},
                                {"worker_turn_us",(check_t0-decision->dispatched_ns)/1000.0}});
                        }
                        if(!prepared->output.is_null())report("CONVERSATION_OUTPUT",prepared->output);
                    };
                    if(prepared && d["kind"]=="intent") {
                        const auto name=d["intent"].get<std::string>();
                        if(scopes[current_scope]["groups"].contains(name)) {
                            const auto target=scopes[current_scope]["groups"][name].get<std::string>();
                            bool existing=std::any_of(path.begin(),path.end(),[&](auto frame){return frame->key==target;}) || std::any_of(paused.begin(),paused.end(),[&](auto frame){return frame->key==target;});
                            const auto status=availability(current_scope)[name]["status"].get<std::string>();
                            const auto mode=scopes[target].value("transition",Json::object()).value("mode","insert");
                            const bool transition_handles_busy=path.size()>1 && (mode=="enqueue" || mode=="insert" || mode=="replace");
                            if((!existing || d.value("new_instance",false)) &&
                               (status=="BLOCKED" || (status=="WAITING" && !transition_handles_busy))) {
                                report("ARBITRATION_REJECTED",{{"reason","RESOURCE_BUSY"},{"intent",name},{"availability",status},{"proposal",d}});
                                prepared->value={{"decision",{{"kind","wait"},{"reason","dependency"}}}};prepared->pending=nullptr;prepared->output=nullptr;
                                commit();set_decision_in_flight(false);decision.reset();continue;
                            }
                        }
                    }
                    auto kind=d["kind"].get<std::string>();
                    pending_trace_origin={{"event_id",decision->event["event_id"]},{"decision_id",decision->base.is_object()?decision->base.value("decision_id",std::string()):std::string()},
                        {"contract_sha256",bp["contracts"][current_scope].value("contract_sha256",std::string())}};
                    report("ARBITRATION_DECIDED",{{"event_id",decision->event["event_id"]},{"decision_id",pending_trace_origin["decision_id"]},{"contract_sha256",pending_trace_origin["contract_sha256"]},{"decision",d},{"state_version",version},{"scope",current_scope}});
                    if(kind=="unhandled" && ++decision->cursor<decision->scopes.size()){commit();dispatch_decision(*decision);continue;}
                    if(kind=="intent") {
                        auto intent=d["intent"].get<std::string>();if(!scopes[current_scope]["groups"].contains(intent))throw std::invalid_argument("Intent has no entry in arbitration scope: "+intent);
                        auto key=scopes[current_scope]["groups"][intent].get<std::string>();
                        if(held && scopes[key].value("transition",Json::object()).value("mode","insert")!="replace")throw std::invalid_argument("held activity requires an explicit replacement error handler");
                        auto found=std::find_if(path.begin()+1,path.end(),[&](auto f){return f->key==key;});
                        if(found!=path.end() && !d.value("new_instance",false)) {update_frame(*found,d.value("slots",Json::object()));wake_waiter(decision->event);}
                        else {
                            auto previous=std::find_if(paused.rbegin(),paused.rend(),[&](auto f){return f->key==key;});
                            if(previous!=paused.rend() && !d.value("new_instance",false)) {
                                auto target=*previous;update_frame(target,d.value("slots",Json::object()));begin_switch(d,current_scope,key,false,target);commit();set_decision_in_flight(false);decision.reset();continue;
                            }
                            if(d.value("new_instance",false) && !scopes[key].value("allow_new_instance",false))throw std::invalid_argument("Intent group does not allow new_instance");
                            auto mode=scopes[key].value("transition",Json::object()).value("mode","insert");
                            if(mode=="enqueue" && path.size()>1) {
                                auto existing=std::find_if(queued.begin(),queued.end(),[&](const Json& entry){return entry["key"]==key;});
                                if(existing!=queued.end() && !d.value("new_instance",false)) {
                                    auto merged=(*existing)["decision"].value("slots",Json::object());merged.update(d.value("slots",Json::object()));
                                    merged=check_slots(scopes[key],merged);(*existing)["decision"]["slots"]=merged;
                                } else {
                                    if(queued.size()>=limits["queued_activities"].get<size_t>())throw std::invalid_argument("queued activity limit");
                                    d["slots"]=check_slots(scopes[key],d.value("slots",Json::object()));
                                    auto queued_decision=d;queued_decision["__trace_origin"]=pending_trace_origin;
                                    queued.push_back({{"scope",execution_scope(current_scope)},{"key",key},{"decision",queued_decision}});
                                }
                                ++version;report("ACTIVITY_QUEUED",{{"intent",intent},{"queued_count",queued.size()}});
                            } else {d["slots"]=check_slots(scopes[key],d.value("slots",Json::object()));begin_switch(d,current_scope,key);}
                        }
                    } else if(kind=="update" || kind=="cancel") {
                        std::shared_ptr<Frame> target;
                        if(!d.contains("target")) {
                            if(path.size()>1)target=path.back();
                            if(dag && current_scope!="task") {
                                auto current=snapshot(current_scope)["current"];
                                target=nullptr;for(const auto& frame:path)if(!current.is_null() && frame->id==current["instance_id"])target=frame;
                            }
                        }
                        else {for(const auto& f:path)if(f->id==d["target"])target=f;for(const auto& f:paused)if(f->id==d["target"])target=f;}
                        if(!target || target==path.front())throw std::invalid_argument("decision target is not a visible activity");
                        if(!owns_scope(current_scope,target->key))throw std::invalid_argument("decision target belongs to another arbiter");
                        if(kind=="update") {update_frame(target,d["slots"]);wake_waiter(decision->event);}
                        else if(std::find(path.begin()+1,path.end(),target)!=path.end()) {
                            begin_switch(d,current_scope,target->key,true);
                            switching->boundary=std::distance(path.begin(),std::find(path.begin(),path.end(),target));
                            if(dag)switching->end=subtree_end(switching->boundary);
                            for(size_t i=switching->boundary;i<switching->end;++i) {
                                auto f=path[i];f->status="PAUSING";std::vector<std::string> ids;
                                for(const auto& local:f->running)if(f->units.count(local))ids.push_back(f->units.at(local).step_uuid());
                                task_control_->interrupt_executions(sid,ids);interrupt_scope(sid,ids);
                            }
                        }
                        else {
                            paused.erase(std::remove_if(paused.begin(),paused.end(),[&](auto frame){
                                if(frame==target || (frame->structural && frame->business_id==target->business_id)) {
                                    frame->status="CANCELLED";report("ACTIVITY_CANCELLED",activity(frame),frame->id);return true;
                                }
                                return false;
                            }),paused.end());++version;
                        }
                    }
                    commit();set_decision_in_flight(false);decision.reset();
                } catch(const std::exception& e){decision_error(current_scope,e.what());set_decision_in_flight(false);decision.reset();}
            }
            // Dispatch only when no state transition is pending. Already running
            // work keeps progressing while arbitration is evaluating a snapshot.
            if(!held && !switching && !decision && !path.empty()) {
                const auto dispatch_frames=dag?path:std::vector<std::shared_ptr<Frame>>{path.back()};
                for(const auto& f:dispatch_frames) {
                if(std::find(path.begin(),path.end(),f)==path.end())continue;
                const auto& scope=scopes[f->key];
                if(f->status=="WAITING" && scope.contains("repeat") && session_now()-f->began>std::chrono::milliseconds(scope["repeat"].value("timeout_ms",300000))) {
                    f->status="FAILED";held=true;report("ACTIVITY_WAIT_TIMEOUT",activity(f),f->id);lifecycle("activity.wait_timeout",f);
                }
                if(f->status=="RUNNING") {
                    if(!f->compiled) {
                        if(scope.contains("repeat")) {f->waiting_source=scope["repeat"]["wait_for"];report("ACTIVITY_TURN_STARTED",activity(f),f->id);}
                        try {compile_frame(f);}
                        catch(const std::exception& error) {
                            f->status="FAILED";held=true;
                            report("ACTIVITY_FAILED",{{"activity",activity(f)},{"detail",error.what()}},f->id);
                            lifecycle("activity.failed",f);continue;
                        }
                    }
                    bool complete=true;
                    for(const auto& item:scope["body"]) {
                        auto local=item["step_id"].get<std::string>();if(f->done.count(local)||f->skipped.count(local))continue;
                        complete=false;
                        if(!dag && item.contains("__group") && !f->running.empty())break;
                        if(f->running.count(local))continue;
                        auto unit=f->units.at(local);auto p=Json::parse(unit.params_json());
                        bool ready=false,impossible=false;
                        {
                            std::lock_guard<std::mutex> lock(tasks_mutex_);auto& session=active_sessions_.at(sid);
                            auto logic=p.value("__logic",Json(true));
                            auto truth=task_truth(logic,[&](const std::string& ref){return processed_signals_.count(ref)?1:session.impossible_signals.count(ref)?0:-1;});
                            ready=truth==1;impossible=truth==0;
                            if(logic.is_boolean())for(const auto& dep:unit.wait_for_uuids())if(!processed_signals_.count(dep))ready=false;
                        }
                        if(impossible) {
                            f->skipped.insert(local);
                            if(dag) {auto skipped=std::make_shared<RuntimeTask>();skipped->unit=unit;task_control_->register_execution(sid,unit.step_uuid(),skipped->cancel_flag);skip_scope_step(skipped);}
                            continue;
                        }
                        if(!ready) {if(!dag && item.contains("__group"))break;continue;}
                        p["__composition_sources"]=data_snapshot(state,Json::object(),task_io_snapshot(state->sid,Json::object()));p["__task_context"]=runtime_context(f);p["__task_context"]["resume"]=f->checkpoints.value(local,Json());unit.set_params_json(p.dump());f->units[local]=unit;
                        f->running.insert(local);
                        if(item.contains("__group")) {
                            auto child=make_frame(item["__group"],f->intent,f->slots,f->key,true);
                            child->member=local;child->parent_id=f->id;child->business_id=f->business_id;
                            if(dag) {child->bound_context=runtime_context(f);child->bound_context.update(task_control_->bind(sid,unit.step_uuid(),p).value("__projection",Json::object()));}
                            attach(child);++version;
                            if(!dag)break;
                            continue;
                        }
                        if(!dispatch_dynamic_unit(sid,unit))throw std::runtime_error("activity dispatch rejected");
                    }
                    if(complete && f->running.empty() && !f->entry_started && scope.contains("entry")) {
                        f->entry_started=true;auto intent=scope["entry"].get<std::string>();
                        auto child=make_frame(scope["groups"][intent],intent,Json::object(),f->key,f!=path.front());
                        if(f!=path.front()){f->running.insert("__entry");child->member="__entry";child->parent_id=f->id;}
                        if(dag)child->parent_id=f->id;
                        attach(child);++version;continue;
                    }
                    if(complete && f->running.empty() && scope.contains("arbiters"))continue;
                    if(complete && f->running.empty() && f!=path.front()) {
                        if(scope.contains("repeat")) {
                            if(f->pending_refresh) {
                                if(f->round>=scope["repeat"].value("max_iterations",100))throw std::runtime_error("conditional repeat iteration limit");
                                f->pending_refresh=false;++f->round;f->done.clear();f->skipped.clear();f->results=Json::object();f->compiled=false;++version;continue;
                            }
                            Json roots={{"context",runtime_context(f)},{"steps",Json::object()}};for(const auto& r:f->results.items())roots["steps"][r.key()]={{"result",r.value()}};
                            auto until=bind_task_value(scope["repeat"]["until"],roots);if(!until.is_boolean())throw std::runtime_error("repeat.until must resolve to boolean");
                            if(!until.get<bool>()) {
                                if(f->round>=scope["repeat"].value("max_iterations",100))throw std::runtime_error("conditional repeat iteration limit");
                                f->status="WAITING";f->waiting_source=scope["repeat"]["wait_for"];++version;report("ACTIVITY_WAITING",activity(f),f->id);continue;
                            }
                        }
                        Json public_result=f->results;
                        try {
                            if(scope.contains("result")) {
                                Json roots={{"context",runtime_context(f)},{"input",source.value("input",Json::object())},{"steps",Json::object()}};
                                for(const auto& r:f->results.items())roots["steps"][r.key()]={{"result",r.value()}};
                                public_result=bind_task_value(scope["result"],roots);
                            }
                            r2r::core::validate_flow_result(scope,public_result);
                        } catch(const std::exception& error) {
                            f->status="FAILED";held=true;
                            report("ACTIVITY_FAILED",{{"activity",activity(f)},{"detail",error.what()}},f->id);
                            lifecycle("activity.failed",f);continue;
                        }
                        if(dag)path.erase(std::find(path.begin(),path.end(),f));else path.pop_back();
                        f->public_result=public_result;
                        f->status="COMPLETED";++version;report("ACTIVITY_COMPLETED",{{"activity",activity(f)},{"results",f->results},{"result",public_result}},f->id);
                        bool returning=scope.value("transition",Json::object()).value("after_success","resume")=="resume";
                        if(f->structural && path.size()>0) {
                            auto parent=path.back();
                            if(dag) {auto owner=std::find_if(path.begin(),path.end(),[&](auto item){return item->id==f->parent_id;});if(owner==path.end())throw std::runtime_error("completed group parent is missing");parent=*owner;}
                            parent->running.erase(f->member);parent->done.insert(f->member);parent->results[f->member]=public_result;
                            if(parent->units.count(f->member)) {
                                const auto& u=parent->units.at(f->member);task_control_->record_result(sid,u.step_uuid(),public_result);
                                task_control_->emit(sid,u.step_uuid(),"__success__",public_result);
                                auto params=Json::parse(u.params_json());if(params.contains("__branches")){task_control_->emit(sid,u.step_uuid(),selected_task_branch(params["__branches"],public_result),public_result);task_control_->emit(sid,u.step_uuid(),"__selection__",public_result);}
                                task_control_->emit(sid,u.step_uuid(),"__settled__",{{"status","COMPLETED"}});
                                handle_signal(u.emit_success_uuid(),true,context_.manifest().uuid);
                            }
                        } else if(returning && !paused.empty()) {
                            auto previous=dag?std::find_if(paused.begin(),paused.end(),[&](auto item){return item->id==f->return_to;}):std::prev(paused.end());
                            if(previous!=paused.end()) {auto parent=*previous;paused.erase(previous);parent->status=parent->paused_status;parent->compiled=false;attach(parent);restore_children(false);report("ACTIVITY_RESUMED",activity(parent),parent->id);}
                        }
                        // Apply return before notifying the owning arbiter.
                        lifecycle("activity.completed",f);
                        if(source.contains("finish_when") && source["finish_when"]["intent"]==f->intent && f->scope_parent=="task")finished=true;
                    }
                }
                }
                if(path.size()==1 && !queued.empty() && paused.empty()) {auto q=queued.front();queued.pop_front();path.push_back(make_frame(q["key"],q["decision"]["intent"],q["decision"].value("slots",Json::object()),q["scope"]));++version;}
            }
            const auto& root_frame=path.front();
            const bool initializing_root=(dag || path.size()==1) && (root_frame->done.size()+root_frame->skipped.size()<scopes["task"]["body"].size() || !root_frame->running.empty());
            const bool active_peers=dag && std::any_of(path.begin()+1,path.end(),[&](const auto& frame) {
                const auto& scope=scopes[frame->key];
                return scope.contains("arbiters") && frame->compiled &&
                       frame->done.size()+frame->skipped.size()>=scope["body"].size();
            });
            if(!finished && !decision && !switching && (!initializing_root || active_peers)) {
                Json event;
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    auto next=state->inbox.begin();
                    if(state->conversation && !held) {
                        auto input=std::find_if(next,state->inbox.end(),[](const auto& item) {
                            return item.value("source",std::string())!="__lifecycle";
                        });
                        if(input!=state->inbox.end())next=input;
                    }
                    if(next!=state->inbox.end() && (!held || next->value("source",std::string())=="__lifecycle")) {
                        event=*next;state->inbox.erase(next);
                    }
                }
                if(!event.is_null()) {
                    auto correlation=event.value("correlation",Json::object());
                    if(correlation.contains("turn_id")) {
                        bool visible=false;auto matches=[&](auto frame){return correlation["turn_id"]==frame->id+"_turn_"+std::to_string(frame->round);};
                        visible=std::any_of(path.begin(),path.end(),matches) || std::any_of(paused.begin(),paused.end(),matches);
                        if(!visible) {report("ARBITRATION_EVENT_REJECTED",{{"event_id",event["event_id"]},{"reason","stale_turn"}});continue;}
                    }
                    Decision pending;pending.event=event;
                    std::vector<std::string> event_roots;
                    if(dag)for(auto it=path.rbegin();it!=path.rend();++it)event_roots.push_back((*it)->key);
                    else event_roots.push_back(path.back()->key);
                    std::set<std::string> visited;
                    for(auto key:event_roots)while(!key.empty()) {
                        if(!visited.insert(key).second)break;
                        const auto& scope=scopes[key];
                        std::vector<std::string> endpoints;
                        if(scope.contains("arbitration"))endpoints.push_back(key);
                        if(scope.contains("arbiters"))for(const auto& endpoint:scope["arbiters"])endpoints.push_back(endpoint.get<std::string>());
                        for(const auto& endpoint:endpoints) {
                            const auto events=scopes[endpoint]["arbitration"].value("event_sources",Json::array());
                            if(event.value("source","")=="__lifecycle") {
                                if(event.value("owner_scope","task")==key && owns_scope(endpoint,event["data"].value("scope",key)))pending.scopes.push_back(endpoint);
                            } else if(std::find(events.begin(),events.end(),event["source"])!=events.end())pending.scopes.push_back(endpoint);
                        }
                        key=scope["parent"].get<std::string>();
                    }
                    if(dag)std::stable_sort(pending.scopes.begin(),pending.scopes.end(),[&](const auto& a,const auto& b) {
                        auto depth=[&](std::string key){key=execution_scope(key);size_t result=0;while(!key.empty()){++result;key=scopes[key]["parent"].get<std::string>();}return result;};
                        if(depth(a)!=depth(b))return depth(a)>depth(b);
                        return scopes[a].value("priority",0)>scopes[b].value("priority",0);
                    });
                    if(!pending.scopes.empty()){decision=std::move(pending);dispatch_decision(*decision);}
                    else report("ARBITRATION_UNHANDLED",{{"event_id",event["event_id"]}});
                }
            }
            // Prevent a resumed question/action from overtaking the event that
            // supplied its slots. Further work is fenced while a decision runs.
            if(decision) { /* event ingress and current executions remain live */ }
            std::unique_lock<std::mutex> lock(state->mutex);state->changed.wait_for(lock,std::chrono::milliseconds(10));
        }
        if(alive() && !finished)throw std::runtime_error("arbitration Task session deadline exceeded");
        if(finished && alive()) {
            {std::lock_guard<std::mutex> lock(state->mutex);state->phase="COMPLETED";}
            // Drain dependency/producer calls while their resident owners can still acknowledge cancellation.
            for(auto& job:output_jobs)job.cancel->store(true);
    for(auto& job:output_jobs)if(job.future.valid())job.future.wait();
    for(auto& job:trigger_jobs)job.cancel->store(true);
            if(decision && decision->cancel)decision->cancel->store(true);
            for(auto& job:trigger_jobs)if(job.future.valid())job.future.wait();
            if(decision && decision->future.valid())decision->future.wait();
            // No request may remain active when a successful session closes.
            r2r::core::PythonProcessPool::instance().cancel_session(sid);
            auto end=Clock::now()+std::chrono::milliseconds(limits["stop_timeout_ms"].get<int>());
            bool drained=false;
            while(alive() && Clock::now()<end) {
                bool draining=false;{std::lock_guard<std::mutex> lock(tasks_mutex_);for(const auto& [id,t]:running_tasks_)if(t->unit.task_session_id()==sid)draining=true;}
                if(!draining){drained=true;break;}std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if(alive() && !drained)throw std::runtime_error("resident owner cleanup deadline exceeded");
            if(alive())finish_session(sid,"SESSION_COMPLETED");
        }
    }catch(const std::exception& e) {if(alive()){report("ARBITRATION_FAILED",{{"detail",e.what()},{"state_version",version}});abort_session_internal(sid,true);}}
    {std::lock_guard<std::mutex> lock(state->mutex);state->closed=true;if(state->conversation)state->conversation->discard_streams("session_closed");state->changed.notify_all();}
    for(const auto& topic:subscriptions)transport_->unsubscribe_control_snapshot(topic);
    for(auto& job:output_jobs)job.cancel->store(true);
    for(auto& job:output_jobs)if(job.future.valid())job.future.wait();
    for(auto& job:trigger_jobs)job.cancel->store(true);
    for(auto& job:trigger_jobs)if(job.future.valid())job.future.wait();
    if(decision && decision->future.valid()) {task_control_->close_session(sid);decision->future.wait();}
    archive_task_io(sid);
    {std::lock_guard<std::mutex> lock(arbitration_mutex_);arbitration_sessions_.erase(sid);}
}
}
