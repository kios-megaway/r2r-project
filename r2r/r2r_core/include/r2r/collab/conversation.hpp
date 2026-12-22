#pragma once
#include <r2r/arbitration.hpp>
#include <r2r/collab/task_arbitration.hpp>
#include <r2r/core/request_contract.hpp>
#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <set>

namespace r2r::collab {
// Access is serialized by the owning ArbitrationSession.
class Conversation {
public:
    using Json=nlohmann::json;
    struct Prepared {Json value,pending,output,base;std::string scope,decision_id,fingerprint;};
    using MonotonicClock=std::function<int64_t()>;
    explicit Conversation(std::string runtime,std::string session,MonotonicClock clock=[] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }) : runtime_(std::move(runtime)),session_(std::move(session)),clock_(std::move(clock)) {}
    bool accepts_clarification(const Json& correlation) const {
        if(!correlation.contains("clarification_id"))return true;
        const auto& id=correlation["clarification_id"];
        if(!id.is_string())return false;
        for(const auto& item:pending_)if(item.second["clarification_id"]==id && item.second["__deadline_ms"].template get<int64_t>()>clock_())return true;
        return false;
    }
    uint64_t input_revision() const {return input_revision_;}
    size_t unresolved_count() const {return unresolved_.size();}
    bool capacity() {prune_outputs();return unresolved_.size()<64 && outputs_.size()<256;}
    void observation(const Json& value) {
        while(observations_.size()>=64)observations_.erase(observations_.begin());
        observations_[value.at("evidence_id").get<std::string>()]=value;
        append("observation",{{"evidence",value}});
    }
    void stream(const std::string& id,uint64_t sequence,const std::string& text) {
        auto& current=streams_[id];
        require_stream(sequence==current.first+1 && current.second.size()+text.size()<=4096);
        current.first=sequence;current.second+=text;
        append("text.delta",{{"decision_id",id},{"sequence",sequence},{"text",text},{"provisional",true}});
    }
    void discard_streams(const std::string& reason) {
        for(const auto& item:streams_)append("text.revoke",{{"decision_id",item.first},{"reason",reason}});
        streams_.clear();
    }
    void input(const Json& event) {
        discard_streams("new_input");
        const auto key=event.at("source").get<std::string>()+":"+event.at("event_id").get<std::string>();
        unresolved_[key]=event;++input_revision_;
        if(event.value("data",Json::object()).value("text",Json()).is_string()) {
            ++speech_revision_;
            for(auto& item:outputs_)if(item.second["kind"]=="question" && item.second["status"]=="PENDING" && !item.second.value("submitted",false)) {
                item.second["status"]="CANCELLED";
                append("output_receipt",{{"output_id",item.first},{"status","CANCELLED"},{"reason","answered_before_submission"}});
            }
        }
        append("input",{{"event",event}});
    }
    Json freeze(Json context,const Json& contract,const Json& event,const std::string& decision_id) {
        expire();
        const auto scope=contract.at("scope_path").get<std::string>();
        context["schema_version"]="r2r.arbitration.context.v2";
        context["base"]={{"runtime_instance_id",runtime_},{"session_id",session_},
            {"scope_instance_id",context.at("scope_instance_id")},{"decision_id",decision_id},
            {"conversation_id",session_},{"state_version",context.at("state_version")},
            {"conversation_revision",revision_},{"input_revision",input_revision_},
            {"contract_sha256",contract.at("contract_sha256")},{"availability_revision","unknown"},
            {"event_ids",Json::array({event.at("event_id")})}};
        context["contract"]=contract;
        context["conversation"]=snapshot(scope);
        for(const auto* field:{"runtime_instance_id","session_id","conversation_id","identity_mode","conversation_revision","input_revision","outputs","unresolved_inputs","first_cursor","last_cursor"})context["conversation"].erase(field);
        for(const auto* field:{"session_id","scope_instance_id","state_version"})context.erase(field);
        context["input_events"]=Json::array();for(const auto& item:unresolved_)context["input_events"].push_back(item.second);
        if(std::none_of(context["input_events"].begin(),context["input_events"].end(),[&](const auto& item){return item["source"]==event["source"] && item["event_id"]==event["event_id"];}))context["input_events"].push_back(event);
        std::sort(context["input_events"].begin(),context["input_events"].end(),[](const auto& a,const auto& b){return a.at("sequence")<b.at("sequence");});
        context["availability"]=Json::object();
        for(const auto& intent:contract.at("intents").items())context["availability"][intent.key()]={{"status","UNKNOWN"},{"reasons",Json::array({{{"code","EXECUTION_CHECK_REQUIRED"},{"dependency",intent.key()},{"detail","resource grant checked at execution admission"}}})},{"age_ms",0},{"valid_for_ms",0},{"instances",Json::array()}};
        return context;
    }
    Prepared prepare(const Json& wire,const Json& frozen,const Json& contract,const Json& event) const {
        auto value=r2r::arbitration::admit(wire,frozen);
        if(committed_.size()>=65536)throw std::invalid_argument("decision identity limit");
        using r2r::arbitration::require;
        require(wire.dump().size()<=60000,"arbitration response exceeds 60000 bytes");
        std::set<std::string> known;
        known.insert(event.at("event_id").get<std::string>());
        for(const auto& item:unresolved_)known.insert(item.second.at("event_id").get<std::string>());
        for(const auto& item:pending_)for(const auto& id:item.second.at("evidence_ids"))known.insert(id.get<std::string>());
        for(const auto& record:records_)if(record["kind"]=="input")known.insert(record["event"]["event_id"].get<std::string>());
        for(const auto& item:observations_) {
            const auto& value=item.second;
            if(value.value("success",false) && value.value("fresh",false) &&
               now_ms()-value.at("observed_at_ms").get<int64_t>()<=value.at("max_age_ms").get<int64_t>())known.insert(item.first);
        }
        auto check_evidence=[&](const Json& ids){for(const auto& id:ids)require(known.count(id.get<std::string>()),"unknown evidence id");};
        Json pending=nullptr,output=nullptr;
        if(value.contains("draft")) {
            const auto& draft=value["draft"];const auto name=draft.at("intent").get<std::string>();
            require(contract["intents"].contains(name),"draft Intent not authorized");check_evidence(draft["evidence_ids"]);
            auto schema=contract["intents"][name]["slots_schema"];schema.erase("required");
            auto partial=r2r::core::normalize_request_value(draft["partial_slots"],schema,"partial_slots");
            Json missing=Json::array();
            for(const auto& field:contract["intents"][name]["slots_schema"].value("required",Json::array()))if(!partial.contains(field.get<std::string>()))missing.push_back(field);
            pending=draft;pending["partial_slots"]=partial;pending["missing_fields"]=missing;pending["owner"]={{"kind","arbitration"},{"instance_id",frozen.at("scope_instance_id")}};pending["draft_id"]=frozen.at("decision_id");pending["clarification_id"]=frozen.at("decision_id").get<std::string>()+"_clarify";pending["__deadline_ms"]=clock_()+300000;
        }
        if(value.contains("interaction")) {
            require(outputs_.size()<256,"interaction outbox full");
            output=value["interaction"];check_evidence(output["evidence_ids"]);
            if(output["kind"]=="question" && !pending.is_null()) {
                auto properties=contract["intents"][pending["intent"].get<std::string>()]["slots_schema"].value("properties",Json::object());
                for(const auto& target:output["slot_targets"])require(properties.contains(target.get<std::string>()),"question targets unknown slot");
            }
            auto kind=value["decision"]["kind"].get<std::string>();
            if(output["kind"]=="inform") {
                auto format=output["template"].get<std::string>();
                require(format!="accepted" || kind=="intent" || kind=="update","accepted requires scheduling admission");
                require(format!="completed" || (event.value("source",std::string())=="__lifecycle" && event.value("type",std::string())=="activity.completed"),"completed requires runtime completion evidence");
                require(format!="stopped" || (event.value("source",std::string())=="__lifecycle" && event.value("type",std::string())=="activity.cancelled"),"stopped requires runtime stop evidence");
                require(format!="started","started requires execution-start evidence");
                require(format!="clarification_expired","clarification expiry output is runtime owned");
                require(format!="waiting" || (kind=="wait" && value["decision"].value("reason",std::string())=="dependency"),"waiting requires dependency wait");
                require(format!="unavailable","unavailable requires authoritative dependency evidence");
                static const std::map<std::string,std::string> text={{"accepted","请求已接纳，执行状态将由运行时更新。"},{"waiting","请求正在等待所需设备或服务。"},{"completed","活动已完成。"},{"stopped","活动已停止。"}};
                output["text"]=text.at(format);
            }
            output["output_id"]=frozen.at("decision_id").get<std::string>()+"_output";
            output["conversation_id"]=session_;output["decision_id"]=frozen.at("decision_id");
            output["runtime_instance_id"]=runtime_;output["status"]="PENDING";output["speech_revision"]=speech_revision_;output["created_revision"]=revision_+1;
        }
        return {value,pending,output,frozen,contract.at("scope_path").get<std::string>(),frozen.at("decision_id").get<std::string>(),arbitration_contract_digest(wire)};
    }
    void consume_legacy(const Json& event) {
        const auto key=event.at("source").get<std::string>()+":"+event.at("event_id").get<std::string>();
        if(unresolved_.erase(key))append("legacy_input_handled",{{"event_id",event.at("event_id")},{"source",event.at("source")}});
    }
    Json dependency_event(const std::string& scope) const {auto it=dependency_waiters_.find(scope);return it==dependency_waiters_.end()?Json():it->second;}
    bool commit(const Prepared& prepared,const Json& event) {
        auto previous=committed_.find(prepared.decision_id);
        if(previous!=committed_.end()) {
            if(previous->second!=prepared.fingerprint)throw std::invalid_argument("decision_identity_conflict");return false;
        }
        committed_[prepared.decision_id]=prepared.fingerprint;
        auto stream=streams_.find(prepared.decision_id);
        if(stream!=streams_.end()) {
            if(!prepared.output.is_null() && prepared.output.value("text",std::string())==stream->second.second)
                append("text.commit",{{"decision_id",prepared.decision_id},{"output_id",prepared.output["output_id"]},{"text",stream->second.second}});
            else append("text.revoke",{{"decision_id",prepared.decision_id},{"reason","output_not_admitted"}});
            streams_.erase(stream);
        }
        auto key=event.at("source").get<std::string>()+":"+event.at("event_id").get<std::string>();if(prepared.value["decision"].value("reason",std::string())!="dependency")unresolved_.erase(key);
        if(prepared.value["decision"].value("reason",std::string())=="dependency")dependency_waiters_[prepared.scope]=event;
        else dependency_waiters_.erase(prepared.scope);
        if(!prepared.pending.is_null()) {
            pending_[prepared.scope]=prepared.pending;
            if(!prepared.output.is_null() && prepared.output.contains("service_id")) {
                pending_[prepared.scope]["__output_service"]=prepared.output["service_id"];
                pending_[prepared.scope]["__output_timeout_ms"]=prepared.output["timeout_ms"];
            }
        }
        else if(prepared.value["decision"]["kind"]!="unhandled")pending_.erase(prepared.scope);
        prune_outputs();
        if(!prepared.output.is_null())outputs_[prepared.output["output_id"].get<std::string>()]=prepared.output;
        append("decision",{{"scope_path",prepared.scope},{"decision",prepared.value},{"base",prepared.base},{"proposal_sha256",prepared.fingerprint},{"event_id",event["event_id"]}});
        if(!prepared.output.is_null())append("output",{{"output",prepared.output}});
        return true;
    }
    void tick() {expire();}
    bool awaiting_input() const {
        if(!pending_.empty())return true;
        for(const auto& item:outputs_)if(item.second["kind"]=="question" &&
            item.second.value("speech_revision",uint64_t(0))==speech_revision_ &&
            item.second["status"]!="CANCELLED" && item.second["status"]!="FAILED")return true;
        return false;
    }
    bool awaiting_dependency() const {return !dependency_waiters_.empty();}
    uint64_t speech_revision() const {return speech_revision_;}
    Json pending_outputs() const {
        Json values=Json::array();for(const auto& item:outputs_)if(item.second["status"]=="PENDING" && !item.second.value("submitted",false) && item.second.contains("service_id"))values.push_back(item.second);
        std::sort(values.begin(),values.end(),[](const auto& a,const auto& b){return a.value("created_revision",uint64_t(0))<b.value("created_revision",uint64_t(0));});return values;
    }
    bool submitted(const std::string& id) {
        auto& value=outputs_.at(id);
        if(value["status"]!="PENDING" || value.value("submitted",false))return false;
        value["submitted"]=true;append("output_submitted",{{"output_id",id}});return true;
    }
    Json snapshot(const std::string& scope="/task") const {
        Json turns=Json::array(),outputs=Json::array();
        for(const auto& record:records_) {
            if(record["cursor"].get<uint64_t>()<=reset_cursor_)continue;
            if(record["kind"]=="input" && record["event"].value("data",Json::object()).value("text",Json()).is_string())
                turns.push_back({{"record_id","record_"+std::to_string(record["cursor"].get<uint64_t>())},{"role","user"},{"text",record["event"]["data"]["text"]},{"evidence_ids",Json::array({record["event"]["event_id"]})}});
            else if(record["kind"]=="output") {auto output_id=record["output"]["output_id"].get<std::string>();auto status=outputs_.count(output_id)?outputs_.at(output_id)["status"]:record["output"]["status"];turns.push_back({{"record_id","record_"+std::to_string(record["cursor"].get<uint64_t>())},{"role","assistant"},{"text",record["output"]["text"]},{"evidence_ids",record["output"]["evidence_ids"]},{"delivery_state",status}});}
        }
        for(const auto& item:outputs_)outputs.push_back(item.second);
        Json pending=pending_.count(scope)?pending_.at(scope):Json();
        if(!pending.is_null() && pending["__deadline_ms"].get<int64_t>()<=clock_())pending=nullptr;
        if(!pending.is_null()){pending["remaining_ms"]=std::max<int64_t>(0,pending["__deadline_ms"].get<int64_t>()-clock_());pending.erase("__deadline_ms");pending.erase("__output_service");pending.erase("__output_timeout_ms");}
        return {{"runtime_instance_id",runtime_},{"session_id",session_},{"conversation_id",session_},{"participant_id","anonymous"},
            {"identity_mode","anonymous_session"},{"conversation_revision",revision_},{"input_revision",input_revision_},
            {"turns",turns},{"pending",pending},{"summary",nullptr},{"outputs",outputs},
            {"unresolved_inputs",unresolved_.size()},{"first_cursor",records_.empty()?revision_+1:records_.front()["cursor"].get<uint64_t>()},{"last_cursor",revision_}};
    }
    Json events(uint64_t after,size_t limit) const {
        if(after>revision_)throw std::invalid_argument("conversation cursor exceeds last_cursor");
        if(limit<1 || limit>256)throw std::invalid_argument("limit must be 1..256");
        Json values=Json::array();uint64_t next=after;
        for(const auto& record:records_)if(record["cursor"].get<uint64_t>()>after && values.size()<limit){values.push_back(record);next=record["cursor"].get<uint64_t>();}
        auto first=records_.empty()?revision_+1:records_.front()["cursor"].get<uint64_t>();
        return {{"events",values},{"next_cursor",next},{"last_cursor",revision_},{"first_cursor",first},{"truncated",after<first-1},{"has_more",next<revision_}};
    }
    Json reset(const std::string& request_id,uint64_t expected) {
        if(resets_.count(request_id)){if(resets_.at(request_id)!=expected)throw std::invalid_argument("reset_identity_conflict");return {{"accepted",true},{"duplicate",true}};}
        if(request_id.empty() || request_id.size()>128 || resets_.size()>=4096)throw std::invalid_argument("invalid reset identity or reset identity limit");
        if(expected!=input_revision_)return {{"accepted",false},{"reason","stale_input_revision"}};
        pending_.clear();unresolved_.clear();dependency_waiters_.clear();++input_revision_;reset_cursor_=revision_;resets_[request_id]=expected;
        for(auto& item:outputs_)if(item.second["kind"]=="question" && item.second["status"]=="PENDING" && !item.second.value("submitted",false)) {
            item.second["status"]="CANCELLED";append("output_receipt",{{"output_id",item.first},{"status","CANCELLED"},{"reason","conversation_reset"}});
        }
        append("reset",{{"request_id",request_id}});return {{"accepted",true},{"input_revision",input_revision_}};
    }
    Json receipt(const std::string& id,const std::string& status) {
        using r2r::arbitration::require;
        require(outputs_.count(id),"unknown output_id");
        static const std::set<std::string> statuses={"ACCEPTED","STARTED","COMPLETED","CANCELLED","FAILED","UNKNOWN"};
        require(statuses.count(status),"invalid output status");
        auto& output=outputs_.at(id);auto old=output["status"].get<std::string>();
        if(old==status)return output;
        require(old!="COMPLETED" && old!="CANCELLED" && old!="FAILED" && old!="UNKNOWN","terminal output status cannot change");
        require(!(old=="STARTED" && status=="ACCEPTED"),"output receipt out of order");
        output["status"]=status;append("output_receipt",{{"output_id",id},{"status",status}});return output;
    }
private:
    std::map<std::string,std::pair<uint64_t,std::string>> streams_;
    std::map<std::string,Json> observations_;
    static void require_stream(bool ok) {if(!ok)throw std::invalid_argument("invalid model stream sequence or size");}
    static int64_t now_ms() {return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();}
    void expire() {
        for(auto it=pending_.begin();it!=pending_.end();) {
            if(it->second["__deadline_ms"].template get<int64_t>()>clock_()){++it;continue;}
            const auto pending=it->second;const auto scope=it->first;it=pending_.erase(it);++input_revision_;
            for(auto& item:outputs_)if(item.second["decision_id"]==pending["draft_id"] && item.second["kind"]=="question" && item.second["status"]=="PENDING" && !item.second.value("submitted",false)) {
                item.second["status"]="CANCELLED";append("output_receipt",{{"output_id",item.first},{"status","CANCELLED"},{"reason","clarification_expired"}});
            }
            append("clarification_expired",{{"scope_path",scope},{"clarification_id",pending["clarification_id"]}});
            prune_outputs();
            if(outputs_.size()>=256)continue;
            Json output={{"kind","inform"},{"template","clarification_expired"},{"text","上次询问已超时，请重新确认需求。"},
                {"evidence_ids",pending["evidence_ids"]},{"output_id",pending["clarification_id"].get<std::string>()+"_expired"},
                {"conversation_id",session_},{"decision_id",pending["draft_id"]},{"runtime_instance_id",runtime_},{"status","PENDING"},{"speech_revision",speech_revision_},{"created_revision",revision_+1}};
            if(pending.contains("__output_service")){output["service_id"]=pending["__output_service"];output["timeout_ms"]=pending["__output_timeout_ms"];}
            outputs_[output["output_id"].get<std::string>()]=output;append("output",{{"output",output}});
        }
    }
    void append(const std::string& kind,Json record) {
        record["kind"]=kind;record["cursor"]=++revision_;record["timestamp_ms"]=now_ms();
        bytes_+=record.dump().size();records_.push_back(std::move(record));
        while(records_.size()>256 || bytes_>8*1024*1024){bytes_-=records_.front().dump().size();records_.pop_front();}
    }
    void prune_outputs() {
        while(outputs_.size()>=256) {
            auto it=std::find_if(outputs_.begin(),outputs_.end(),[](const auto& item){auto status=item.second.at("status");return status=="COMPLETED" || status=="CANCELLED" || status=="FAILED";});
            if(it==outputs_.end())break;outputs_.erase(it);
        }
    }
    std::string runtime_,session_;
    MonotonicClock clock_;
    uint64_t revision_=0,input_revision_=0,reset_cursor_=0,speech_revision_=0;
    size_t bytes_=0;
    std::deque<Json> records_;
    std::map<std::string,Json> unresolved_,pending_,outputs_,dependency_waiters_;
    std::map<std::string,uint64_t> resets_;
    std::map<std::string,std::string> committed_;
};
}
