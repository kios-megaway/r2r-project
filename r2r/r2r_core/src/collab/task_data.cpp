#include <r2r/collab/task_data.hpp>
#include <r2r/collab/task_control.hpp>
#include <r2r/core/msg_types.hpp>
#include <regex>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <vector>
namespace r2r::collab {
using Json=nlohmann::json;
namespace {
void need(bool v,const std::string& message){if(!v)throw std::invalid_argument("data source: "+message);}
using SourceNames=std::map<std::string,std::string>;
void rename_trigger(Json& trigger,const SourceNames& names) {
    if(trigger.is_string()) {
        const auto it=names.find(trigger.get_ref<const std::string&>());
        if(it!=names.end())trigger=it->second;
    }else if(trigger.is_structured())for(auto& child:trigger)rename_trigger(child,names);
}
void refs(Json& v,const SourceNames& names,bool event=false) {
    if(event && v.is_object() && v.contains("trigger"))rename_trigger(v["trigger"],names);
    if(v.is_object() && v.contains("data_sources")) {
        auto visible=names;for(const auto& local:v["data_sources"].items())visible.erase(local.key());
        for(auto& item:v.items())if(item.key()!="data_sources")refs(item.value(),visible,item.key()=="on_event");
        return;
    }
    if(v.is_object() && (v.contains("from") || v.contains("$ref"))) {
        auto key=v.contains("from")?"from":"$ref";auto text=v.at(key).get<std::string>();
        if(text.rfind("sources.",0)==0){auto dot=text.find('.',8);auto id=text.substr(8,dot-8);if(names.count(id))v[key]="sources."+names.at(id)+(dot==std::string::npos?"":text.substr(dot));}
    }else if(v.is_object()) {
        for(auto& child:v.items())refs(child.value(),names,child.key()=="on_event");
    }else if(v.is_array())for(auto& child:v)refs(child,names);
}

void expand_scalar_reference(Json& value,const SourceNames& types) {
    Json* reference=&value;
    if(value.is_object() && (value.contains("from") || value.contains("$ref")))
        reference=&value.at(value.contains("from")?"from":"$ref");
    if(reference->is_string()) {
        const auto& raw=reference->get_ref<const std::string&>();
        const bool expression=reference==&value;
        const auto prefix=expression?std::string("${data_sources."):std::string("data_sources.");
        if(raw.rfind(prefix,0)!=0 || (expression && raw.back()!='}'))return;
        const auto id=raw.substr(prefix.size(),raw.size()-prefix.size()-(expression?1:0));
        const auto found=types.find(id);
        if(found==types.end() || id.find('.')!=std::string::npos || found->second.empty())return;
        const auto definition=r2r::core::MsgTypeRegistry::global().get(found->second);
        if(!definition || definition->fields.size()!=1)return;
        const auto& field=definition->fields.front();
        if(field.name!="data" || !field.type.is_primitive() || field.type.array!=r2r::core::MsgFieldType::Array::None)return;
        *reference=prefix+id+".data"+(expression?"}":"");
    }else if(reference==&value && value.is_structured()) {
        for(auto& child:value)expand_scalar_reference(child,types);
    }
}

void expand_event_request_scalars(Json& node,SourceNames types,int depth=0) {
    need(depth<64,"event request nesting exceeds 64");
    if(!node.is_object())return;
    for(const auto* field:{"event_sources","data_sources"})if(node.contains(field) && node[field].is_object())
        for(const auto& source:node[field].items())if(source.value().is_object())
            types[source.key()]=source.value().value("type",std::string());
    if(node.contains("on_event") && node["on_event"].is_object()) {
        auto request=node["on_event"].find("request");
        if(request!=node["on_event"].end() && request->is_object() && !request->contains("from") && !request->contains("$ref"))
            for(auto& arg:*request)expand_scalar_reference(arg,types);
    }
    for(const auto* field:{"services","steps","arbitrators"})if(node.contains(field) && node[field].is_structured())
        for(auto& child:node[field])expand_event_request_scalars(child,types,depth+1);
    if(node.contains("arbitration"))expand_event_request_scalars(node["arbitration"],types,depth+1);
}

void request_sources(const Json& value,std::set<std::string>& ids) {
    if(value.is_object() && (value.contains("from") || value.contains("$ref"))) {
        const auto& ref=value.at(value.contains("from")?"from":"$ref");
        if(ref.is_string()) {
            const auto& path=ref.get_ref<const std::string&>();
            if(path.rfind("sources.",0)==0) {
                const auto end=path.find('.',8);
                ids.insert(path.substr(8,end-8));
            }
        }
        return;
    }
    if(value.is_structured())for(const auto& child:value)request_sources(child,ids);
}
}
std::set<std::string> task_event_trigger_sources(const Json& trigger) {
    std::set<std::string> sources;
    size_t nodes=0;
    std::function<void(const Json&,size_t)> visit=[&](const Json& rule,size_t depth) {
        need(depth<=8 && ++nodes<=128,"on_event.trigger exceeds nesting or size limit");
        if(rule.is_string()) {
            const auto& id=rule.get_ref<const std::string&>();
            need(!id.empty(),"on_event.trigger source must be nonempty");
            sources.insert(id);
            return;
        }
        need(rule.is_object() && rule.size()==1 && (rule.contains("and") || rule.contains("or")),
             "on_event.trigger must be a source ID or an and/or expression");
        const auto& operands=rule.begin().value();
        need(operands.is_array() && !operands.empty(),"on_event.trigger and/or requires a nonempty array");
        for(const auto& operand:operands)visit(operand,depth+1);
    };
    visit(trigger,0);
    return sources;
}

void validate_data_schema(const Json& schema,int depth) {
    need(depth<32 && schema.is_object(),"schema nesting exceeds 32 or is not an object");
    for(const auto& item:schema.items())need(std::set<std::string>{"type","properties","required","items","enum","additionalProperties"}.count(item.key()),"unsupported schema keyword "+item.key());
    if(schema.contains("type"))need(schema["type"].is_string() && std::set<std::string>{"any","object","array","string","integer","number","boolean","null"}.count(schema["type"].get<std::string>()),"unsupported schema type");
    if(schema.contains("properties")) {need(schema["properties"].is_object(),"schema properties must be an object");for(const auto& item:schema["properties"].items())validate_data_schema(item.value(),depth+1);}
    if(schema.contains("required")) {need(schema["required"].is_array(),"schema required must be array");for(const auto& key:schema["required"])need(key.is_string(),"schema required entries must be strings");}
    if(schema.contains("enum"))need(schema["enum"].is_array() && !schema["enum"].empty(),"schema enum must be nonempty array");
    if(schema.contains("additionalProperties"))need(schema["additionalProperties"].is_boolean(),"additionalProperties must be boolean");
    if(schema.contains("items"))validate_data_schema(schema["items"],depth+1);
}
void validate_data_value(const Json& value,const Json& schema,const std::string& path) {
    need(schema.is_object(),"schema must be object");
    auto type=schema.value("type","");
    bool valid=type.empty() || type=="any" || (type=="object" && value.is_object()) || (type=="array" && value.is_array()) ||
        (type=="string" && value.is_string()) || (type=="integer" && value.is_number_integer()) || (type=="number" && value.is_number()) ||
        (type=="boolean" && value.is_boolean()) || (type=="null" && value.is_null());
    need(valid,path+" type mismatch: "+type);
    if(schema.contains("enum"))need(std::find(schema["enum"].begin(),schema["enum"].end(),value)!=schema["enum"].end(),path+" outside enum");
    if(value.is_object()) {
        for(const auto& name:schema.value("required",Json::array()))need(name.is_string() && value.contains(name.get<std::string>()),path+" missing required field "+name.dump());
        auto properties=schema.value("properties",Json::object());
        for(const auto& item:value.items())if(properties.contains(item.key()))validate_data_value(item.value(),properties[item.key()],path+"."+item.key());
        else need(schema.value("additionalProperties",true),path+" unknown field "+item.key());
    }
    if(value.is_array() && schema.contains("items"))for(const auto& item:value)validate_data_value(item,schema["items"],path+"[]");
}
Json normalize_task_data(Json plan) {
    if(!plan.is_object())return plan;
    if(plan.contains("services") || plan.contains("steps"))expand_event_request_scalars(plan,{});
    plan=normalize_task_bindings(std::move(plan));
    Json sources=plan.value("event_sources",Json::object());
    need(sources.is_object(),"event_sources must be an object");
    for(auto& item:sources.items()) {
        auto& definition=item.value();
        need(definition.is_object(),"event source definition must be an object");
        if(!definition.contains("kind"))definition["kind"]="event";
        if(!definition.contains("binding") && definition["kind"]=="event")definition["binding"]=item.key();
    }

    Json exposed=plan.value("__io",Json{{"inputs",Json::object()},{"outputs",Json::object()}});
    if(plan.contains("data_sources"))for(const auto& item:plan["data_sources"].items())if(item.value().contains("external")) {
        const auto& def=item.value();
        auto access=def.value("external",Json());
        need(access=="input" || access=="output" || access=="duplex","external must be input/output/duplex");
        need(def.value("type",Json()).is_string(),"external data source requires a message type");
        const auto kind=def.value("kind",std::string("event"));
        need(kind=="stream" || kind=="event","external data source must be event or stream");
        need(!def.contains("producer") || access=="output","producer service requires output-only external access");
        if(kind=="event")need(plan.contains("arbitration") || plan.contains("arbitrators"),"external event data sources require an arbitration coordinator; ordinary primitive ports use kind: stream");
        auto pub=def;pub.erase("external");pub["source"]=item.key();
        if(kind=="stream") {
            need(!def.contains("target"),"stream data sources bind ordinary primitive ports");
            auto variable=def.value("binding",item.key());
            need(std::regex_match(variable,std::regex("[A-Za-z0-9_-]{1,80}")),"external stream binding must be a task variable");
            pub["binding"]=variable;
        }else if(def.contains("target")) {
            const auto path=def.at("target").get<std::string>();
            need(path=="arbitration" || path.rfind("arbitrators.",0)==0,"unsupported external data source target");
            need(plan.contains("arbitration") || plan.contains("arbitrators"),"arbitration data source requires an arbiter");
            auto subscribe=[&](Json& binding) {
                auto& events=binding["event_sources"];if(events.is_null())events=Json::array();need(events.is_array(),"arbitration event_sources must be array");
                if(std::find(events.begin(),events.end(),item.key())==events.end())events.push_back(item.key());
            };
            if(access!="output") {
                if(path=="arbitration") {
                    if(plan.contains("arbitration"))subscribe(plan["arbitration"]);
                    else for(auto& peer:plan["arbitrators"])subscribe(peer);
                }else {
                    const auto name=path.substr(12);need(plan.contains("arbitrators") && plan["arbitrators"].contains(name),"unknown arbiter target "+path);subscribe(plan["arbitrators"][name]);
                }
            }
            if(access!="input")need(path=="arbitration" && def["type"]=="r2r_msgs/msg/Json","arbitration output uses the shared arbitration target and r2r_msgs/msg/Json");
        }
        for(const auto* direction:{"inputs","outputs"})if(access=="duplex" || access==(std::string(direction)=="inputs"?"input":"output"))exposed[direction][item.key()]=pub;
    }
    if(!exposed["inputs"].empty() || !exposed["outputs"].empty())plan["__io"]=exposed;

    std::vector<std::pair<std::string,Json*>> inferred_triggers;
    std::function<void(Json&,const std::string&)> collect=[&](Json& node,const std::string& prefix) {
        if(!node.is_object())return;
        if(node.contains("arbiter")) {
            need(node["arbiter"].is_string() && !node["arbiter"].get<std::string>().empty(),"arbiter must name a declared arbitrator, for example arbiter: reception");
            if(!node.contains("on_intent"))node["on_intent"]=true;
        }
        if(node.value("on_intent",Json())==true) {
            need(node.contains("step_id") && node["step_id"].is_string(),"on_intent: true requires step_id");
            node["on_intent"]=Json::array({node["step_id"]});
        }
        if(node.contains("on_intent") && !node.contains("steps") && (node.contains("action") || node.contains("service"))) {
            Json action=Json::object();
            const std::set<std::string> meta={"step_id","name","description","on_intent","arbiter","slots","transition","resume","repeat","entry","allow_new_instance","context","result","result_channels","request_schema"};
            for(const auto& item:node.items())if(!meta.count(item.key()))action[item.key()]=item.value();
            for(auto it=node.begin();it!=node.end();)if(!meta.count(it.key()))it=node.erase(it);else ++it;
            action["step_id"]="run";node["steps"]=Json::array({action});
        }
        if(node.contains("data_sources")) {
            need(node["data_sources"].is_object(),"data_sources must be object");
            std::map<std::string,std::string> names;
            for(const auto& item:node["data_sources"].items()) {
                need(std::regex_match(item.key(),std::regex("[A-Za-z0-9_-]{1,48}")),"invalid source ID");
                auto id=prefix.empty()?item.key():prefix+"_"+item.key();
                // UUID-based scopes can exceed the event source ID limit when qualified.
                if(id.size()>80) {
                    uint64_t hash=14695981039346656037ull;
                    for(unsigned char c:id){hash^=c;hash*=1099511628211ull;}
                    id="r2r_source_"+std::to_string(hash);
                }
                need(!sources.contains(id),"duplicate source "+id);
                auto def=item.value();need(def.is_object(),"source definition must be object");
                for(const auto& f:def.items())need(std::set<std::string>{"name","kind","binding","type","schema","delivery","capacity","max_age_ms","max_skew_ms","producer","external","target","description"}.count(f.key()),"unknown source field "+f.key());
                need(!def.contains("name") || def["name"].is_string(),"source name must be a string");
                def["delivery"]=def.value("delivery","event");
                need(def["delivery"]=="event" || def["delivery"]=="latest" || def["delivery"]=="snapshot","delivery must be event/latest/snapshot");
                auto capacity=def.value("capacity",Json(32));need(capacity.is_number_integer() && capacity>=1 && capacity<=1024,"capacity must be 1..1024");def["capacity"]=capacity;
                if(def.contains("schema"))validate_data_schema(def["schema"]);
                if(def.contains("max_skew_ms"))need(def["max_skew_ms"].is_number_integer() && def["max_skew_ms"]>=0 && def["max_skew_ms"]<=3600000,"max_skew_ms outside range");
                if(def.contains("producer")) {
                    auto producer=def["producer"];need(producer.is_object() && producer.size()==1 && producer.value("service",Json()).is_string(),"producer requires service");
                    auto service=producer["service"].get<std::string>();need(plan.value("services",Json::object()).contains(service),"unknown producer service");
                    auto& owner=plan["services"][service];need(owner.contains("on_event"),"producer service requires on_event");
                    need(!owner.contains("publish") || owner["publish"].value("source",std::string())==id,"producer service already publishes to a different source");owner["publish"]={{"source",id}};
                    def.erase("producer");
                }
                if(def.contains("external")) {
                    need(prefix.empty(),"external data sources must be declared at task scope");
                    if(def.value("kind",std::string("event"))=="stream") {def["kind"]="event";def["binding"]=id;}
                    def.erase("external");def.erase("target");def.erase("description");
                }else need(!def.contains("target"),"target requires external access");
                if(!def.contains("kind"))def["kind"]="event";
                if(!def.contains("binding"))def["binding"]=id;
                sources[id]=def;names[item.key()]=id;
            }
            node.erase("data_sources");refs(node,names);
            if(node.contains("event_sources") && node["event_sources"].is_array())for(auto& id:node["event_sources"])if(id.is_string() && names.count(id.get<std::string>()))id=names.at(id.get<std::string>());
        }
        if(node.contains("services"))for(auto& item:node["services"].items()) {
            if(item.value().contains("on_event") && item.value()["on_event"].is_object()) {
                auto& trigger=item.value()["on_event"];
                need(!trigger.contains("source"),"service "+item.key()+" uses on_event.source; use on_event.trigger");
                if(!trigger.contains("trigger"))inferred_triggers.emplace_back(item.key(),&trigger);
                if(!trigger.contains("request"))trigger["request"]=Json{{"from","event.data"}};
            }
            collect(item.value(),"service_"+item.key());
        }
        if(node.contains("arbitration"))collect(node["arbitration"],prefix.empty()?"arbitration":prefix+"_arbitration");
        if(node.contains("arbitrators")) {
            need(node["arbitrators"].is_object(),"arbitrators must be a named object");
            for(auto& item:node["arbitrators"].items())collect(item.value(),prefix+"_arb_"+item.key());
        }
        if(node.contains("steps") && node["steps"].is_array())for(auto& child:node["steps"])if(child.is_object()) {
            collect(child,(prefix.empty()?std::string("group"):prefix)+"_"+child.value("step_id",std::string("member")));
        }
    };
    collect(plan,"");
    for(const auto& [service,trigger]:inferred_triggers) {
        std::set<std::string> ids;
        request_sources(trigger->at("request"),ids);
        const auto label="service "+service+" on_event";
        need(ids.size()==1,label+" requires trigger unless request references exactly one event data source");
        const auto& id=*ids.begin();
        need(sources.contains(id),label+" references unknown data source "+id);
        const auto& definition=sources.at(id);
        const auto is_stream=[&](const char* direction) {
            const auto ports=exposed.find(direction);
            return ports!=exposed.end() && ports->contains(id) &&
                   ports->at(id).value("kind",std::string())=="stream";
        };
        const auto kind=definition.value("kind",std::string("event"));
        need((kind=="event" || kind=="signal" || kind=="pubsub") &&
             !is_stream("inputs") && !is_stream("outputs"),
             label+" cannot infer trigger from "+id+"; use an event data source or declare trigger explicitly");
        (*trigger)["trigger"]=id;
    }
    for(const auto& item:sources.items())if(item.value().contains("schema"))validate_data_schema(item.value()["schema"]);
    if(!sources.empty())plan["event_sources"]=sources;
    std::function<void(const Json&)> check_refs=[&](const Json& value) {
        if(value.is_object() && (value.contains("from") || value.contains("$ref"))) {
            auto path=value.at(value.contains("from")?"from":"$ref");
            if(path.is_string() && path.get<std::string>().rfind("sources.",0)==0) {
                auto text=path.get<std::string>();auto end=text.find('.',8);auto id=text.substr(8,end-8);
                need(sources.contains(id),"unknown source reference "+id);
            }
        }else if(value.is_structured())for(const auto& child:value)check_refs(child);
    };
    check_refs(plan);
    return plan;
}
}
