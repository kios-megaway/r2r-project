#include <r2r/collab/task_composition.hpp>
#include <r2r/collab/task_control.hpp>
#include <r2r/collab/task_data.hpp>
#include <r2r/core/request_contract.hpp>
#include <regex>
#include <cstdint>
#include <set>
#include <stdexcept>

namespace r2r::collab {
using Json=nlohmann::json;
namespace {
void need(bool value,const std::string& message) { if(!value)throw std::invalid_argument("composition: "+message); }
void fields(const Json& value,const std::set<std::string>& allowed) {
    need(value.is_object(),"definition must be an object");
    for(const auto& item:value.items())need(allowed.count(item.key()),"unknown field "+item.key());
}
void scan_calls(const Json& node,std::set<std::string>& out) {
    if(node.is_object()) {
        if(node.contains("service")) {need(node["service"].is_string(),"service must be a string");out.insert(node["service"].get<std::string>());}
        if(node.contains("steps"))for(const auto& child:node["steps"])scan_calls(child,out);
    }
}
}
Json prepare_composition_instances(const Json& original,
        const std::function<Json(const std::string&)>& lookup) {
    if(!original.is_object() || !lookup || (!original.contains("services") && !original.contains("arbitration") && !original.contains("arbitrators")))return original;
    auto plan=normalize_task_bindings(original);
    Json owned=Json::object();
    const auto declared=plan.value("services",Json::object());
    need(declared.is_object(),"services must be an object");
    // IDs depend on the definition path, never on a runtime call namespace.
    // A hash keeps deeply nested paths below the service ID length limit.
    auto owner_id=[](const std::string& path) {
        uint64_t hash=14695981039346656037ull;
        for(unsigned char c:path) {hash^=c;hash*=1099511628211ull;}
        return "r2r_owned_"+std::to_string(hash);
    };
    std::function<void(Json&,const std::string&)> graph;
    graph=[&](Json& node,const std::string& path) {
        if(!node.is_object())return;
        if(node.contains("steps") && node["steps"].is_array())for(auto& step:node["steps"]) {
            if(!step.is_object())continue;
            const auto child=path+"/"+step.value("step_id",std::string());
            if(step.contains("steps"))graph(step,child);
            else if(step.contains("action") && step["action"].is_string() && !step.contains("service")) {
                const auto action=step["action"].get<std::string>();
                if(is_task_control(action))continue;
                if(step.contains("target") || step.contains("requirements"))continue;
                auto reference=action;
                if(action.find('@')==std::string::npos && step.contains("requires") && step["requires"].is_object() && step["requires"].value("version",Json()).is_string())
                    reference=action+"@"+step["requires"]["version"].get<std::string>();
                const auto spec=lookup(reference);
                if(!spec.is_object() || !spec.value("supports_service",false) || !spec.contains("request_schema") || !spec["request_schema"].is_object())continue;
                need(spec.value("lang",std::string())=="python" || spec.value("lang",std::string())=="cpp","unsupported resident primitive language: "+action);
                need(!step.value("background",false),"internal service calls must be finite");
                need(step.value("inputs",Json::object()).empty() && step.value("outputs",Json::object()).empty(),
                     "internal resident node "+child+" uses direct transport ports; pass Stream/Blob references through request channels");
                need(!step.contains("retry"),"internal resident requests cannot automatically retry an unknown outcome");
                const auto id=owner_id(child);
                need(!declared.contains(id) && !owned.contains(id),"internal owner ID collision at "+child);
                Json init=Json::object(),request=Json::object(),metadata=Json::object();
                std::set<std::string> args;
                for(const auto& arg:spec.value("args",Json::array()))args.insert(arg.at("name").get<std::string>());
                const auto params=step.value("params",Json::object());need(params.is_object(),"internal primitive params must be an object");
                for(const auto& item:params.items()) {
                    if(item.key().rfind("__",0)==0)metadata[item.key()]=item.value();
                    else if(args.count(item.key()) || (item.key()=="config" && spec.contains("config_schema")))init[item.key()]=item.value();
                    else request[item.key()]=item.value();
                }

                // Instance initialization may use session input/context/resources,
                // but never data that exists only in one request or sibling result.
                std::function<void(const Json&)> static_init=[&](const Json& v) {
                    if(v.is_object())for(const auto* key:{"from","$ref"})if(v.contains(key) && v[key].is_string()) {
                        const auto ref=v[key].get<std::string>();
                        need(ref.rfind("input.",0)==0 || ref.rfind("context.",0)==0,
                             "initialization arg at "+child+" must use session input/context, not "+ref);
                    }
                    if(v.is_structured())for(const auto& sub:v)static_init(sub);
                };
                static_init(init);
                Json owner={{"primitive",action},{"params",init}};
                for(const auto* key:{"requirements","target","cpu_cores","cpu_exclude","requires"})if(step.contains(key)) {owner[key]=step[key];step.erase(key);}
                owned[id]=owner;
                step.erase("action");step["service"]=id;step["request"]=request;
                if(metadata.empty())step.erase("params");else step["params"]=metadata;
            }
            if(step.contains("arbitration"))graph(step["arbitration"],child+"/arbitration");
            if(step.contains("arbitrators"))for(auto& item:step["arbitrators"].items())graph(item.value(),child+"/arbitrators/"+item.key());
        }
    };
    if(plan.contains("services"))for(auto& item:plan["services"].items())if(item.value().contains("steps"))graph(item.value(),"service/"+item.key());
    if(plan.contains("arbitration"))graph(plan["arbitration"],"arbitration");
    if(plan.contains("arbitrators"))for(auto& item:plan["arbitrators"].items())graph(item.value(),"arbitrators/"+item.key());
    // Local arbiter preparation graphs are service-owned too; business steps stay finite.
    std::function<void(Json&,const std::string&)> scopes=[&](Json& node,const std::string& path) {
        if(!node.is_object() || !node.contains("steps") || !node["steps"].is_array())return;
        for(auto& step:node["steps"]) {
            if(!step.is_object())continue;
            const auto child=path+"/"+step.value("step_id",std::string());
            if(step.contains("arbitration"))graph(step["arbitration"],child+"/arbitration");
            if(step.contains("arbitrators"))for(auto& item:step["arbitrators"].items())graph(item.value(),child+"/arbitrators/"+item.key());
            if(step.contains("steps"))scopes(step,child);
        }
    };
    scopes(plan,"task");
    for(const auto& item:owned.items())plan["services"][item.key()]=item.value();
    need(plan.value("services",Json::object()).size()<=32,"services and internal resident instances exceed the 32-instance limit");
    return plan;
}
void validate_task_compositions(const Json& plan) {
    if(!plan.is_object())return;
    const auto services=plan.value("services",Json::object());
    need(services.is_object() && services.size()<=32,"services requires at most 32 definitions");
    std::map<std::string,std::set<std::string>> graph;
    for(const auto& item:services.items()) {
        need(std::regex_match(item.key(),std::regex("[A-Za-z0-9_-]{1,80}")) && item.key().rfind("__",0)!=0,"invalid service ID");
        const auto& def=item.value();need(def.is_object(),"service must be an object");
        need(!def.contains("name") || def["name"].is_string(),"service name must be a string");
        need(def.contains("primitive")!=def.contains("steps"),"service binds primitive or steps, exclusively");
        // Trigger/publication describes the public request entrance, independent
        // of whether its implementation is one primitive or a graph.
        if(def.contains("on_event")) {
            fields(def["on_event"],{"trigger","request"});
            need(def["on_event"].contains("trigger"),"on_event requires trigger");
            const auto sources=plan.value("event_sources",Json::object());
            for(const auto& source:task_event_trigger_sources(def["on_event"]["trigger"]))
                need(sources.contains(source),"unknown on_event.trigger source "+source);
            need(def["on_event"].value("request",Json()).is_object(),"on_event requires request");
        }
        if(def.contains("publish")) {
            fields(def["publish"],{"source","type"});need(def.contains("on_event"),"publish requires on_event");
            need(def["publish"].value("source",Json()).is_string() && plan.value("event_sources",Json::object()).contains(def["publish"]["source"].get<std::string>()),"unknown publish source");
            need(!def["publish"].contains("type") || def["publish"]["type"].is_string(),"publish type must be a string");
        }
        if(!def.contains("steps")) {
            (void)task_service_owner(item.key(),def);
            const auto t=def.value("timeout_ms",Json(30000));need(t.is_number_integer() && t>=1 && t<=3600000,"timeout_ms outside 1..3600000");
            continue;
        }
        fields(def,{"name","steps","result","on_event","publish","timeout_ms","request_schema","result_channels"});
        r2r::core::validate_flow_contract(def);
        if(def.contains("request_schema")) {
            r2r::core::validate_request_schema(def["request_schema"]);
            need(def["request_schema"].value("type",std::string())=="object","request_schema.type must be object");
        }
        need(def["steps"].is_array() && !def["steps"].empty() && def["steps"].size()<=64,"steps requires 1..64 members");
        need(def.contains("result") && def["result"].is_object(),"composite needs named result channels");
        auto timeout=def.value("timeout_ms",Json(30000));need(timeout.is_number_integer() && timeout>=1 && timeout<=3600000,"timeout_ms outside 1..3600000");
        std::set<std::string> member_ids;
        for(const auto& step:def["steps"]) {
            need(step.is_object() && step.value("step_id",Json()).is_string() && member_ids.insert(step["step_id"].get<std::string>()).second,"missing or duplicate composite step_id");
            auto id=step.at("step_id").get<std::string>();
            need(std::regex_match(id,std::regex("[A-Za-z0-9_-]{1,80}")) && id.rfind("__",0)!=0,"invalid composite step_id");
            need(step.is_object() && !step.value("background",false) && !step.contains("on_intent") && !step.contains("arbitration") && !step.contains("arbitrators") && !step.contains("loop") && !step.contains("retry"),"composite members must be finite steps without loop/retry");
        }
        scan_calls(def,graph[item.key()]);

    }
    std::set<std::string> visiting,done;
    std::function<void(const std::string&)> visit=[&](const std::string& id) {
        need(services.contains(id),"unknown service "+id);
        if(done.count(id))return;
        need(visiting.insert(id).second,"recursive service dependency at "+id);
        for(const auto& dep:graph[id])visit(dep);
        visiting.erase(id);done.insert(id);
    };
    for(const auto& item:services.items())visit(item.key());
    // An event publication loop is separate from a request recursion loop.
    std::map<std::string,std::set<std::string>> edges;
    for(const auto& item:services.items())if(item.value().contains("on_event") && item.value().contains("publish"))
        for(const auto& source:task_event_trigger_sources(item.value()["on_event"]["trigger"]))
            edges[source].insert(item.value()["publish"]["source"].get<std::string>());
    visiting.clear();done.clear();
    std::function<void(const std::string&)> event_visit=[&](const auto& id) {
        if(done.count(id))return;
        need(visiting.insert(id).second,"unbounded event publication cycle at "+id);
        for(const auto& next:edges[id])event_visit(next);
        visiting.erase(id);done.insert(id);
    };
    for(const auto& item:edges)event_visit(item.first);
}
Json lower_composite_call(Json step,const Json& services) {
    if(step.contains("steps"))for(auto& child:step["steps"])child=lower_composite_call(child,services);
    if(!step.contains("service") || !step["service"].is_string() || !services.contains(step["service"].get<std::string>()))return step;
    const auto id=step["service"].get<std::string>();const auto& def=services[id];if(!def.contains("steps"))return step;
    need(!step.contains("action") && !step.contains("devices") && !step.contains("requirements") && !step.contains("target"),"composite placement/devices belong on leaves");
    need(step.value("request",Json()).is_object(),"composite call requires request");
    auto params=step.value("params",Json::object());
    need(params.is_object(),"call params must be object");for(const auto& p:params.items())need(p.key().rfind("__",0)==0,"put call arguments in request");
    if(def.contains("request_schema"))step["request"]=r2r::core::normalize_request_value(step["request"],def["request_schema"],"request",true);
    params["__flow_interface"]={{"kind","composition"},{"name",def.value("name",id)},{"request_schema",def.value("request_schema",Json())},{"result_channels",def.value("result_channels",Json())}};
    params["request"]=step["request"];params["__composition"]=def;params["__composition_id"]=id;params["__composition_services"]=services;
    params["__composition_timeout_ms"]=step.value("request_timeout_ms",def.value("timeout_ms",30000));params["__dynamic_task"]=true;
    auto t=params["__composition_timeout_ms"];need(t.is_number_integer() && t>=1 && t<=3600000,"request timeout outside 1..3600000");
    step.erase("service");step.erase("request");step.erase("request_timeout_ms");step["action"]="R2R.Control.CompositeCall";step["params"]=params;
    return step;
}
Json expand_task_composition(const Json& original) {
    if(!original.is_object() || !original.contains("services"))return original;
    auto plan=normalize_task_bindings(original);
    validate_task_compositions(plan);
    const auto services=plan["services"];
    for(auto& step:plan["steps"]) {
        step=lower_composite_call(step,services);
        if(plan.value("graph_version",1)==2 && step.value("action",std::string())=="R2R.Control.CompositeCall")step["params"]["__graph_version"]=2;
    }
    for(const auto& item:services.items())if(item.value().contains("steps"))plan["services"].erase(item.key());
    if(plan["services"].empty())plan.erase("services");
    return plan;
}
Json composition_validation_probes(const Json& plan) {
    if(!plan.is_object())return Json::array();
    Json probes=Json::array(),leaves=Json::object();auto services=plan.value("services",Json::object());
    for(const auto& item:services.items())if(!item.value().contains("steps"))leaves[item.key()]=item.value();
    auto add=[&](const Json& def) {
        Json probe={{"steps",Json::array()},{"input",plan.value("input",Json::object())},{"context",plan.value("context",Json::object())},{"event_sources",plan.value("event_sources",Json::object())}};
        if(plan.contains("graph_version"))probe["graph_version"]=plan["graph_version"];
        if(!leaves.empty())probe["services"]=leaves;
        for(auto step:def.at("steps"))probe["steps"].push_back(lower_composite_call(step,services));
        probe["steps"].push_back({{"step_id","__composition_result"},{"action","R2R.Control.Barrier"},{"params",{{"__projection",def.value("result",Json::object())},{"__dynamic_task",true}}}});
        probes.push_back(probe);
    };
    for(const auto& item:services.items())if(item.value().contains("steps"))add(item.value());
    std::function<void(const Json&)> arbiters=[&](const Json& node) {
        if(!node.is_object())return;
        if(node.contains("arbitration")) {const auto& b=node["arbitration"];if(b.contains("steps"))add({{"steps",b["steps"]},{"result",b.value("inputs",Json::object())}});}
        if(node.contains("arbitrators"))for(const auto& b:node["arbitrators"])if(b.contains("steps"))add({{"steps",b["steps"]},{"result",b.value("inputs",Json::object())}});
        if(node.contains("steps"))for(const auto& child:node["steps"])arbiters(child);
    };
    arbiters(plan);return probes;
}

}
