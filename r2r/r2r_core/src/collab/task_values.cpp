#include <r2r/collab/task_control.hpp>
#include <r2r/core/request_contract.hpp>
#include <r2r/collab/device_authority.hpp>
#include <regex>
#include <algorithm>
#include <stdexcept>

namespace r2r::collab {
using Json = nlohmann::json;
namespace {
void check(bool value, const std::string& why) { if (!value) throw std::invalid_argument(why); }
bool identifier(const std::string& s) {
    static const std::regex id("[A-Za-z0-9_-]{1,128}");
    return std::regex_match(s, id);
}
std::vector<std::string> path_parts(const std::string& path) {
    std::vector<std::string> parts;
    size_t start=0;
    for (;;) {
        auto end=path.find('.',start);
        auto part=path.substr(start,end==std::string::npos?end:end-start);
        check(!part.empty(), "empty component in reference: "+path);
        parts.push_back(part);
        if(end==std::string::npos) return parts;
        start=end+1;
    }
}
const Json* lookup(const Json& root, const std::vector<std::string>& parts) {
    const Json* current=&root;
    for(const auto& part:parts) {
        if(current->is_object() && current->contains(part)) current=&current->at(part);
        else if(current->is_array() && !part.empty() && part.find_first_not_of("0123456789")==std::string::npos) {
            try { auto i=std::stoull(part); if(i>=current->size()) return nullptr; current=&current->at(i); }
            catch(const std::exception&) {return nullptr;}
        } else return nullptr;
    }
    return current;
}
bool matches(const Json& value, const std::string& type) {
    return type=="any" || (type=="string" && value.is_string()) ||
        (type=="boolean" && value.is_boolean()) || (type=="integer" && value.is_number_integer()) ||
        (type=="number" && value.is_number()) || (type=="object" && value.is_object()) ||
        (type=="array" && value.is_array()) || (type=="null" && value.is_null());
}
std::string canonical_path(std::string path) {
    if(path.rfind("data_sources.",0)==0) {
        const auto dot=path.find('.',13);
        const auto id=path.substr(13,dot==std::string::npos?dot:dot-13);
        check(!id.empty(),"data_sources reference requires a source name");
        return "sources."+id+".data"+(dot==std::string::npos?"":path.substr(dot));
    }
    return path;
}
std::optional<std::string> expression_path(const Json& value) {
    if(!value.is_string())return std::nullopt;
    const auto& text=value.get_ref<const std::string&>();
    if(text.rfind("${",0)!=0)return std::nullopt;
    check(text.size()>3 && text.back()=='}',"reference must be a complete ${path} expression");
    auto path=text.substr(2,text.size()-3);
    check(path.find_first_of("{} \t\r\n")==std::string::npos,"reference must contain one dotted path");
    return canonical_path(path);
}
const char* binding_key(const Json& value) {
    if (!value.is_object()) return nullptr;
    const bool has_ref=value.contains("$ref"), has_from=value.contains("from");
    check(!(has_ref && has_from), "binding cannot contain both $ref and from");
    if(has_ref) return "$ref";
    if(has_from) return "from";
    return nullptr;
}
void references(const Json& value, std::set<std::string>& refs, int depth=0) {
    check(depth<64,"task binding exceeds 64 nesting levels");
    if(const auto path=expression_path(value)) { references(Json{{"from",*path}},refs,depth);return; }
    if(const auto* key=binding_key(value)) {
        check(value[key].is_string(),std::string(key)+" must be a dotted string");
        for(const auto& item:value.items()) check(item.key()==key || item.key()=="default" || item.key()=="type", "unknown binding option: "+item.key());
        auto parts=path_parts(canonical_path(value[key].get<std::string>()));
        check(parts[0]=="input" || parts[0]=="context" || parts[0]=="activation" || parts[0]=="invocation" || parts[0]=="steps" || parts[0]=="request" || parts[0]=="event" || parts[0]=="sources", "reference must start with input/context/activation/invocation/steps/request/event/sources");
        if(parts[0]=="steps") check(parts.size()>=3 && parts[2]=="result", "step binding must reference steps.<step_id>.result");
        if(value.contains("type")) {
            check(value["type"].is_string(),"binding type must be a string");
            static const std::set<std::string> types={"any","string","boolean","integer","number","object","array","null"};
            check(types.count(value["type"].get<std::string>()),"unsupported binding type");
            if(value.contains("default")) check(matches(value["default"],value["type"]),"binding default does not match type");
        }
        refs.insert(canonical_path(value[key].get<std::string>()));
        return;
    }
    if(value.is_structured()) for(const auto& child:value) references(child,refs,depth+1);
}
void add_dependency(Json& step, const Json& dep) {
    if(!step.contains("depends_on")) step["depends_on"]=dep;
    else {
        const auto old=step["depends_on"];
        if(old==dep) return;
        Json parts=old.is_object() && old.contains("and") ? old["and"] : old.is_array()?old:Json::array({old});
        if(std::find(parts.begin(),parts.end(),dep)==parts.end()) parts.push_back(dep);
        step["depends_on"]={{"and",parts}};
    }
}
std::string rename_ref(const std::string& ref, const std::map<std::string,std::string>& names) {
    if(names.count(ref)) return names.at(ref);
    auto dot=ref.find('.');
    if(dot!=std::string::npos && names.count(ref.substr(0,dot))) return names.at(ref.substr(0,dot))+ref.substr(dot);
    return ref;
}
void rename_logic(Json& value, const std::map<std::string,std::string>& names) {
    if(value.is_string()) value=rename_ref(value.get<std::string>(),names);
    else if(value.is_structured()) for(auto& child:value) rename_logic(child,names);
}
void rename_bindings(Json& value, const std::map<std::string,std::string>& names) {
    if(const auto* key=binding_key(value); key && value[key].is_string()) {
        auto ref=value[key].get<std::string>();
        if(ref.rfind("steps.",0)==0) value[key]="steps."+rename_ref(ref.substr(6),names);
    } else if(value.is_structured()) for(auto& child:value) rename_bindings(child,names);
}
void dependencies(const Json& expr, const std::set<std::string>& ids, const std::map<std::string,std::string>& aliases, std::set<std::string>& out) {
    if(expr.is_string()) {
        const auto ref=expr.get<std::string>();
        if(ids.count(ref)) out.insert(ref);
        else if(aliases.count(ref)) out.insert(aliases.at(ref));
        else {auto dot=ref.find('.');if(dot!=std::string::npos && ids.count(ref.substr(0,dot)))out.insert(ref.substr(0,dot));}
    } else if(expr.is_structured()) for(const auto& child:expr) dependencies(child,ids,aliases,out);
}
}
int task_truth(const Json& rule, const std::function<int(const std::string&)>& value) {
    if(rule.is_string()) return value(rule.get<std::string>());
    if(rule.is_boolean()) return rule.get<bool>()?1:0;
    if(rule.is_array()) {
        bool unknown=false;
        for(const auto& child:rule) {auto v=task_truth(child,value);if(v==0)return 0;unknown|=v<0;}
        return unknown?-1:1;
    }
    if(!rule.is_object() || rule.size()!=1) return -1;
    auto op=rule.begin().key();const auto& children=rule.begin().value();
    if(op=="not") {auto v=task_truth(children,value);return v<0?-1:!v;}
    if((op!="and" && op!="or") || !children.is_array() || children.empty()) return -1;
    bool unknown=false;
    for(const auto& child:children) {
        auto v=task_truth(child,value);
        if(op=="and" && v==0)return 0;
        if(op=="or" && v==1)return 1;
        unknown|=v<0;
    }
    return unknown?-1:op=="and"?1:0;
}
std::set<std::string> task_result_dependencies(const Json& params) {
    std::set<std::string> refs, steps;
    for (const auto& item : params.items())
        if (item.key().rfind("__", 0) != 0) references(item.value(), refs);
    if (params.contains("__projection")) references(params.at("__projection"), refs);
    if (params.value("__resolve_context", false)) references(params.at("__task_context"), refs);
    for (const auto& ref : refs) {
        const auto parts = path_parts(ref);
        if (parts[0] == "steps") steps.insert(parts[1]);
    }
    return steps;
}
Json normalize_task_bindings(Json value) {
    std::function<void(Json&,int)> normalize=[&](Json& node,int depth) {
        check(depth<64,"task binding exceeds 64 nesting levels");
        if(const auto path=expression_path(node)) {node=Json{{"from",*path}};return;}
        if(const auto* key=binding_key(node)) {
            if(node[key].is_string())node[key]=canonical_path(node[key].get<std::string>());
            return;
        }
        if(node.is_structured())for(auto& child:node)normalize(child,depth+1);
    };
    normalize(value,0);
    return value;
}
Json bind_task_value(const Json& value, const Json& roots) {
    std::set<std::string> ignored; references(value,ignored);
    std::function<Json(const Json&)> resolve=[&](const Json& v)->Json {
        if(const auto path=expression_path(v))return resolve(Json{{"from",*path}});
        if(v.is_string() && v.get_ref<const std::string&>().rfind("$${",0)==0)
            return v.get<std::string>().substr(1);
        if(const auto* key=binding_key(v)) {
            const auto path=canonical_path(v[key].get<std::string>());
            const auto* found=lookup(roots,path_parts(path));
            check(found || v.contains("default"),"binding value is missing: "+path);
            Json result=found?*found:v["default"];
            if(v.contains("type")) check(matches(result,v["type"]),"binding type mismatch: "+path);
            return result;
        }
        Json result=v;
        if(v.is_object()) for(const auto& item:v.items()) result[item.key()]=resolve(item.value());
        else if(v.is_array()) for(size_t i=0;i<v.size();++i) result[i]=resolve(v[i]);
        return result;
    };
    return resolve(value);
}
std::string selected_task_branch(const Json& contract, const Json& result) {
    const auto* field=lookup(result,path_parts(contract.at("field").get<std::string>()));
    check(field,"branch result field is missing");
    for(const auto& item:contract.at("cases").items()) if(item.value()==*field) return item.key();
    throw std::invalid_argument("branch result does not match any declared case");
}
Json expand_dynamic_task(const Json& original) {
    if(original.is_object()) {
        const auto version=original.value("graph_version",Json(1));
        check(version.is_number_integer() && (version==1 || version==2),"graph_version must be 1 or 2");
    }
    if(!original.is_object() || !original.contains("steps") || !original["steps"].is_array())return original;
    std::function<bool(const Json&,int)> has_binding=[&](const Json& value,int depth) {
        check(depth<64,"task binding exceeds 64 nesting levels");
        if(binding_key(value) || expression_path(value) || (value.is_string() && value.get_ref<const std::string&>().rfind("$${",0)==0))return true;
        if(value.is_structured())for(const auto& child:value)if(has_binding(child,depth+1))return true;
        return false;
    };
    bool needed=false;
    for(const auto& step:original["steps"])if(step.is_object()) {
        check(!step.contains("stop_confirmation"),"stop_confirmation belongs to a member of an interruptible phase");
        needed|=step.contains("steps") || step.contains("branches") || step.contains("devices");
        if(step.contains("params"))needed|=step["params"].is_object() && (step["params"].value("__dynamic_task",false) ||
            step["params"].contains("__devices") || step["params"].contains("__device_grants"));
        if(step.contains("params"))needed|=has_binding(step["params"],0);
        if(step.contains("request"))needed|=has_binding(step["request"],0);
    }
    if(!needed)return original;
    auto plan=normalize_task_bindings(original);
    const bool dag=plan.value("graph_version",1)==2;
    if(dag) {
        std::function<void(const Json&,int)> depth_check=[&](const Json& node,int depth) {
            check(depth<=16,"finite groups exceed depth 16");
            if(node.is_object() && node.contains("steps") && node["steps"].is_array())for(const auto& child:node["steps"])depth_check(child,depth+1);
        };
        depth_check(plan,0);
    }
    // A group is optional sugar over the same Task graph. Finite repeats are
    // compiled into independent activations; shared owners stay outside it.
    Json flat=Json::array();
    for(auto group:plan["steps"]) {
        if(!group.is_object() || !group.contains("steps")) {flat.push_back(group);continue;}
        check(group.contains("step_id") && group["step_id"].is_string() && identifier(group["step_id"]),"phase needs a safe step_id");
        for(const auto& item:group.items())check(item.key()=="step_id" || item.key()=="name" || item.key()=="steps" || item.key()=="repeat" || item.key()=="context" || item.key()=="depends_on" || item.key()=="waits" || item.key()=="observe" || item.key()=="interrupt" || (dag && (item.key()=="result" || item.key()=="branches" || item.key()=="request_schema" || item.key()=="result_channels")), "unsupported phase field: "+item.key());
        check(!group.contains("name") || group["name"].is_string(),"group name must be a string");
        check(group["steps"].is_array() && !group["steps"].empty(),"phase requires nonempty steps");
        if(dag) {
            r2r::core::validate_flow_contract(group);
            if(group.contains("request_schema"))group["context"]=r2r::core::normalize_request_value(group.value("context",Json::object()),group["request_schema"],"context",true);
            check(!group.contains("result") || group["result"].is_object(),"group result must be a named mapping");
            Json shape={{"graph_version",2},{"steps",group["steps"]},{"context",plan.value("context",Json::object())},{"input",plan.value("input",Json::object())}};
            group["steps"]=expand_dynamic_task(shape)["steps"];
        }
        auto repeats=group.value("repeat",Json(1));
        check(repeats.is_number_integer() && repeats>=1 && repeats<=32,"phase repeat must be 1..32");
        check(!group.contains("context") || group["context"].is_object(),"phase context must be an object");
        check(!group.contains("observe") || (group["observe"].is_array() && group["observe"].size()<=16),"phase observe must be an array with at most 16 observers");
        const bool interrupting=group.contains("interrupt");
        if(interrupting) {
            const auto& stop=group["interrupt"];
            check(stop.is_object() && stop.contains("when") && stop["when"].is_string() && !stop["when"].get<std::string>().empty(),"phase interrupt requires when: step.port");
            for(const auto& item:stop.items())check(item.key()=="when" || item.key()=="timeout_ms","unsupported phase interrupt option: "+item.key());
            auto timeout=stop.value("timeout_ms",Json(5000));
            check(timeout.is_number_integer() && timeout>=1 && timeout<=3600000,"interrupt timeout_ms must be 1..3600000");
        }
        const std::string gid=group["step_id"];
        std::string previous;
        for(int round=1;round<=repeats.get<int>();++round) {
            const auto prefix=gid+"__"+std::to_string(round)+"__";
            const auto enter=prefix+"enter";
            const auto end=round==repeats.get<int>()?gid:prefix+"end";
            const bool observing=group.contains("observe") && !group["observe"].empty();
            const auto body_exit=observing?prefix+"exit":end;
            Json start={{"step_id",enter},{"action","R2R.Control.Barrier"},{"params",Json::object()}};
            if(previous.empty()) {for(const auto* k:{"depends_on","waits"}) if(group.contains(k))start[k]=group[k];}
            else start["depends_on"]=previous;
            if(dag && group.contains("context"))start["params"]["__projection"]=group["context"];
            if(group.contains("request_schema"))start["params"]["__projection_schema"]=group["request_schema"];
            start["params"]["__flow_hidden"]=true;
            if(interrupting)start["params"]["__scope_enter"]=body_exit;
            flat.push_back(start);
            std::map<std::string,std::string> names;
            for(const auto& member:group["steps"]) {
                check(member.is_object() && member.contains("step_id") && member["step_id"].is_string() && identifier(member["step_id"]),"phase member needs a safe step_id");
                check(!member.contains("steps") && !member.contains("background") && !member.contains("loop") && !member.contains("race") && !member.contains("retry") && !member.contains("role") && !member.contains("emits"),"phase members are finite; put shared services and public aliases outside the phase");
                const std::string id=member["step_id"];
                check(identifier(prefix+id) && id!="enter" && id!="end" && id!="exit" && names.emplace(id,prefix+id).second,"duplicate/reserved phase member step_id");
            }
            if(group.contains("observe"))for(const auto& observer:group["observe"]) {
                check(observer.is_object() && observer.contains("step_id") && observer["step_id"].is_string(),"phase observer needs a safe step_id");
                const auto id=observer["step_id"].get<std::string>();
                check(identifier(prefix+id) && id!="enter" && id!="end" && id!="exit" && names.emplace(id,prefix+id).second,"duplicate/reserved phase observer step_id");
            }
            Json settled=Json::array();
            if (dag) settled.push_back(enter); // Skipped children cannot complete a group that never opened.
            for(auto member:group["steps"]) {
                const std::string definition=member["step_id"];
                member["step_id"]=names.at(definition);
                for(const auto* k:{"depends_on","waits"})if(member.contains(k))rename_logic(member[k],names);
                if(member.contains("service")) member["service"]=rename_ref(member["service"],names);
                if(member.contains("params") && member["params"].is_object() && member["params"].contains("sources"))
                    for(auto& source:member["params"]["sources"])if(source.contains("signal"))rename_logic(source["signal"],names);
                if(member.contains("params") && member["params"].contains("reset"))rename_logic(member["params"]["reset"],names);
                if(member.contains("params")) {
                    rename_bindings(member["params"],names);
                    if(member["params"].contains("__flow_members"))rename_logic(member["params"]["__flow_members"],names);
                }
                if(member.contains("request"))rename_bindings(member["request"],names);
                add_dependency(member,enter);
                auto& p=member["params"];if(p.is_null())p=Json::object();
                p["__activation"]={{"scope_id",gid},{"round",round},{"step_id",definition},{"activation_id",names.at(definition)}};
                if(dag) {
                    auto context=Json::object();
                    const auto declared_context=group.value("context",Json::object());
                    for(const auto& item:declared_context.items())context[item.key()]={{"from","steps."+enter+".result."+item.key()}};
                    context.update(p.value("__phase_context",Json::object()));p["__phase_context"]=context;
                } else p["__phase_context"]=group.value("context",Json::object());
                if(interrupting) {
                    check(!member.contains("timeout_ms"),"interruptible phase members use interrupt.timeout_ms; detached execution timeouts are unsupported");
                    check(!member.contains("operations"),"interruptible phase members cannot use detached operations pipelines");
                    check(member.value("role","ANY")=="ANY","interruptible phase members execute locally");
                    const auto confirmation=member.value("stop_confirmation",Json("receipt"));
                    check(confirmation=="receipt" || confirmation=="return","stop_confirmation must be receipt or return");
                    const auto action=member.value("action",std::string());
                    const bool pure=action=="R2R.Control.SignalGate" || action=="R2R.Control.Barrier";
                    p["__scope"]=body_exit;
                    p["__stop_confirmation"]=pure?Json("return"):confirmation;
                    p["__stop_timeout_ms"]=group["interrupt"].value("timeout_ms",5000);
                } else check(!member.contains("stop_confirmation"),"stop_confirmation requires a phase interrupt");
                member.erase("stop_confirmation");
                settled.push_back(names.at(definition)+".__settled__");flat.push_back(member);
            }
            Json observer_done=Json::array({body_exit});
            if(observing)for(auto observer:group["observe"]) {
                check(observer.is_object() && observer.contains("step_id") && observer["step_id"].is_string() && identifier(observer["step_id"]),"phase observer needs a safe step_id");
                const auto definition=observer["step_id"].get<std::string>();
                check(names.count(definition) && names.at(definition)==prefix+definition,"observer step_id conflicts with a phase member");
                observer["step_id"]=prefix+definition;
                for(const auto& item:observer.items())check(item.key()=="step_id" || item.key()=="sources" || item.key()=="rule" ||
                    item.key()=="params" || item.key()=="mode" || item.key()=="timeout_ms" ||
                    item.key()=="max_age_ms" || item.key()=="stable_ms" || item.key()=="emit_initial",
                    "unsupported phase observer field: "+item.key());
                Json p=observer.value("params",Json::object());
                check(p.is_object(),"observer params must be an object");
                for(const auto* key:{"sources","rule","mode","timeout_ms","max_age_ms","stable_ms","emit_initial"})
                    if(observer.contains(key))p[key]=observer[key];
                check(p.is_object() && p.contains("sources") && p.contains("rule"),"phase observer requires params.sources and params.rule");
                for(auto& source:p["sources"])if(source.is_object() && source.contains("signal"))
                    rename_logic(source["signal"],names);
                p["until"]=body_exit+".__settled__";
                p["__activation"]={{"scope_id",gid},{"round",round},{"step_id",definition},{"activation_id",prefix+definition}};
                p["__phase_context"]=group.value("context",Json::object());
                flat.push_back({{"step_id",prefix+definition},{"action","R2R.Control.SignalWatch"},
                                {"background",true},{"waits",{{"start",enter}}},{"params",p}});
                observer_done.push_back(prefix+definition+".__settled__");
            }
            if(interrupting) {
                Json members=Json::array();
                for(const auto& member:group["steps"])members.push_back(names.at(member["step_id"].get<std::string>()));
                flat.push_back({{"step_id",body_exit},{"action","R2R.Control.ScopeExit"},{"depends_on",enter},
                    {"params",{{"__scope_exit",true},{"members",members},{"when",rename_ref(group["interrupt"]["when"],names)},
                        {"stop_timeout_ms",group["interrupt"].value("timeout_ms",5000)}}}});
            } else flat.push_back({{"step_id",body_exit},{"action","R2R.Control.Barrier"},{"params",{{"phase",gid},{"round",round}}},{"depends_on",{{"and",settled}}}});
            if(observing) {
                Json final_params={{"phase",gid},{"round",round}};
                if(interrupting)final_params["outcome"]={{"$ref","steps."+body_exit+".result.outcome"}};
                flat.push_back({{"step_id",end},{"action","R2R.Control.Barrier"},
                    {"params",final_params},{"depends_on",{{"and",observer_done}}}});
            }
            if(dag && group.contains("result")) {
                auto projection=group["result"];rename_bindings(projection,names);
                std::function<void(Json&)> public_inputs=[&](Json& value) {
                    if(value.is_object())for(const auto* key:{"from","$ref"})if(value.contains(key) && value[key].is_string()) {
                        auto ref=value[key].get<std::string>();
                        if(ref.rfind("context.",0)==0) {
                            auto field=ref.substr(8,ref.find('.',8)-8);
                            if(group.value("context",Json::object()).contains(field))value[key]="steps."+enter+".result."+ref.substr(8);
                        }
                    }
                    if(value.is_structured())for(auto& child:value)public_inputs(child);
                };
                public_inputs(projection);
                flat.back()["params"]["__projection"]=projection;
            }
            if(dag) {
                auto& endpoint=flat.back()["params"];
                endpoint["__flow_interface"]={{"kind","group"},{"request_schema",group.value("request_schema",Json())},{"result_channels",group.value("result_channels",Json())}};
                endpoint["__flow_members"]=Json::array();
                for(const auto& child:group["steps"])endpoint["__flow_members"].push_back(names.at(child.at("step_id").get<std::string>()));
                if(group.contains("result_channels"))endpoint["__result_channels"]=group["result_channels"];
                endpoint["__flow_fail_on_error"]=!interrupting;
            }
            if(dag && group.contains("branches")) {
                check(!interrupting,"interrupt outcomes already define group branches");
                flat.back()["branches"]=group["branches"];
            }
            if(interrupting)flat.back()["branches"]={{"field","outcome"},{"cases",{{"completed","COMPLETED"},{"interrupted","INTERRUPTED"}}}};
            previous=end;
        }
    }
    check(flat.size()<=512,"expanded task exceeds 512 steps");
    plan["steps"]=flat;
    std::set<std::string> ids;
    std::map<std::string,std::string> aliases;
    bool dynamic=false;
    for(const auto& step:flat) if(step.is_object()) {
        const auto id=step.value("step_id",std::string());
        check(id.empty() || ids.insert(id).second,"duplicate expanded step_id: "+id);
        if(step.contains("emits") && step["emits"].is_object())for(const auto& item:step["emits"].items())if(item.value().is_string())aliases[item.value()]=id;
    }
    for(auto& step:plan["steps"]) {
        if(!step.is_object())continue;
        auto& p=step["params"];if(p.is_null())p=Json::object();
        check(p.is_object(),"step params must be an object");
        check(!p.contains("__device_grants"),"device grants are framework-owned execution metadata");
        check(!p.contains("__devices") || step.contains("devices"),"declare device ownership with the public devices field");
        if(step.contains("devices")) {
            p["__devices"]=DeviceAuthority::validate_devices(step["devices"]);
            check(!step.contains("steps") && !step.value("background",false) && !step.contains("retry") &&
                !step.contains("loop") && !step.contains("race") && !step.contains("operations") && !step.contains("timeout_ms"),
                "devices requires a finite single-activation step without retry/loop/race/operations/timeout_ms");
            check(step.value("role","ANY")=="ANY","device actions execute on the local authority node");
            check(p.value("__stop_confirmation","receipt")=="receipt","device actions require stop receipts");
            check(step.value("action",std::string()).rfind("R2R.Control.",0)!=0 || step.contains("service"),"devices belongs on a primitive or a service request");
            dynamic=true;
        }
        if(step.contains("branches")) {
            const auto& b=step["branches"];
            check(b.is_object() && b.size()==2 && b.contains("field") && b["field"].is_string() && b.contains("cases") && b["cases"].is_object() && b["cases"].size()>=2 && b["cases"].size()<=32,"branches needs field and 2..32 cases");
            path_parts(b["field"]);
            std::vector<Json> values;
            for(const auto& item:b["cases"].items()) {
                check(identifier(item.key()) && item.key().rfind("__",0)!=0 && item.key()!="result", "invalid/reserved branch port");
                check(item.value().is_primitive() && !item.value().is_null() && std::find(values.begin(),values.end(),item.value())==values.end(),"branch values must be distinct non-null scalars");
                values.push_back(item.value());
            }
            check(!step.value("background",false) && !step.contains("loop") && !step.contains("race") && !step.contains("retry"),"branches requires a finite single-activation step");
            p["__branches"]=b;dynamic=true;
        }
        std::set<std::string> refs;
        for(const auto& item:p.items())if(item.key().rfind("__",0)!=0) {
            references(item.value(),refs);
            if(has_binding(item.value(),0))dynamic=true;
        }
        if(step.contains("request"))references(step["request"],refs);
        if(p.contains("__projection"))references(p["__projection"],refs);
        if(!refs.empty() || p.contains("__activation"))dynamic=true;
        for(const auto& ref:refs) {
            const auto parts=path_parts(ref);
            if(parts[0]!="steps")continue;
            check(ids.count(parts[1]) && parts[1]!=step.value("step_id", ""),"binding refers to an unknown/self step: "+ref);
            add_dependency(step,parts[1]);
        }
        if(dynamic || !refs.empty()) p["__dynamic_task"]=true;
    }
    // Validate the dependencies introduced by value references as well as waits.
    if(dynamic) {
        check(!plan.contains("input") || plan["input"].is_object(),"task input must be an object");
        check(!plan.contains("context") || plan["context"].is_object(),"task context must be an object");
        std::map<std::string,std::set<std::string>> graph;
        for(const auto& step:plan["steps"]) {
            const std::string id=step.value("step_id", "");
            if(step.contains("depends_on"))dependencies(step["depends_on"],ids,aliases,graph[id]);
            if(step.contains("waits") && step["waits"].is_object() && step["waits"].contains("start"))dependencies(step["waits"]["start"],ids,aliases,graph[id]);
            // The exit waiter runs concurrently, but semantically joins every
            // member. Include those implicit edges in cycle detection only.
            if(step.value("action",std::string())=="R2R.Control.ScopeExit")
                for(const auto& member:step.at("params").at("members"))graph[id].insert(member.get<std::string>());
        }
        std::set<std::string> visiting,done;
        std::function<void(const std::string&)> visit=[&](const auto& id) {
            if(done.count(id))return;
            check(visiting.insert(id).second,"task binding/wait dependency cycle at "+id);
            for(const auto& dep:graph[id])visit(dep);
            visiting.erase(id);done.insert(id);
        };
        for(const auto& id:ids)visit(id);
        for(auto& step:plan["steps"]) {
            auto& p=step["params"];
            p["__dynamic_task"]=true;
            if(!p.contains("__activation"))p["__activation"]={{"scope_id","task"},{"round",1},{"step_id",step.value("step_id", "")},{"activation_id",step.value("step_id", "")}};
            p["__task_input"]=plan.value("input",Json::object());
            p["__task_context"]=plan.value("context",Json::object());
            if(p.contains("__phase_context"))for(const auto& item:p["__phase_context"].items())p["__task_context"][item.key()]=item.value();
            if(dag && p.contains("__phase_context"))p["__resolve_context"]=true;
        }
    }
    return plan;
}
} // namespace r2r::collab
