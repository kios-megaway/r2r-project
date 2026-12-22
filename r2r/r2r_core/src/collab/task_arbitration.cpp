#include <r2r/collab/task_composition.hpp>
#include <r2r/collab/task_data.hpp>
#include <r2r/collab/task_arbitration.hpp>
#include <r2r/core/request_contract.hpp>
#include <r2r/collab/task_control.hpp>
#include <r2r/transport/stream_sha256.hpp>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
#include <regex>
#include <set>
#include <stdexcept>

namespace r2r::collab {
using Json=nlohmann::json;
namespace {
void need(bool ok,const std::string& message) {if(!ok)throw std::invalid_argument(message);}
bool ident(const Json& v) {
    static const std::regex id("[A-Za-z0-9_-]{1,80}");
    return v.is_string() && std::regex_match(v.get<std::string>(),id);
}
void keys(const Json& value,const std::set<std::string>& allowed,const std::string& path) {
    need(value.is_object(),path+" must be an object");
    for(const auto& item:value.items())need(allowed.count(item.key()),path+": unknown field "+item.key());
}
void integer(const Json& v,int min,int max,const std::string& field) {
    need(v.is_number_integer() && v>=min && v<=max,field+" outside "+std::to_string(min)+".."+std::to_string(max));
}
void public_params(const Json& params) {
    need(params.is_object(),"params must be an object");
    for(const auto& p:params.items())need(p.key().rfind("__",0)!=0 && p.key()!="channel","internal params/channel are framework owned");
}
std::string primitive_binding_reference(const Json& node) {
    auto reference=node.value("action",node.value("primitive",std::string()));
    const auto required=node.value("requires",Json::object());
    if(!reference.empty() && reference.find('@')==std::string::npos && required.is_object() && required.value("version",Json()).is_string())
        reference+="@"+required["version"].get<std::string>();
    return reference;
}
void rebind(Json& v,const std::map<std::string,std::string>& names) {
    if(v.is_object() && (v.contains("from") || v.contains("$ref"))) {
        const auto key=v.contains("from")?"from":"$ref";
        if(v[key].is_string()) {
            auto path=v[key].get<std::string>();
            if(path.rfind("steps.",0)==0) {
                auto end=path.find('.',6);auto id=path.substr(6,end-6);
                if(names.count(id))v[key]="steps."+names.at(id)+(end==std::string::npos?"":path.substr(end));
            }
        }
    } else if(v.is_object()) {
        for(auto& item:v.items())if(item.key()!="__composition" && item.key()!="__composition_services" && item.key()!="__composition_request" && item.key()!="__composition_event" && item.key()!="__composition_sources")rebind(item.value(),names);
    } else if(v.is_array())for(auto& child:v)rebind(child,names);
}
void logic(Json& v,const std::map<std::string,std::string>& names) {
    if(v.is_string()) {
        auto text=v.get<std::string>();auto dot=text.find('.');auto id=text.substr(0,dot);
        if(names.count(id))v=names.at(id)+(dot==std::string::npos?"":text.substr(dot));
    } else if(v.is_structured())for(auto& child:v)logic(child,names);
}
}
std::string arbitration_contract_digest(const Json& value) {
    std::function<std::string(const Json&)> canonical=[&](const Json& node)->std::string {
        if(node.is_number_float()) {
            need(std::isfinite(node.get<double>()),"contract contains nonfinite number");
            std::ostringstream text;text.imbue(std::locale::classic());text<<std::scientific<<std::setprecision(16)<<node.get<double>();return text.str();
        }
        if(node.is_object()) {
            std::string data="{";bool first=true;
            for(const auto& item:node.items()){if(!first)data+=",";first=false;data+=Json(item.key()).dump(-1,' ',true)+":"+canonical(item.value());}return data+"}";
        }
        if(node.is_array()) {
            std::string data="[";bool first=true;
            for(const auto& child:node){if(!first)data+=",";first=false;data+=canonical(child);}return data+"]";
        }
        return node.dump(-1,' ',true);
    };
    auto payload=value;
    if(payload.is_object() && payload.value("schema_version",Json())=="r2r.arbitration.contract.v1") {
        need(payload.value("complete",true),"full contract required for digest verification");
        for(const auto* field:{"contract_sha256","total","next_after","complete"})payload.erase(field);
    }
    auto data=canonical(payload);
    r2r::transport::StreamSha256 hash;
    need(hash.valid(),"SHA-256 unavailable");hash.update(data.data(),data.size());return hash.finalize();
}
Json primitive_capability_contract(const Json& spec) {
    need(spec.is_object() && spec.value("spec_declared",false),"capability requires a declared primitive spec");
    auto declaration=spec;
    for(const auto* key:{"script_path","resolved","resolve_error","is_final","reference"})declaration.erase(key);
    const auto id=declaration.at("id").get<std::string>(),version=declaration.value("version",std::string());
    Json result={{"schema_version","r2r.capability.v1"},{"kind","primitive"},
        {"primitive_reference",version.empty()?id:id+"@"+version},{"resolved",!version.empty()},
        {"contract_sha256",arbitration_contract_digest(declaration)}};
    for(const auto* key:{"id","version","author","lang","summary","args","inputs","outputs","waits","emits","request_schema","result_channels",
        "config_schema","execution","dependencies","assets","resumption","scheduling","compatible","environment","supports_service","supports_arbitration","arbitration_protocol",
        "cost","resident","node_requirements","operation_protocol","arbitration","extensions","entry","stream_inputs","stream_outputs"})
        if(declaration.contains(key))result[key]=declaration[key];
    return result;
}
Json arbitration_slots_schema(const Json& slots) {
    need(slots.is_object(),"slots contract must be an object");
    Json schema={{"type","object"},{"properties",Json::object()},{"required",Json::array()},{"additionalProperties",false}};
    for(const auto& slot:slots.items()) {
        need(ident(slot.key()),"invalid slot name");
        keys(slot.value(),{"type","required","enum","description","default","schema"},"slot "+slot.key());
        need(!slot.value().contains("required") || slot.value()["required"].is_boolean(),"slot required must be boolean");
        auto property=slot.value().value("schema",Json::object());
        need(property.is_object(),"slot schema must be an object");
        for(const auto* field:{"type","enum","description","default"})if(slot.value().contains(field)) {
            need(!property.contains(field) || property[field]==slot.value()[field],"conflicting slot schema field: "+slot.key()+"."+field);
            property[field]=slot.value()[field];
        }
        if(!property.contains("type"))property["type"]="any";
        r2r::core::validate_request_schema(property,"slots."+slot.key());
        schema["properties"][slot.key()]=property;
        if(slot.value().value("required",false))schema["required"].push_back(slot.key());
    }
    r2r::core::validate_request_schema(schema,"slots");return schema;
}
namespace {
Json binding_contract(const Json& node,const Json& services,const ArbitrationLookup& lookup) {
    auto reference=primitive_binding_reference(node);
    if(reference.empty())return Json();
    if(reference.rfind("R2R.Control.",0)==0)return Json();
    auto spec=lookup(reference);need(spec.is_object(),"primitive contract unavailable: "+reference);
    if(!spec.value("spec_declared",true))return Json();
    auto binding=primitive_capability_contract(spec);
    binding["role"]=node.value("step_id",std::string("service"));
    binding["devices"]=node.value("devices",Json::array());
    if(node.contains("__contract_service"))binding["service_id"]=node["__contract_service"];
    for(const auto* field:{"requirements","target","requires"})if(node.contains(field))binding[field]=node[field];
    return binding;
}
void collect_bindings(const Json& node,const Json& services,const ArbitrationLookup& lookup,Json& out,std::set<std::string> stack={}) {
    if(node.contains("service")) {
        auto name=node["service"].get<std::string>();
        need(services.contains(name) && stack.insert(name).second,"unknown or cyclic service contract: "+name);
        auto service=services[name];service["step_id"]=node.value("step_id",name);
        if(service.contains("primitive"))service["__contract_service"]=name;
        for(const auto* field:{"devices","requirements","target","requires"})if(node.contains(field))service[field]=node[field];
        collect_bindings(service,services,lookup,out,std::move(stack));
    } else {auto binding=binding_contract(node,services,lookup);if(!binding.is_null())out.push_back(binding);}
    for(const auto& step:node.value("steps",Json::array()))collect_bindings(step,services,lookup,out,stack);
}
Json compile_contract(const Json& node,const std::string& path,const std::string& parent,const Json& source,const ArbitrationLookup& lookup,
                      const std::map<std::string,Json>& inferred_requests) {
    Json result={{"schema_version","r2r.arbitration.contract.v1"},{"task_id",source.value("id",source.value("name",std::string("task")))},
        {"scope_path",path},{"parent_scope_path",parent.empty()?Json():Json(parent)},{"intents",Json::object()}};
    for(const auto& child:node["steps"])if(child.contains("on_intent")) {
        Json bindings=Json::array();collect_bindings(child,source.value("services",Json::object()),lookup,bindings);
        const auto child_path=path+"/steps/"+child["step_id"].get<std::string>();
        auto inferred=inferred_requests.find(child_path);
        const auto slots_schema=inferred!=inferred_requests.end()?inferred->second:
            child.contains("slots")?arbitration_slots_schema(child["slots"]):Json{{"type","object"}};
        Json intent={{"title",child.value("name",child["step_id"])},{"description",child.value("description",Json(""))},
            {"scope_path",path+"/steps/"+child["step_id"].get<std::string>()},
            {"slots_schema",slots_schema},
            {"result_schema",child.contains("result_channels")?r2r::core::result_channel_schema(child["result_channels"]):Json()},
            {"transition",child.value("transition",Json::object())},{"resume",child.value("resume",Json{{"mode","after_step"}})},
            {"allow_new_instance",child.value("allow_new_instance",false)},{"bindings",bindings}};
        auto transition=intent["transition"];
        const Json defaults={{"mode","insert"},{"after_success","resume"},{"after_failure","hold"}};
        for(const auto& item:defaults.items())if(!transition.contains(item.key()))transition[item.key()]=item.value();
        intent["transition"]=transition;
        for(const auto& name:child["on_intent"])result["intents"][name.get<std::string>()]=intent;
    }
    result["contract_sha256"]=arbitration_contract_digest(result);return result;
}
}
bool has_arbitration(const Json& plan) {
    if(!plan.is_object())return false;
    if(plan.contains("arbitration") || plan.contains("arbitrators") || plan.contains("on_intent"))return true;
    if(plan.contains("steps") && plan["steps"].is_array())for(const auto& s:plan["steps"])if(has_arbitration(s))return true;
    return false;
}
Json migrate_task_graph(const Json& original) {
    need(original.is_object(),"Task must be an object");
    const auto version=original.value("graph_version",Json(1));
    need(version.is_number_integer() && (version==1 || version==2),"graph_version must be 1 or 2");
    if(version==2)return original;
    auto result=original;
    if(has_arbitration(result)) {
        std::function<void(Json&)> migrate=[&](Json& scope) {
            if(!scope.contains("steps") || !scope["steps"].is_array())return;
            Json preceding=Json::array();std::string barrier;
            for(auto& step:scope["steps"]) {
                need(step.is_object() && ident(step.value("step_id",Json())),"migration requires valid step IDs");
                if(step.contains("on_intent")) {migrate(step);continue;}
                Json dependency=step.contains("steps")?preceding:barrier.empty()?Json::array():Json::array({barrier+".__settled__"});
                if(!dependency.empty()) {
                    if(step.contains("depends_on"))step["depends_on"]={{"and",Json::array({step["depends_on"],dependency})}};
                    else step["depends_on"]=dependency;
                }
                preceding.push_back(step["step_id"].get<std::string>()+".__settled__");
                if(step.contains("steps")) {barrier=step["step_id"].get<std::string>();migrate(step);}
            }
        };
        migrate(result);
    }
    result["graph_version"]=2;return result;
}
Json arbitration_authoring_issues(const Json& plan) {
    Json issues=Json::array();
    std::function<void(const Json&,const std::string&)> scan=[&](const Json& node,const std::string& path) {
        if(!node.is_object())return;
        if(node.contains("arbitration") && node["arbitration"].is_object()) {
            const auto& binding=node["arbitration"];
            for(const auto* field:{"inputs","steps"})if(binding.contains(field))
                issues.push_back({{"severity","warning"},{"code","legacy-arbitration-preparation"},
                    {"step_id",node.value("step_id",std::string())},{"field",path+"arbitration."+field},
                    {"message","Legacy arbitration preparation remains supported; new tasks use event/context and authorized observations."},
                    {"hint","Read trigger data from event; use ordinary primitive ports for streams and observations for managed evidence. Preserve legacy preparation until its semantics have been migrated."}});
        }
        if(node.contains("arbitrators") && node["arbitrators"].is_object())for(const auto& item:node["arbitrators"].items()) {
            const auto nested=arbitration_authoring_issues(Json{{"arbitration",item.value()}});
            for(auto issue:nested) {auto field=issue["field"].get<std::string>();issue["field"]=path+"arbitrators."+item.key()+field.substr(std::string("arbitration").size());issues.push_back(std::move(issue));}
        }
        if(node.contains("steps") && node["steps"].is_array())for(size_t i=0;i<node["steps"].size();++i)
            scan(node["steps"][i],path+"steps["+std::to_string(i)+"].");
    };
    scan(plan,"");return issues;
}

Json arbitration_blueprint(const Json& original,const ArbitrationLookup& lookup) {
    auto authored=original;
    std::map<std::string,Json> inferred_requests;
    // Infer only compact service intents with no explicit parameter contract/mapping.
    // Keep the full schema: root constraints and optional fields must not be lost.
    if(authored.value("graph_version",Json(1))==2 && lookup) {
        const auto services=authored.value("services",Json::object());
        std::function<void(Json&,const std::string&)> infer=[&](Json& scope,const std::string& path) {
            if(!scope.is_object() || !scope.contains("steps") || !scope["steps"].is_array())return;
            for(auto& step:scope["steps"]) {
                if(!step.is_object() || !step.value("step_id",Json()).is_string())continue;
                const auto child_path=path+"/steps/"+step["step_id"].get<std::string>();
                if((step.contains("arbiter") || step.contains("on_intent")) && !step.contains("steps") &&
                   step.value("service",Json()).is_string() && !step.contains("slots") && !step.contains("request")) {
                    const auto id=step["service"].get<std::string>();
                    if(services.is_object() && services.contains(id) && services[id].is_object()) {
                        const auto& owner=services[id];
                        const auto spec=owner.contains("steps")?owner:
                            owner.value("primitive",Json()).is_string()?lookup(owner["primitive"].get<std::string>()):Json();
                        if(spec.is_object() && spec.contains("request_schema")) {
                            const auto& schema=spec["request_schema"];
                            r2r::core::validate_request_schema(schema);
                            need(schema.value("type",std::string())=="object","inferred service request_schema must be object");
                            inferred_requests[child_path]=schema;
                            step["request"]={{"from","context.intent.slots"}};
                        }
                    }
                }
                infer(step,child_path);
            }
        };
        infer(authored,"/task");
    }
    auto source=prepare_composition_instances(normalize_task_data(authored),lookup);
    std::set<std::string> configured_model_owners;
    std::function<void(Json&)> inline_models=[&](Json& node) {
        if(node.contains("arbitration") && node["arbitration"].contains("model")) {
            auto& binding=node["arbitration"];
            need(!(binding.contains("service") && binding.contains("primitive")),"arbitration binds exactly one primitive or service");
            Json* owner=&binding;
            std::string service;
            if(binding.contains("service")) {
                need(binding["service"].is_string(),"arbitration.service must be a string");
                service=binding["service"].get<std::string>();
                need(source.contains("services") && source["services"].is_object() && source["services"].contains(service),"arbitration.model requires a declared service");
                owner=&source["services"][service];
                need(owner->is_object() && owner->contains("primitive") && (*owner)["primitive"].is_string(),"model owner must be a primitive service");
                need(!binding.contains("params"),"arbitration.service inherits params from its service");
            } else if(!binding.contains("primitive"))binding["primitive"]="R2R.Core.ConversationalArbiter";
            const auto primitive=primitive_binding_reference(*owner);
            need(primitive.substr(0,primitive.find('@'))=="R2R.Core.ConversationalArbiter" || lookup(primitive).value("arbitration",Json::object()).value("model_config",false),"arbitration.model requires a model-backed Arbitrator");
            const auto model=binding["model"];
            keys(model,{"endpoint","model","api_key_env","timeout_ms","max_context_bytes","max_response_bytes","max_output_tokens","policy","response_mode","stream","image_root","max_image_bytes","max_image_age_ms"},"arbitration.model");
            need(model.contains("endpoint") && model["endpoint"].is_string() && model.contains("model") && model["model"].is_string(),"arbitration.model requires endpoint and model");
            need(model.dump().size()<=65536,"arbitration.model exceeds 65536 bytes");
            auto params=owner->value("params",Json::object());public_params(params);
            if(!service.empty() && configured_model_owners.count(service))
                need(params.value("model",Json())==model,"one model configuration per shared arbitrator service");
            else need(!params.contains("profile") && !params.contains("model"),"arbitration.model conflicts with params.model/profile");
            params["model"]=model;(*owner)["params"]=params;binding.erase("model");
            if(!service.empty())configured_model_owners.insert(service);
        }
        if(node.contains("arbitrators")) {
            need(node["arbitrators"].is_object(),"arbitrators must be a named object");
            for(auto& binding:node["arbitrators"]) {
                Json wrapper={{"arbitration",binding}};inline_models(wrapper);binding=wrapper["arbitration"];
            }
        }
        if(node.contains("steps"))for(auto& step:node["steps"])inline_models(step);
    };
    inline_models(source);
    bool conversational=false;
    std::function<void(const Json&)> discover=[&](const Json& node) {
        if(node.contains("arbitration")) {
            const auto& binding=node["arbitration"];
            auto reference=primitive_binding_reference(binding);
            if(reference.empty() && binding.contains("service"))reference=primitive_binding_reference(source.value("services",Json::object()).value(binding["service"].get<std::string>(),Json::object()));
            if(!reference.empty() && lookup(reference).value("arbitration_protocol",std::string())=="r2r.arbitration.v2")conversational=true;
        }
        if(node.contains("arbitrators"))for(const auto& binding:node["arbitrators"])discover(Json{{"arbitration",binding}});
        for(const auto& step:node.value("steps",Json::array()))discover(step);
    };
    discover(source);
    size_t arbitration_count=0;
    std::function<void(const Json&)> count_arbiters=[&](const Json& node) {
        if(!node.is_object())return;
        if(node.contains("arbitration"))++arbitration_count;
        if(node.contains("arbitrators"))arbitration_count+=node["arbitrators"].size();
        for(const auto& child:node.value("steps",Json::array()))count_arbiters(child);
    };
    count_arbiters(source);
    // Only one owner can infer routing without broadening a scoped allowlist.
    if(conversational && arbitration_count==1 && source.contains("arbitration") &&
       !source["arbitration"].contains("event_sources")) {
        auto events=Json::array();
        const auto sources=source.value("event_sources",Json::object());
        for(const auto& item:sources.items())
            if(item.value().value("delivery",std::string("event"))=="event")events.push_back(item.key());
        source["arbitration"]["event_sources"]=events;
    }
    if(conversational) {
        std::function<void(Json&)> pin=[&](Json& node) {
            for(const auto* field:{"action","primitive"})if(node.contains(field) && node[field].is_string()) {
                const auto reference=primitive_binding_reference(node);
                if(reference.rfind("R2R.Control.",0)==0)continue;
                const auto spec=lookup(reference);
                need(spec.is_object() && !spec.value("version",std::string()).empty(),"v2 requires a complete versioned primitive contract: "+reference);
                node[field]=spec.value("id",reference.substr(0,reference.find('@')))+"@"+spec["version"].get<std::string>();
            }
            if(node.contains("steps") && node["steps"].is_array())for(auto& step:node["steps"])pin(step);
            if(node.contains("services"))for(auto& service:node["services"])pin(service);
            if(node.contains("arbitration"))pin(node["arbitration"]);
            if(node.contains("arbitrators"))for(auto& binding:node["arbitrators"])pin(binding);
        };
        pin(source);
    }
    const auto graph_version=source.value("graph_version",Json(1));
    need(graph_version.is_number_integer() && (graph_version==1 || graph_version==2),"graph_version must be 1 or 2");
    const bool dag=graph_version==2;
    validate_task_compositions(source);
    need(source.is_object() && (source.contains("arbitration") || source.contains("arbitrators") || (dag && has_arbitration(source))),"arbitrated Task requires an arbitration binding; local-only bindings require graph_version: 2");
    need(!source.contains("operations") && !source.contains("foreach") && !source.value("reinject",false),"arbitration cannot be mixed with operations/foreach/reinject");
    if(source.contains("metadata"))need(!source["metadata"].contains("flow_lock") && !source["metadata"].contains("flow_ref"),"arbitration is not supported by Flow lock v1");
    need(source.value("input",Json::object()).is_object() && source.value("context",Json::object()).is_object(),"Task input/context must be objects");
    Json bp={{"source",source},{"services",source.value("services",Json::object())},{"owners",Json::array()},{"scopes",Json::object()},{"sources",source.value("event_sources",Json::object())}};
    need(bp["sources"].is_object() && bp["sources"].size()<=64,"event_sources must have at most 64 sources");
    bp["monitor_sources"]=Json::array();
    for(const auto& s:bp["sources"].items()) {
        need(ident(s.key()) && s.key().rfind("__",0)!=0,"invalid or reserved event source name");
        keys(s.value(),{"name","kind","binding","type","max_age_ms","schema","delivery","capacity","max_skew_ms"},"event source "+s.key());
        need(!s.value().contains("name") || s.value()["name"].is_string(),"event source name must be a string");
        auto kind=s.value().value("kind","");
        need(kind=="event" || kind=="signal" || kind=="pubsub" || kind=="stream","event source kind must be event/signal/pubsub/stream");
        need(s.value().contains("binding") && s.value()["binding"].is_string() && !s.value()["binding"].get<std::string>().empty(),"event source binding must be nonempty");
        need(!s.value().contains("type") || s.value()["type"].is_string(),"event type must be a string");
        if(kind=="pubsub" || kind=="stream")need(s.value()["binding"].get<std::string>().find('*')==std::string::npos,"event topic must be exact; expand {session} in the deployment adapter");
        integer(s.value().value("max_age_ms",Json(60000)),1,3600000,"event max_age_ms");
    }
    auto services=source.value("services",Json::object());
    need(services.is_object() && services.size()<=32,"services must be an object with at most 32 owners");
    std::map<std::string,size_t> owners;
    auto add_owner=[&](const std::string& id,const Json& value,bool arbitration) {
        auto owner=task_service_owner(id,value);
        need(ident(id) && value.contains("primitive") && value["primitive"].is_string(),"invalid service binding "+id);
        need(!value.contains("name") || value["name"].is_string(),"service name must be a string");
        auto params=value.value("params",Json::object());public_params(params);
        owner["action"]=primitive_binding_reference(value);
        auto spec=lookup(owner["action"]);
        need(spec.is_object(),"primitive not found: "+owner["action"].get<std::string>());
        need(spec.value("lang","")=="python" || spec.value("lang","")=="cpp","unsupported arbitration primitive language");
        // Offline Python stubs defer interface checks until contracts are loaded.
        if(spec.value("spec_declared",true)) {
            if(arbitration)need(spec.value("supports_arbitration",false) && (spec.value("arbitration_protocol","")=="r2r.arbitration.v1" || spec.value("arbitration_protocol","")=="r2r.arbitration.v2"),"primitive must implement arbitrate(event, context)");
            if(!arbitration)need(spec.value("supports_service",false) || spec.value("supports_arbitration",false) || (owner["params"].value("__replica_enabled",false) && spec.value("scheduling",Json::object()).value("stream",Json::object()).contains("processing")),"service must implement serve() or arbitrate()");
        }

        if(owner["params"].value("__replica_enabled",false))params["__replica_enabled"]=true;
        params["channel"]="task_services";
        params["__requires_serve"]=spec.value("supports_service",false);
        params["__arbitration_only"]=!spec.value("supports_service",false);
        params["__requires_arbitrate"]=arbitration;
        if(spec.value("supports_arbitration",false))params["__arbitration_protocol"]=spec.value("arbitration_protocol",std::string("r2r.arbitration.v1"));
        owner["params"]=params;owners[id]=bp["owners"].size();bp["owners"].push_back(owner);
    };
    for(const auto& s:services.items()) {if(s.value().contains("steps"))continue;need(s.key().rfind("__",0)!=0,"service_id prefix __ is reserved");add_owner(s.key(),s.value(),false);}
    auto limits=source.value("arbitration_limits",Json::object());
    keys(limits,{"pending_events","queued_activities","paused_depth","total_activations","stop_timeout_ms","session_timeout_ms"},"arbitration_limits");
    const Json defaults={{"pending_events",64},{"queued_activities",16},{"paused_depth",8},{"total_activations",4096},{"stop_timeout_ms",5000},{"session_timeout_ms",3600000}};
    for(const auto& item:defaults.items()) {
        auto v=limits.value(item.key(),item.value());integer(v,1,item.key().find("ms")!=std::string::npos?86400000:65536,"arbitration_limits."+item.key());limits[item.key()]=v;
    }
    bp["limits"]=limits;
    for(auto& owner:bp["owners"])owner["params"]["__arbitration_history_limit"]=limits["total_activations"];
    size_t next=0;
    std::function<Json(Json,const std::string&,int,const std::string&,const std::string&)> group=[&](Json node,const std::string& parent,int depth,const std::string& path,const std::string& parent_path)->Json {
        need(depth<=16,"arbitration groups exceed depth 16");
        need(node.contains("steps") && node["steps"].is_array(),"group requires steps array");
        const bool root=parent.empty();
        const auto key=root?std::string("task"):"scope_"+std::to_string(++next);
        if(!root) {
            need(ident(node.value("step_id",Json())),"group needs a safe step_id (1..80 ASCII characters)");
            keys(node,{"step_id","name","description","steps","on_intent","arbiter","arbitration","arbitrators","transition","resume","context","repeat","entry","allow_new_instance","slots","depends_on","waits","result","branches","request_schema","result_channels"},"Intent group");
            r2r::core::validate_flow_contract(node);
            if(node.contains("request_schema"))node["context"]=r2r::core::normalize_request_value(node.value("context",Json::object()),node["request_schema"],"context",true);
            need(!node.contains("name") || node["name"].is_string(),"group name must be a string");
            need(!node.contains("result") || node["result"].is_object(),"group result must be a named mapping");
            if(node.contains("on_intent")) {
                need(!node.contains("depends_on") && !node.contains("waits"),"Intent entries activate through arbitration, not sibling dependencies");
                need(node["on_intent"].is_array() && !node["on_intent"].empty(),"on_intent must be a nonempty array");
                for(const auto& v:node["on_intent"])need(ident(v),"invalid Intent name");
            }
            auto trans=node.value("transition",Json::object());keys(trans,{"mode","after_success","after_failure"},"transition");
            need(std::set<std::string>{"insert","replace","enqueue"}.count(trans.value("mode","insert")),"invalid transition.mode");
            need(std::set<std::string>{"resume","wait"}.count(trans.value("after_success","resume")),"invalid transition.after_success");
            need(trans.value("after_failure","hold")=="hold","after_failure currently requires hold");
            auto resume=node.value("resume",Json::object());keys(resume,{"mode"},"resume");
            need(std::set<std::string>{"after_step","checkpoint","restart_step"}.count(resume.value("mode","after_step")),"invalid resume.mode");
            need(!node.contains("allow_new_instance") || node["allow_new_instance"].is_boolean(),"allow_new_instance must be boolean");
        }
        need(node.value("context",Json::object()).is_object(),"group context must be an object");
        if(node.contains("repeat")) {
            auto rep=node["repeat"];keys(rep,{"until","wait_for","max_iterations","timeout_ms"},"repeat");
            need(rep.contains("until") && rep.contains("wait_for") && rep["wait_for"].is_string() && bp["sources"].contains(rep["wait_for"].get<std::string>()),"conditional repeat needs until and a declared wait_for event source");
            need(rep["until"].is_object() && rep["until"].contains("from"),"repeat.until uses a result/context binding returning boolean");
            integer(rep.value("max_iterations",Json(100)),1,10000,"repeat.max_iterations");integer(rep.value("timeout_ms",Json(300000)),1,86400000,"repeat.timeout_ms");
        }
        need(!node.contains("description") || (node["description"].is_string() && r2r::core::contract_string_length(node["description"].get<std::string>())<=2048),"group description must be a string with at most 2048 characters");
        if(node.contains("slots"))arbitration_slots_schema(node["slots"]);
        Json scope={{"key",key},{"parent",parent},{"groups",Json::object()},{"body",Json::array()},{"definition",node.value("step_id",std::string("task"))}};
        if(node.contains("slots"))scope["slots_schema"]=arbitration_slots_schema(node["slots"]);
        if(auto inferred=inferred_requests.find(path);inferred!=inferred_requests.end())scope["slots_schema"]=inferred->second;
        for(const auto* option:{"transition","resume","context","repeat","slots","allow_new_instance","entry","result","request_schema","result_channels"})if(node.contains(option))scope[option]=node[option];
        auto bind_arbitrator=[&](const Json& binding,const std::string& binding_key) {
            auto scope=Json::object();
            const auto& key=binding_key;need(!binding.contains("name") || binding["name"].is_string(),"arbitration name must be a string");keys(binding,{"name","primitive","service","params","event_sources","timeout_ms","on_error","steps","inputs","interaction","observations","max_observations","monitor","priority","requires"},"arbitration");
            need(binding.contains("primitive")!=binding.contains("service"),"arbitration binds exactly one primitive or service");
            need(!binding.contains("requires") || binding.contains("primitive"),"arbitration.service inherits requires from its service");
            std::string owner;
            if(binding.contains("primitive")) {
                owner="__arb_"+key;Json cfg={{"primitive",binding["primitive"]},{"params",binding.value("params",Json::object())}};
                if(binding.contains("requires"))cfg["requires"]=binding["requires"];
                add_owner(owner,cfg,true);
            } else {
                need(binding["service"].is_string() && owners.count(binding["service"].get<std::string>()) && !binding.contains("params"),"arbitration.service references an owner and inherits its params");
                owner=binding["service"];auto& existing=bp["owners"][owners.at(owner)];
                auto spec=lookup(existing["action"]);
                if(spec.value("spec_declared",true))need(spec.value("supports_arbitration",false),"arbitration service does not implement arbitrate()");
                existing["params"]["__requires_arbitrate"]=true;
            }
            auto events=binding.value("event_sources",Json::array());need(events.is_array(),"arbitration.event_sources must be an array");
            for(const auto& v:events)need(v.is_string() && bp["sources"].contains(v.get<std::string>()),"arbitration refers to unknown event source");
            integer(binding.value("timeout_ms",Json(5000)),1,3600000,"arbitration.timeout_ms");
            need(binding.value("on_error","hold")=="hold" || binding.value("on_error","hold")=="fail_scope","invalid arbitration.on_error");
            if(binding.contains("steps"))need(binding["steps"].is_array() && !binding["steps"].empty(),"arbitration steps must be nonempty");
            if(binding.contains("inputs"))need(binding["inputs"].is_object(),"arbitration inputs must be object");
            if(binding.contains("interaction")) {
                keys(binding["interaction"],{"service","timeout_ms"},"arbitration.interaction");
                const auto& output=binding["interaction"];
                need(output.contains("service") && output["service"].is_string() && services.contains(output["service"].get<std::string>()) && !services[output["service"].get<std::string>()].contains("steps"),"interaction requires a resident output service");
                need(output["service"]!=owner,"arbitrator cannot also be its output service");
                integer(output.value("timeout_ms",Json(5000)),1,60000,"interaction.timeout_ms");
            }
            if(binding.contains("observations")) {
                const auto& observations=binding["observations"];
                need(observations.is_object() && observations.size()<=16,"observations must be an object with at most 16 entries");
                integer(binding.value("max_observations",Json(3)),1,8,"arbitration.max_observations");
                for(const auto& entry:observations.items()) {
                    need(ident(entry.key()),"invalid observation name");
                    keys(entry.value(),{"service","request","description","max_age_ms"},"observation");
                    const auto& item=entry.value();
                    need(item.contains("service") && item["service"].is_string(),"observation requires service");
                    auto service=item["service"].get<std::string>();
                    need(owners.count(service) && service!=owner,"observation requires a separate resident service");
                    need(item.value("request",Json::object()).is_object(),"observation request must be object");
                    need(!item.contains("description") || (item["description"].is_string() && item["description"].get<std::string>().size()<=4096),"invalid observation description");
                    integer(item.value("max_age_ms",Json(5000)),1,60000,"observation.max_age_ms");
                }
            }
            Json effective_binding=binding;
            if(binding.contains("monitor")) {
                auto monitor=binding["monitor"];
                keys(monitor,{"inputs","conditions","interval_ms","timeout_ms","stable_ms","release_ms","cooldown_ms","emit_departure","model"},"arbitration.monitor");
                const auto spec=lookup(bp["owners"][owners.at(owner)]["action"]);
                need(spec.value("lang","")=="python" && spec.value("arbitration",Json::object()).value("monitor_protocol","")=="r2r.arbitration.monitor.v1",
                     "arbitration.monitor requires a Python v2 monitor(sample, context) implementation");
                need(!bp["owners"][owners.at(owner)]["params"].contains("__arbitration_monitor"),"one monitor binding per resident arbitrator");
                need(monitor.contains("inputs") && monitor["inputs"].is_object() && !monitor["inputs"].empty() && monitor["inputs"].size()<=8,"monitor.inputs requires 1..8 sources");
                need(monitor.contains("conditions") && monitor["conditions"].is_object() && !monitor["conditions"].empty() && monitor["conditions"].size()<=16,"monitor.conditions requires 1..16 named conditions");
                int max_age=1;
                std::set<std::string> monitor_topics;
                for(const auto& input:monitor["inputs"].items()) {
                    need(ident(input.key()),"invalid monitor input name");
                    keys(input.value(),{"topic","type","max_age_ms","max_bytes"},"monitor input");
                    need(input.value().contains("topic") && input.value()["topic"].is_string() && !input.value()["topic"].get<std::string>().empty() && input.value()["topic"].get<std::string>().find('*')==std::string::npos,"monitor requires an exact topic");
                    need(monitor_topics.insert(input.value()["topic"].get<std::string>()).second,"monitor input topics must be distinct");
                    need(input.value().contains("type") && input.value()["type"].is_string() && !input.value()["type"].get<std::string>().empty(),"monitor requires a message type");
                    auto age=input.value().value("max_age_ms",Json(2000));integer(age,1,60000,"monitor input max_age_ms");max_age=std::max(max_age,age.get<int>());
                    integer(input.value().value("max_bytes",Json(1048576)),1,8388608,"monitor input max_bytes");
                }
                for(const auto& condition:monitor["conditions"].items())need(ident(condition.key()) && condition.value().is_string() && !condition.value().get<std::string>().empty() && condition.value().get<std::string>().size()<=2048,"invalid monitor condition");
                const Json monitor_defaults={{"interval_ms",200},{"timeout_ms",1000},{"stable_ms",500},{"release_ms",1500},{"cooldown_ms",30000}};
                for(const auto& item:monitor_defaults.items())
                    integer(monitor.value(item.key(),item.value()),item.key()=="interval_ms" || item.key()=="timeout_ms"?1:0,item.key()=="cooldown_ms"?3600000:60000,"monitor."+item.key());
                need(!monitor.contains("emit_departure") || monitor["emit_departure"].is_boolean(),"monitor.emit_departure must be boolean");
                if(monitor.contains("model")) {
                    keys(monitor["model"],{"endpoint","model","api_key_env","timeout_ms","max_context_bytes","max_response_bytes","max_output_tokens","policy","response_mode","stream","image_root","max_image_bytes","max_image_age_ms"},"monitor.model");
                    need(monitor["model"].contains("endpoint") && monitor["model"].contains("model") && monitor["model"].dump().size()<=65536,"monitor.model requires endpoint and model");
                }
                const auto source_name="monitor_"+key;
                need(bp["sources"].size()<64,"monitor source exceeds Task event source capacity");
                need(!bp["sources"].contains(source_name),"monitor source name conflicts with an external event source");
                bp["sources"][source_name]={{"kind","event"},{"binding",source_name},{"max_age_ms",max_age}};
                bp["monitor_sources"].push_back(source_name);
                monitor["source"]=source_name;
                bp["owners"][owners.at(owner)]["params"]["__arbitration_monitor"]=monitor;
                auto sources=effective_binding.value("event_sources",Json::array());sources.push_back(source_name);effective_binding["event_sources"]=sources;
            }
            scope["priority"]=binding.value("priority",0);
            scope["arbitration"]=effective_binding;scope["owner"]=owner;
            scope["protocol"]=bp["owners"][owners.at(owner)]["params"].value("__arbitration_protocol",std::string("r2r.arbitration.v1"));
            need(scope["protocol"]=="r2r.arbitration.v1" || scope["protocol"]=="r2r.arbitration.v2","unsupported arbitration protocol");
            need(!binding.contains("monitor") || scope["protocol"]=="r2r.arbitration.v2","monitor requires v2 arbitration");
            need(!binding.contains("observations") || scope["protocol"]=="r2r.arbitration.v2","observations require v2 arbitration");
            need(!binding.contains("interaction") || scope["protocol"]=="r2r.arbitration.v2","interaction binding requires v2 arbitration");
            return scope;
        };
        need(!(node.contains("arbitration") && node.contains("arbitrators")),"choose arbitration or named arbitrators, not both");
        Json endpoints=Json::object();
        if(node.contains("arbitration")) {
            need(!node["arbitration"].contains("priority"),"priority is only valid for named arbitrators");
            scope.update(bind_arbitrator(node["arbitration"],key));
        }
        if(node.contains("arbitrators")) {
            need(dag,"named arbitrators require graph_version: 2");
            const auto& bindings=node["arbitrators"];
            need(bindings.is_object() && !bindings.empty() && bindings.size()<=16,"arbitrators must contain 1..16 named bindings");
            std::map<std::string,std::set<int>> priorities;
            for(const auto& item:bindings.items()) {
                need(ident(item.key()) && item.key().rfind("__",0)!=0,"invalid arbiter name");
                integer(item.value().value("priority",Json(0)),-1000,1000,"arbiter priority");
                const auto endpoint_key=key+"_arb_"+std::to_string(endpoints.size());
                auto endpoint=bind_arbitrator(item.value(),endpoint_key);
                const auto spec=lookup(bp["owners"][owners.at(endpoint["owner"].get<std::string>())]["action"]);
                if(spec.value("spec_declared",true))need(endpoint["protocol"]=="r2r.arbitration.v2","named arbitrators require v2 primitives");
                endpoint["execution_scope"]=key;endpoint["arbiter"]=item.key();
                for(const auto& event:endpoint["arbitration"].value("event_sources",Json::array()))
                    need(priorities[event.get<std::string>()].insert(endpoint["priority"].get<int>()).second,
                         "arbiters sharing an event source require distinct priority values");
                endpoints[item.key()]={{"key",endpoint_key},{"scope",endpoint}};
                scope["arbiters"][item.key()]=endpoint_key;
            }
        }
        std::set<std::string> ids;
        for(auto child:node["steps"]) {
            need(child.is_object() && ident(child.value("step_id",Json())) && child["step_id"].get<std::string>().rfind("__",0)!=0 && ids.insert(child["step_id"].get<std::string>()).second,"duplicate/invalid step_id in group "+key);
            need(!owners.count(child["step_id"].get<std::string>()),"step_id conflicts with service owner");
            if(child.contains("arbiter"))need(child.contains("on_intent") && node.contains("arbitrators"),"arbiter is only valid on an Intent of a named-arbitrator scope");
            if(child.contains("on_intent") && node.contains("arbitrators"))
                need(child.contains("arbiter") && child["arbiter"].is_string() && endpoints.contains(child["arbiter"].get<std::string>()),"each Intent must select a declared arbiter");
            if(child.contains("steps")) {
                auto nested=group(child,key,depth+1,path+"/steps/"+child["step_id"].get<std::string>(),path);auto nested_key=nested["key"].get<std::string>();
                if(child.contains("on_intent"))for(const auto& intent:child["on_intent"]) {
                    need(!scope["groups"].contains(intent.get<std::string>()),"Intent has multiple entries in one scope");scope["groups"][intent.get<std::string>()]=nested_key;
                } else {
                    Json proxy={{"step_id",child["step_id"]},{"__group",nested_key}};
                    for(const auto* field:{"depends_on","waits","branches"})if(child.contains(field))proxy[field]=child[field];
                    const auto& contract=nested;
                    if(dag && contract.contains("context"))proxy["params"]["__projection"]=contract["context"];
                    if(contract.contains("request_schema"))proxy["params"]["__projection_schema"]=contract["request_schema"];
                    proxy["params"]["__flow_interface"]={{"kind","group"},{"name",child.value("name",child["step_id"].get<std::string>())},{"request_schema",child.value("request_schema",Json())},{"result_channels",child.contains("result_channels")?r2r::core::result_channel_schema(child["result_channels"]):Json()}};
                    scope["body"].push_back(proxy);
                }
            } else {
                need(!child.contains("on_intent") && !child.contains("arbitration"),"Intent/arbitration belongs on a group");
                need(!child.value("background",false),"put continuous inputs in services or deployment event adapters; activity steps must be finite");
                need(!child.contains("loop") && !child.contains("retry") && !child.contains("operations") && !child.contains("foreach"),"use bounded group repeat rather than legacy loop/retry in arbitration");
                auto mode=node.value("resume",Json::object()).value("mode","after_step");
                if(mode!="after_step") {
                    need(!child.contains("service") || !services.contains(child["service"].get<std::string>()) || !services[child["service"].get<std::string>()].contains("steps"),"composite calls currently require after_step recovery");
                    Json spec;
                    if(child.contains("service")) {
                        need(child["service"].is_string() && owners.count(child["service"].get<std::string>()),"unknown service in resumable group");
                        spec=lookup(bp["owners"][owners.at(child["service"])]["action"]);
                    } else {
                        need(child.contains("action") && child["action"].is_string(),"resumable step needs action or service");spec=lookup(child["action"]);
                    }
                    auto contract=spec.value("resumption",Json());
                    need(contract.is_object(),"resumable primitive must declare spec.resumption");
                    if(mode=="checkpoint")need(contract.contains("checkpoint_version") && contract["checkpoint_version"].is_string(),"checkpoint mode requires spec.resumption.checkpoint_version");
                    if(mode=="restart_step")need(contract.value("restartable",false) && !child.contains("devices"),"restart_step requires an explicit restartable contract and cannot replay device commands");
                }
                if(child.contains("params"))public_params(child["params"]);
                auto leaf=lower_composite_call(child,services);
                if(dag && leaf.value("action",std::string())=="R2R.Control.CompositeCall")leaf["params"]["__graph_version"]=2;
                scope["body"].push_back(leaf);
            }
        }
        if(scope.contains("entry"))need(scope["entry"].is_string() && scope["groups"].contains(scope["entry"].get<std::string>()),"entry must name an Intent in the scope");
        bp["contracts"][key]=compile_contract(node,path,parent_path,source,lookup,inferred_requests);
        for(auto& item:endpoints.items()) {
            auto endpoint=item.value()["scope"];
            const auto endpoint_key=item.value()["key"].get<std::string>();
            endpoint["key"]=endpoint_key;endpoint["parent"]=parent;endpoint["body"]=Json::array();endpoint["groups"]=Json::object();
            auto contract=bp["contracts"][key];contract["scope_path"]=path+"/arbitrators/"+item.key();
            contract["parent_scope_path"]=path;contract["arbiter"]=item.key();contract["intents"]=Json::object();
            for(const auto& child:node["steps"])if(child.contains("on_intent") && child.value("arbiter",std::string())==item.key())
                for(const auto& intent:child["on_intent"]) {
                    const auto name=intent.get<std::string>();endpoint["groups"][name]=scope["groups"][name];
                    contract["intents"][name]=bp["contracts"][key]["intents"][name];
                }
            contract.erase("contract_sha256");contract["contract_sha256"]=arbitration_contract_digest(contract);
            bp["contracts"][endpoint_key]=contract;bp["scopes"][endpoint_key]=endpoint;
        }
        if(!endpoints.empty()) {
            bp["contracts"][key]["arbitrators"]=Json::object();
            for(const auto& item:endpoints.items())bp["contracts"][key]["arbitrators"][item.key()]=path+"/arbitrators/"+item.key();
            bp["contracts"][key].erase("contract_sha256");bp["contracts"][key]["contract_sha256"]=arbitration_contract_digest(bp["contracts"][key]);
        }
        bp["scopes"][key]=scope;return scope;
    };
    group(source,"",0,"/task","");
    if(source.contains("finish_when")) {
        keys(source["finish_when"],{"intent"},"finish_when");
        need(source["finish_when"].contains("intent") && source["finish_when"]["intent"].is_string() && bp["scopes"]["task"]["groups"].contains(source["finish_when"]["intent"].get<std::string>()),"finish_when needs an Intent declared in the root scope");
    }
    for(auto& owner:bp["owners"])owner["params"]["__arbitration_history_limit"]=limits["total_activations"];
    need(bp["owners"].size()<=32,"at most 32 resident owners including arbiters");
    need(bp["scopes"].size()<=128,"at most 128 group definitions");
    return bp;
}
Json arbitration_validation_plan(const Json& bp) {
    Json result=bp["source"];for(const auto* key:{"arbitration","arbitrators","event_sources","arbitration_limits","finish_when","services","entry"})result.erase(key);
    result["steps"]=bp["owners"];
    for(const auto& scope:bp["scopes"].items()) {
        std::map<std::string,std::string> names;
        for(const auto& step:scope.value()["body"])names[step["step_id"]]="v_"+scope.key()+"_"+step["step_id"].get<std::string>();
        for(auto step:scope.value()["body"]) {
            if(step.contains("__group")) {step.erase("__group");step["action"]="R2R.Control.Barrier";if(!step.contains("params"))step["params"]=Json::object();}
            step["step_id"]=names.at(step["step_id"]);rebind(step,names);
            for(const auto* key:{"depends_on","waits","emits","signals"})if(step.contains(key))logic(step[key],names);
            result["steps"].push_back(step);
        }
    }
    for(const auto& scope:bp["scopes"].items())if(scope.value().contains("result")) {
        std::map<std::string,std::string> names;
        for(const auto& step:scope.value()["body"])names[step["step_id"]]="v_"+scope.key()+"_"+step["step_id"].get<std::string>();
        auto projection=scope.value()["result"];rebind(projection,names);
        result["steps"].push_back({{"step_id","v_"+scope.key()+"___result"},{"action","R2R.Control.Barrier"},{"params",{{"__projection",projection},{"__dynamic_task",true}}}});
    }
    if(result["steps"].empty())result["steps"].push_back({{"step_id","__arb_validation"},{"action","R2R.Control.Barrier"},{"params",Json::object()}});
    return result;
}
void validate_arbitration_decision(const Json& d) {
    need(d.is_object() && d.contains("kind") && d["kind"].is_string(),"arbitration decision must have kind");
    auto kind=d["kind"].get<std::string>();
    if(kind=="intent") {keys(d,{"kind","intent","slots","new_instance"},"decision");need(ident(d.value("intent",Json())),"invalid decision Intent");}
    else if(kind=="update") {keys(d,{"kind","target","slots"},"decision");need(d.contains("slots"),"update requires slots");}
    else if(kind=="cancel")keys(d,{"kind","target","reason"},"decision");
    else if(kind=="unhandled")keys(d,{"kind","reason"},"decision");
    else throw std::invalid_argument("unknown arbitration decision kind");
    need(!d.contains("slots") || d["slots"].is_object(),"decision slots must be object");
    need(!d.contains("target") || ident(d["target"]),"decision target must be an activity instance");
    need(!d.contains("new_instance") || d["new_instance"].is_boolean(),"new_instance must be boolean");
    need(!d.contains("reason") || d["reason"].is_string(),"reason must be string");
}
}
