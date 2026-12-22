#include <r2r/collab/task_scheduler.hpp>
#include <r2r/collab/task_control.hpp>
#include <r2r/collab/task_composition.hpp>
#include <r2r/core/request_contract.hpp>
#include <r2r/transport/transport_manager.hpp>
#include <chrono>
#include <thread>

namespace r2r::collab {
using Json=nlohmann::json;
namespace {
void rename(Json& v,const std::map<std::string,std::string>& ids,bool logic=false) {
    if(logic && v.is_string()) {
        auto text=v.get<std::string>();auto dot=text.find('.');auto id=text.substr(0,dot);
        if(ids.count(id))v=ids.at(id)+(dot==std::string::npos?"":text.substr(dot));
    } else if(v.is_object() && (v.contains("from") || v.contains("$ref"))) {
        auto key=v.contains("from")?"from":"$ref";auto path=v.at(key).get<std::string>();
        if(path.rfind("steps.",0)==0) {auto dot=path.find('.',6);auto id=path.substr(6,dot-6);if(ids.count(id))v[key]="steps."+ids.at(id)+path.substr(dot);}
    } else if(v.is_structured())for(auto& child:v)rename(child,ids,logic);
}
}
r2r::core::ExecutionResult TaskScheduler::run_composition(const std::string& sid,const std::string& parent,const Json& p,const std::shared_ptr<std::atomic<bool>>& cancelled) {
    using Clock=std::chrono::steady_clock;
    using Result=r2r::core::ExecutionResult;
    const auto debugger=debug_controller(sid);
    const auto now=[&] {return debugger?debugger->clock():Clock::now();};
    const auto& definition=p.at("__composition");
    auto timeout=p.value("__composition_timeout_ms",30000);
    auto deadline=now()+std::chrono::milliseconds(timeout);
    auto stop_timeout=p.value("__stop_timeout_ms",5000);
    const auto prefix="c"+std::to_string(++composition_sequence_)+"_";
    std::vector<r2r::proto::DistributedTaskUnit> units;
    std::set<std::string> sent,done;
    std::string task_name;
    auto last_wait_report=Clock::now();
    auto alive=[&] {std::lock_guard<std::mutex> lock(tasks_mutex_);return active_sessions_.count(sid) && !closed_sessions_.count(sid);};
    auto report=[&](const std::string& status,const Json& data,const std::string& step=std::string()) {
        TaskEvent e;e.session_id=sid;e.step_id=step.empty()?parent:step;e.status=status;e.result=data;e.node_uid=context_.manifest().uuid;e.timestamp_us=context_.time().get_time_us();
        e.execution_binding={{"trace_id",sid},{"invocation_id",sid+"/"+e.step_id},{"parent_id",e.step_id==parent?std::string():sid+"/"+parent}};
        if(p.contains("__trace_origin"))e.execution_binding.update(p["__trace_origin"]);
        emit_event(e);
    };
    auto confirmed=[&] {
        for(const auto& u:units)if(sent.count(u.step_uuid())) {auto state=task_control_->execution_state(sid,u.step_uuid());if(state.is_null() || !state.value("published",false) || !state.value("confirmed",false))return false;}
        return true;
    };
    auto drain=[&] {
        std::vector<std::string> running;
        for(const auto& u:units)if(sent.count(u.step_uuid()) && !done.count(u.step_uuid()))running.push_back(u.step_uuid());
        task_control_->interrupt_executions(sid,running);interrupt_scope(sid,running);
        auto stop=Clock::now()+std::chrono::milliseconds(stop_timeout);
        while(alive() && Clock::now()<stop) {
            bool settled=true;
            for(const auto& id:running) {auto state=task_control_->execution_state(sid,id);settled&=!state.is_null() && state.value("published",false);}
            if(settled)return;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    try {
        if(cancelled && cancelled->load())return Result::error("composite cancelled before dispatch");
        auto public_request=p.value("request",Json::object());
        if(definition.contains("request_schema"))public_request=r2r::core::normalize_request_value(public_request,definition["request_schema"]);
        const auto services=p.value("__composition_services",Json::object());
        const auto parent_invocation=p.value("__invocation",Json::object());
        const auto parent_id=sid+"/"+parent;
        // A public composition call starts a fresh batch. Nested service calls
        // retain that batch while every leaf still has its own invocation ID.
        const auto batch_id=parent_invocation.value("parent_id",std::string()).empty()
            ?parent_id:parent_invocation.value("batch_id",parent_id);
        const Json child_invocation={{"parent_id",parent_id},{"batch_id",batch_id}};
        Json plan={{"steps",Json::array()},{"input",p.value("__task_input",Json::object())},{"context",p.value("__task_context",Json::object())}};
        plan["graph_version"]=p.value("__graph_version",1);
        // Reuse original resident owners and their initialization metadata.
        std::set<std::string> owners;
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            auto it=active_sessions_.find(sid);if(it==active_sessions_.end())return Result::error("composite session closed");
            if(++it->second.composition_activations>4096)throw std::runtime_error("session composition activation limit reached");
            task_name=it->second.task_name;
            for(const auto& [id,info]:it->second.steps)if(info.is_background) {
                auto params=Json::parse(info.last_unit.params_json());
                if(params.value("channel","")!="task_services")continue;
                plan["steps"].push_back({{"step_id",id},{"action",info.last_unit.primitive_name()},{"params",params},{"background",true}});owners.insert(id);
            }
        }
        auto body=definition.at("steps");
        // Flatten existing finite groups before namespacing all their generated steps.
        Json shape={{"graph_version",plan["graph_version"]},{"steps",body},{"context",plan["context"]},{"input",plan["input"]}};
        body=expand_dynamic_task(shape)["steps"];
        std::map<std::string,std::string> names;
        for(const auto& step:body)names[step.at("step_id")]=prefix+step.at("step_id").get<std::string>();
        const auto result_id=prefix+"__result";
        for(auto step:body) {
            auto id=step.at("step_id").get<std::string>();step["step_id"]=names.at(id);rename(step,names);
            if(step.contains("params") && step["params"].contains("__flow_members"))rename(step["params"]["__flow_members"],names,true);
            for(const auto* key:{"depends_on","waits","emits","signals"})if(step.contains(key))rename(step[key],names,true);
            step=lower_composite_call(step,services);
            if(step.value("action",std::string())=="R2R.Control.CompositeCall")step["params"]["__graph_version"]=plan["graph_version"];
            auto& params=step["params"];if(params.is_null())params=Json::object();
            if(debugger) {
                auto original=step.at("step_id").get<std::string>();
                for(const auto& [local,expanded]:names)if(expanded==original){original=local;break;}
                params["__definition_id"]=original;
            }
            params["__invocation"]=child_invocation;
            params["__parent_step_id"]=parent;if(p.contains("__trace_origin"))params["__trace_origin"]=p["__trace_origin"];
            params["__scope"]=prefix;params["__dynamic_task"]=true;params["__composition_leaf"]=true;
            params["__stop_confirmation"]=step.contains("devices")?"receipt":"return";
            params["__composition_request"]=public_request;params["__composition_event"]=p.value("__composition_event",Json::object());
            params["__composition_sources"]=p.value("__composition_sources",Json::object());
            if(params.contains("__devices"))params.erase("__devices"); // revalidated from public devices
            plan["steps"].push_back(step);
        }
        auto projection=definition.value("result",Json::object());rename(projection,names);
        Json result_step={{"step_id",result_id},{"action","R2R.Control.Barrier"},{"params",{{"__invocation",child_invocation},{"__projection",projection},{"__stop_confirmation","return"},{"__dynamic_task",true},{"__scope",prefix},{"__composition_leaf",true},
            {"__composition_request",public_request},{"__composition_event",p.value("__composition_event",Json::object())},{"__composition_sources",p.value("__composition_sources",Json::object())}}}};
        result_step["params"]["__parent_step_id"]=parent;
        if(p.contains("__trace_origin"))result_step["params"]["__trace_origin"]=p["__trace_origin"];
        if(definition.contains("result_channels"))result_step["params"]["__result_channels"]=definition["result_channels"];
        plan["steps"].push_back(result_step);
        {
            // compile_dag mutates the session symbol table; synchronize parent and child compilation.
            std::lock_guard<std::recursive_mutex> lock(compilation_mutex_);
            auto compiled=compile_dag(plan,task_name,sid,{},true,nullptr,true);
            if(compiled.empty())throw std::runtime_error("subgraph compilation failed");
            for(const auto& [node,batch]:compiled)for(const auto& unit:batch) {
                if(!owners.count(unit.step_uuid()))units.push_back(unit);
            }
        }
        Json interfaces=Json::array();
        for(const auto& unit:units) {
            auto params=Json::parse(unit.params_json());
            std::string assigned;
            {std::lock_guard<std::mutex> lock(tasks_mutex_);assigned=active_sessions_.at(sid).steps.at(unit.step_uuid()).current_node_uid;}
            Json entry={{"step_id",unit.step_uuid()},{"action",unit.primitive_name()},{"assigned_node",assigned}};
            for(const auto* key:{"__flow_interface","__flow_members","__parent_step_id","__flow_hidden"})if(params.contains(key))entry[key]=params[key];
            if(params.contains("service"))entry["service"]=params["service"];
            interfaces.push_back(entry);
        }
        report("FLOW_COMPILED",interfaces);
        report("COMPOSITION_STARTED",{{"call_id",parent},{"service",p.value("__composition_id",std::string())},{"instance_id",prefix},{"step_count",units.size()}});
        while(alive()) {
            if((cancelled && cancelled->load()) || now()>=deadline)throw std::runtime_error(cancelled && cancelled->load()?"composite cancelled":"composite deadline exceeded");
            bool progress=false;
            for(auto& unit:units) {
                const auto id=unit.step_uuid();if(done.count(id))continue;
                if(sent.count(id)) {
                    auto state=task_control_->execution_state(sid,id);
                    if(state.is_null() || !state.value("published",false))continue;
                    if((state.value("failed",false) || state.value("interrupted",false)) && !Json::parse(unit.params_json()).contains("__race_winner"))throw std::runtime_error("composite leaf failed: "+id);
                    done.insert(id);progress=true;continue;
                }
                auto params=Json::parse(unit.params_json());bool ready=false,impossible=false;
                {
                    std::lock_guard<std::mutex> lock(tasks_mutex_);auto it=active_sessions_.find(sid);if(it==active_sessions_.end())break;
                    auto logic=params.value("__logic",Json(true));
                    int truth=task_truth(logic,[&](const std::string& ref){return processed_signals_.count(ref)?1:it->second.impossible_signals.count(ref)?0:-1;});
                    ready=truth==1;impossible=truth==0;
                    if(logic.is_boolean())for(const auto& dep:unit.wait_for_uuids())if(!processed_signals_.count(dep))ready=false;
                }
                if(impossible){
                    auto skipped=std::make_shared<RuntimeTask>();skipped->unit=unit;
                    task_control_->register_execution(sid,id,skipped->cancel_flag);skip_scope_step(skipped);
                    done.insert(id);progress=true;continue;
                }
                if(!ready)continue;
                int remaining=std::max(1,int(std::chrono::duration_cast<std::chrono::milliseconds>(deadline-now()).count()));
                if(params.contains("request_timeout_ms"))params["request_timeout_ms"]=std::min(params["request_timeout_ms"].get<int>(),remaining);
                if(params.contains("__composition_timeout_ms"))params["__composition_timeout_ms"]=std::min(params["__composition_timeout_ms"].get<int>(),remaining);
                unit.set_params_json(params.dump());
                if(!dispatch_dynamic_unit(sid,unit,true))throw std::runtime_error("composite dispatch rejected");
                sent.insert(id);progress=true;
            }
            if(done.size()==units.size()) {
                if(!sent.count(result_id))throw std::runtime_error("composite result was not selected");
                auto result=task_control_->bind(sid,parent,{{"value",{{"from","steps."+result_id+".result"}}}}).at("value");
                r2r::core::validate_flow_result(definition,result);
                if(!confirmed())throw std::runtime_error("composite leaf stop unconfirmed");
                task_control_->composition_stop(sid,parent,true);
                report("COMPOSITION_COMPLETED",{{"call_id",parent},{"instance_id",prefix},{"result",result}});
                return Result::ok("composite completed",result);
            }
            if(!progress) {
                if(Clock::now()-last_wait_report>std::chrono::seconds(1)) {
                    Json pending=Json::array();for(const auto& unit:units)if(!done.count(unit.step_uuid()))pending.push_back(unit.step_uuid());
                    report("COMPOSITION_WAITING",{{"call_id",parent},{"instance_id",prefix},{"pending",pending}});last_wait_report=Clock::now();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        throw std::runtime_error("composite session closed");
    }catch(const std::exception& e) {
        drain();task_control_->composition_stop(sid,parent,confirmed());report("COMPOSITION_FAILED",{{"call_id",parent},{"instance_id",prefix},{"detail",e.what()}});
        return Result::error(e.what());
    }
}
}
