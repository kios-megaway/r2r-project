#include <r2r/collab/task_composition.hpp>
#include <r2r/collab/task_control.hpp>
#include <r2r/collab/task_config_enhancer.hpp>
#include <cmath>
#include <r2r/core/primitive_spec.hpp>
#include <r2r/core/request_contract.hpp>
#include <r2r/core/signal_wire.hpp>
#include <r2r/core/scheduling_contract.hpp>
#include <algorithm>
#include <stdexcept>
#include <regex>

namespace r2r::collab {
using Json = nlohmann::json;
using r2r::core::ExecutionResult;
namespace {
constexpr const char* call_action = "R2R.Control.ServiceCall";
constexpr const char* gate_action = "R2R.Control.SignalGate";
constexpr const char* watch_action = "R2R.Control.SignalWatch";
void require(bool condition, const std::string& message) {
    if (!condition) throw std::invalid_argument(message);
}
void rule_check(const Json& rule, const Json& sources, int depth = 0) {
    require(depth < 32, "signal rule nesting exceeds 32");
    if (rule.is_string()) {
        require(sources.contains(rule.get<std::string>()), "signal rule refers to unknown source");
        return;
    }
    require(rule.is_object() && rule.size() == 1, "signal rule must be a source or one and/or/not operator");
    const auto op = rule.begin().key(); const auto& value = rule.begin().value();
    if (op == "not") return rule_check(value, sources, depth + 1);
    require((op == "and" || op == "or") && value.is_array() && !value.empty(), "and/or requires a nonempty array");
    for (const auto& child : value) rule_check(child, sources, depth + 1);
}
// Kleene three-valued logic: -1 unknown, 0 false, 1 true. In particular,
// not(unknown) is unknown, never evidence that an absent observation is false.
int truth(const Json& rule, const std::map<std::string, int>& values) {
    return task_truth(rule, [&](const auto& name) { return values.at(name); });
}
int fact_value(const Json& data, const Json& source) {
    Json value = data;
    const auto field = source.value("field", std::string());
    if (!field.empty()) {
        size_t pos = 0;
        while (pos < field.size()) {
            auto end = field.find('.', pos); const auto key = field.substr(pos, end - pos);
            if (!value.is_object() || !value.contains(key)) return -1;
            value = Json(value.at(key));
            if (end == std::string::npos) break;
            pos = end + 1;
        }
    }
    if (value.is_null() || value == "uncertain" || value == "unknown") return -1;
    if (source.contains("equals")) return value == source["equals"];
    if (value.is_boolean()) return value.get<bool>();
    if (value == "match" || value == "passed") return 1;
    if (value == "no_match" || value == "rejected") return 0;
    return -1;
}
void duration(const Json& obj, const char* name, int fallback, int min = 0) {
    auto v = obj.value(name, Json(fallback));
    require(v.is_number_integer() && v.get<int64_t>() >= min && v.get<int64_t>() <= 3600000,
            std::string(name) + " must be an integer in " + std::to_string(min) + "..3600000");
}
} // namespace

bool is_task_control(const std::string& action) {
    return action == call_action || action == gate_action || action == watch_action ||
           action == "R2R.Control.CompositeCall" || action == "R2R.Control.Barrier" || action == "R2R.Control.ScopeExit";
}
std::string task_signal_key(const std::string& session, const std::string& ref) {
    return "@task/" + session + "/" + ref;
}

Json task_service_owner(const std::string& id, const Json& binding) {
    require(binding.is_object() && binding.contains("primitive") && binding["primitive"].is_string() && !binding["primitive"].get<std::string>().empty(),
            "service requires a primitive binding: " + id);
    static const std::set<std::string> allowed={"name","primitive","params","requirements","target",
        "cpu_cores","cpu_exclude","on_event","publish","timeout_ms","requires",
        "inputs","outputs","waits","emits","depends_on","scheduling"};
    for(const auto& field:binding.items())
        require(allowed.count(field.key()),"unknown service binding field: " + field.key());
    require(!binding.contains("name") || binding["name"].is_string(),"service name must be a string");
    for(const auto* direction:{"inputs","outputs"})if(binding.contains(direction)) {
        const auto& io=binding[direction];
        require(io.is_object() || io.is_array(),std::string("service ")+direction+" must be an object or array");
        auto port=[](const std::string& value) {
            return !value.empty() && value.size()<=128 &&
                value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_")==std::string::npos;
        };
        auto variable=[](const Json& value) {return value.is_string() && !value.get_ref<const std::string&>().empty();};
        if(io.is_object())for(const auto& item:io.items())
            require(port(item.key()) && variable(item.value()),"invalid service port mapping");
        else for(size_t i=0;i<io.size();++i) {
            const auto& item=io[i];
            if(item.is_string())require(variable(item),"empty service port variable");
            else {
                require(item.is_object(),"invalid service port mapping");
                for(const auto& field:item.items())require(field.key()=="port" || field.key()=="var" || field.key()=="variable","unknown service port mapping field");
                require(!item.contains("port") || (item["port"].is_string() && port(item["port"].get<std::string>())),"invalid service port name");
                require(variable(item.value("var",item.value("variable",Json()))),"service port mapping requires var");
                require(!item.contains("var") || !item.contains("variable") || item["var"]==item["variable"],"conflicting service port variables");
            }
        }
    }
    auto owner=binding;
    owner["step_id"]=id;owner["action"]=binding["primitive"];
    for(const auto* key:{"primitive","on_event","publish","timeout_ms","scheduling"})owner.erase(key);
    auto params=owner.value("params",Json::object());
    require(params.is_object(),"service params must be an object");
    for(const auto& param:params.items())require(param.key().rfind("__",0)!=0 && param.key()!="channel","service channel and internal params are framework owned");
    if(binding.contains("scheduling")) {
        const auto& policy=binding["scheduling"];
        require(policy.is_object() && policy.size()==1 && policy.value("enabled",Json())==true,
            "service scheduling must be {enabled: true}; replica placement is managed for the whole primitive");
        params["__replica_enabled"]=true;
    }
    params["__requires_serve"]=true;params["channel"]="task_services";
    owner["background"]=true;owner["params"]=std::move(params);
    return owner;
}

Json expand_task_control(const Json& original) {
    Json declared = expand_task_composition(normalize_task_bindings(original));
    std::set<std::string> declared_services;
    if (declared.is_object() && declared.contains("services")) {
        require(!declared.contains("operations"), "services and operations are alternative Task coordinators; do not mix them in one task");
        const auto services = declared.at("services");
        require(services.is_object() && !services.empty() && services.size() <= 32,
                "services must be an object with 1..32 named primitive bindings");
        bool external=declared.contains("__io");
        for(const auto& source:declared.value("data_sources",Json::object()))external=external || source.contains("external");
        if(external && !declared.contains("steps"))declared["steps"]=Json::array();
        require(declared.contains("steps") && declared["steps"].is_array() && (!declared["steps"].empty() || external),
                "task services require steps or public data sources");
        static const std::regex ident("[A-Za-z0-9_-]{1,128}");
        Json owners = Json::array();
        for (const auto& item : services.items()) {
            const auto& id = item.key(); const auto& binding = item.value();
            require(std::regex_match(id, ident), "invalid service_id: " + id);
            auto owner=task_service_owner(id,binding);
            owners.push_back(owner);
            declared_services.insert(id);
        }
        for (const auto& step : declared["steps"]) {
            require(step.is_object(), "task step must be an object");
            if (step.contains("step_id") && step["step_id"].is_string())
                require(!declared_services.count(step["step_id"].get<std::string>()), "step_id conflicts with service_id");
            owners.push_back(step);
        }
        declared["steps"] = owners;
        declared.erase("services");
    }
    // Explicit operation pipelines may use arbitrary channel names. Their
    // service actors opt into the same serve() dispatch without interpreting a
    // business argument named channel as a request to become resident.
    if (declared.is_object() && declared.contains("steps") && declared["steps"].is_array()) {
        for (const auto& coordinator : declared["steps"]) {
            if (!coordinator.is_object() ||
                (coordinator.value("action", Json()) != "R2R.Core.OperationPipeline" &&
                 coordinator.value("action", Json()) != "R2R.Core.TaskService")) continue;
            const auto config = coordinator.value("params", Json::object());
            if (!config.is_object() || !config.contains("channel") || !config["channel"].is_string() ||
                !config.contains("steps") || !config["steps"].is_array()) continue;
            for (auto member : config["steps"]) {
                if (member.is_string()) member = Json{{"step_id",member}};
                if (!member.is_object()) continue;
                for (const auto* key : {"step_id", "milestone"}) {
                    if (!member.contains(key) || !member[key].is_string()) continue;
                    for (auto& actor : declared["steps"]) {
                        if (!actor.is_object() || actor.value("step_id",Json()) != member[key] ||
                            actor.value("background",Json()) != true) continue;
                        auto& params = actor["params"];
                        if (params.is_object() && params.value("channel",Json()) == config["channel"])
                            params["__operation_service"] = true;
                    }
                }
            }
        }
    }
    Json plan = expand_dynamic_task(declared);
    if (!plan.contains("steps") || !plan["steps"].is_array()) return plan;
    bool has_control = false;
    for (const auto& step : plan["steps"]) if (step.is_object())
        has_control |= step.contains("service") || is_task_control(step.value("action", Json()).is_string() ? step["action"].get<std::string>() : std::string());
    bool public_io=original.contains("__io");
    for(const auto& source:original.value("data_sources",Json::object()))public_io=public_io || source.contains("external");
    if (!has_control && !declared_services.empty() && public_io)has_control=true;
    if (!has_control) {
        require(declared_services.empty(), "task services require at least one calling step");
        return plan;
    }
    std::map<std::string, size_t> index;
    for (size_t i = 0; i < plan["steps"].size(); ++i) {
        const auto& s = plan["steps"][i];
        require(s.is_object(), "task step must be an object");
        if (s.contains("step_id") && s["step_id"].is_string()) {
            require(index.emplace(s["step_id"].get<std::string>(), i).second, "duplicate step_id");
        }
    }
    size_t controls = 0;
    std::set<std::string> owners;
    for (auto& step : plan["steps"]) {
        if (step.contains("service")) {
            require(!step.contains("requirements") || step["requirements"]==Json::object(),
                "service call inherits its owner's placement; declare requirements on the service owner");
            require(!step.contains("target"), "service call inherits its owner's placement; declare target on the service owner");
            require(step["service"].is_string() && index.count(step["service"].get<std::string>()), "service must refer to a task step_id");
            const auto owner = step["service"].get<std::string>();
            require(step.value("step_id", "") != owner, "service cannot call itself");
            require(!step.contains("action") || step["action"] == call_action, "service call must not also declare action");
            require(step.contains("request") && step["request"].is_object(), "service call requires a request object");
            Json metadata = Json::object();
            if (step.contains("params")) for (const auto& item : step["params"].items()) {
                require(item.key().rfind("__", 0) == 0 ||
                    (step.value("action", "") == call_action && (item.key()=="service" || item.key()=="request" || item.key()=="request_timeout_ms")),
                    "put per-call arguments in request, model options in owner params");
                if(item.key().rfind("__",0)==0) metadata[item.key()]=item.value();
            }
            step["action"] = call_action;
            step["params"] = metadata;
            step["params"]["service"] = owner;
            step["params"]["request"] = step["request"];
            if(step.contains("affinity_key"))step["params"]["affinity_key"]=step["affinity_key"];
            step["params"]["request_timeout_ms"] = step.value("request_timeout_ms", Json(30000));
            duration(step["params"], "request_timeout_ms", 30000, 1);
            static const std::regex ident("[A-Za-z0-9_-]{1,128}");
            require(std::regex_match(step.value("step_id", ""), ident) && std::regex_match(owner, ident), "service and call step_id must use 1..128 ASCII letters, digits, underscores or hyphens");
            require(step["request"].dump().size() < 60000, "service request exceeds control message limit; use a Stream/resource reference for bulk data");
            owners.insert(owner);
        }
        const auto action = step.value("action", "");
        if (action == call_action) require(step.contains("service") && step.contains("request"), "ServiceCall requires the public service/request fields");
        if (action == watch_action) {
            auto& p=step["params"];
            require(step.value("background",false), "SignalWatch must be a background phase observer");
            require(!step.contains("service") && !step.contains("request"), "SignalWatch is not a service call");
            require(p.is_object() && p.contains("until") && p["until"].is_string(), "SignalWatch requires an until signal");
            require(p.contains("sources") && p["sources"].is_object() && !p["sources"].empty() && p["sources"].size()<=128,
                    "SignalWatch requires 1..128 named sources");
            require(p.contains("rule"), "SignalWatch requires a rule");
            require(!step.contains("branches"),"continuous SignalWatch cannot declare one-shot branches");
            for(const auto& item:p.items())require(item.key().rfind("__",0)==0 ||
                item.key()=="until" || item.key()=="sources" || item.key()=="rule" || item.key()=="mode" ||
                item.key()=="max_age_ms" || item.key()=="stable_ms" || item.key()=="timeout_ms" || item.key()=="emit_initial",
                "unknown SignalWatch option: "+item.key());
            if(p.contains("emit_initial"))require(p["emit_initial"].is_boolean(),"watch emit_initial must be boolean");
            rule_check(p["rule"],p["sources"]);
            for(const auto& item:p["sources"].items()) {
                const auto& source=item.value();
                require(source.is_object() && source.contains("signal") && source["signal"].is_string(), "watch source requires signal");
                if(source.contains("field"))require(source["field"].is_string(),"watch source field must be a dotted string");
                duration(source,"max_age_ms",0);
            }
            require(p.value("mode","state")=="state" || p.value("mode","state")=="event", "watch mode must be state or event");
            duration(p,"max_age_ms",0); duration(p,"stable_ms",0); duration(p,"timeout_ms",3600000,1);
        }
        if (is_task_control(action)) {
            require(++controls <= 128, "task supports at most 128 control nodes");
            require(action==watch_action || !step.value("background", false), "only SignalWatch may be a background control step");
            require(!step.contains("retry") && !step.contains("loop") && !step.contains("race"), "control nodes use unique call IDs; retry/loop/race are not supported");
            require(step.value("role", "ANY") == "ANY", "control nodes execute on the task coordinator");
            require(!step.contains("timeout_ms"), "use request_timeout_ms or gate params.timeout_ms for control nodes");
        }
        if(action=="R2R.Control.ScopeExit") {
            const auto& p=step.at("params");
            require(p.value("__scope_exit",false),"ScopeExit must be generated by phase interrupt");
            require(p.contains("members") && p["members"].is_array() && !p["members"].empty(),"ScopeExit needs members");
            require(p.contains("when") && p["when"].is_string(),"ScopeExit needs when");
            duration(p,"stop_timeout_ms",5000,1);
            std::set<std::string> unique;
            for(const auto& member:p["members"]) {
                require(member.is_string() && index.count(member.get<std::string>()) && unique.insert(member.get<std::string>()).second,"invalid/duplicate scope member");
                const auto& m=plan["steps"][index.at(member.get<std::string>())];
                require(m.at("params").value("__scope","")==step.value("step_id",""),"scope member ownership mismatch");
            }
            const auto ref=p["when"].get<std::string>();auto dot=ref.find('.');
            require(dot!=std::string::npos && index.count(ref.substr(0,dot)) && ref.substr(0,dot)!=step.value("step_id",""),"interrupt.when must reference another task step.port");
        }
        if (action != gate_action) continue;
        auto& p = step["params"];
        require(!step.contains("operations"), "control nodes cannot declare an operations pipeline");
        require(p.is_object() && p.contains("sources") && p["sources"].is_object() && !p["sources"].empty() && p["sources"].size() <= 128, "SignalGate requires 1..128 named sources");
        require(p.contains("rule"), "SignalGate requires rule");
        rule_check(p["rule"], p["sources"]);
        for (const auto& item : p["sources"].items()) {
            const auto& source = item.value();
            require(source.is_object() && source.contains("signal") && source["signal"].is_string() && !source["signal"].get<std::string>().empty(), "gate source requires signal");
            if (source.contains("field")) require(source["field"].is_string(), "source field must be a dotted string");
            duration(source, "max_age_ms", 0);
        }
        require(p.value("mode", "state") == "state" || p.value("mode", "state") == "event", "gate mode must be state or event");
        require(p.value("complete_on", "passed") == "passed" || p.value("complete_on", "passed") == "settled", "complete_on must be passed or settled");
        duration(p, "timeout_ms", 30000, 1); duration(p, "max_age_ms", 0); duration(p, "stable_ms", 0);
        if (p.contains("reset")) require(p["reset"].is_string(), "gate reset must be a signal reference");
    }
    // Declared owners may be called by a dynamically instantiated composite.
    for (const auto& owner : owners) {
        auto& service = plan["steps"][index.at(owner)];
        require(service.contains("action") && !is_task_control(service.value("action", "")), "service owner must be a primitive");
        require(!service.contains("loop") && !service.contains("race") && service.value("role", "ANY") == "ANY", "shared service requires a framework-managed owner binding");
        require(service.value("role", "ANY") == "ANY", "task service has one local owner");
        require(!service["params"].contains("__phase_context"), "put shared service owners outside repeated phases");
        require(!service.contains("retry"), "shared service must not automatically restart after an unknown request outcome");
        require(!service["params"].contains("__devices"),"declare devices on each service call, not the shared model owner");
        service["background"] = true;
        auto& p = service["params"];
        if (p.is_null()) p = Json::object();
        if(!p.value("__arbitration_only",false)) p["__requires_serve"] = true;
        require(!p.contains("channel") || p["channel"] == "task_services", "task service channel is framework owned");
        p["channel"] = "task_services";
    }
    // A direct self-dependency cannot ever produce a fact. Unknown aliases are
    // allowed only when declared by another step in this task.
    std::set<std::string> aliases;
    for (const auto& step : plan["steps"]) if (step.contains("emits")) {
        require(step["emits"].is_object(), "emits must be a port-to-alias object");
        for (const auto& m : step["emits"].items()) {
            require(m.value().is_string() && aliases.insert(m.value().get<std::string>()).second, "signal aliases must be unique within a task");
        }
    }
    for (const auto& step : plan["steps"]) if (step.value("action", "") == gate_action || step.value("action", "") == watch_action)
        for (const auto& item : step["params"]["sources"].items()) {
            const auto ref = item.value()["signal"].get<std::string>();
            const auto dot = ref.find('.');
            require(aliases.count(ref) || (dot != std::string::npos && index.count(ref.substr(0,dot))), "gate source must reference a task step.port or declared alias");
            require(dot == std::string::npos || ref.substr(0,dot) != step.value("step_id", ""), "gate cannot observe its own result");
        }
    for(const auto& step:plan["steps"])if(step.value("action","")==watch_action) {
        const auto ref=step["params"]["until"].get<std::string>();
        const auto dot=ref.find('.');
        require(aliases.count(ref) || (dot!=std::string::npos && index.count(ref.substr(0,dot))),"SignalWatch until must reference a task step.port or declared alias");
        require(dot==std::string::npos || ref.substr(0,dot)!=step.value("step_id",""),"SignalWatch cannot observe its own exit");
    }
    return plan;
}

void prepare_replica_services(Json& expanded,const std::function<Json(const std::string&)>& lookup) {
    if(!expanded.is_object() || !expanded.contains("steps"))return;
    std::set<std::string> step_ids;
    for(const auto& step:expanded["steps"])
        if(step.is_object() && step.value("step_id",Json()).is_string()) step_ids.insert(step["step_id"].get<std::string>());

    std::optional<std::vector<StreamConnection>> connections;
    auto stream_edges = [&]() -> const std::vector<StreamConnection>& {
        if (!connections) {
            connections = TaskConfigEnhancer::parse_stream_connections(expanded, [&](const std::string& action) {
                const auto spec = lookup(action);
                Json meta = Json::object();
                for (const auto* direction : {"inputs", "outputs"}) {
                    Json ports = Json::array();
                    for (const auto& port : spec.value(direction, Json::array())) {
                        if (port.value("method", std::string("stream")) == "stream") ports.push_back(port.at("name"));
                    }
                    meta[std::string(direction) == "inputs" ? "stream_inputs" : "stream_outputs"] = std::move(ports);
                }
                return meta;
            });
        }
        return *connections;
    };
    Json cycle_targets=Json::array();
    if(expanded.contains("cycle_targets")) {
        require(expanded["cycle_targets"].is_array() && !expanded["cycle_targets"].empty(),
                "cycle_targets must be a nonempty array");
        std::set<std::string> target_ids;
        require(expanded["cycle_targets"].size()<=32,"at most 32 cycle targets are allowed");
        for(auto target:expanded["cycle_targets"]) {
            require(target.is_object(),"cycle target must be an object");
            for(const auto& field:target.items())
                require(std::set<std::string>{"id","steps","period_ms","target_miss_rate","input","output","correlation_key"}.count(field.key()),
                        "unknown cycle target field: "+field.key());
            require(target.value("id",Json()).is_string(),"cycle target id must be a string");
            const auto id=target["id"].get<std::string>();
            require(!id.empty() && id.size()<=128 && target_ids.insert(id).second,
                    "cycle target id must be unique and nonempty");
            require(target.contains("steps") && target["steps"].is_array() && !target["steps"].empty(),
                    "cycle target steps must be a nonempty array");
            std::set<std::string> members;
            for(const auto& item:target["steps"]) {
                require(item.is_string() && step_ids.count(item.get<std::string>()),
                        "cycle target references an unknown step");
                require(members.insert(item.get<std::string>()).second,"cycle target steps must be unique");
            }
            const auto period=target.value("period_ms",Json());
            require(period.is_number() && std::isfinite(period.get<double>()) && period.get<double>()>0 && period.get<double>()<=3600000,
                    "cycle target period_ms must be between 0 and 3600000");
            if(target.contains("target_miss_rate")) {
                const auto miss=target["target_miss_rate"];
                require(miss.is_number() && std::isfinite(miss.get<double>()) && miss.get<double>()>=0 && miss.get<double>()<=1,
                        "cycle target target_miss_rate must be between 0 and 1");
            }
            const bool explicit_bounds=target.contains("input") || target.contains("output") || target.contains("correlation_key");
            require(explicit_bounds || members.size()==1,"cycle step groups require input, output and correlation_key");
            if(explicit_bounds) {
                const std::regex path("[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)*");
                require(target.value("correlation_key",Json()).is_string() &&
                        target["correlation_key"].get<std::string>().size()<=256 &&
                        std::regex_match(target["correlation_key"].get<std::string>(),path),
                        "cycle target correlation_key must be a message field path");
                for(const auto* direction:{"input","output"}) {
                    require(target.value(direction,Json()).is_string(),"cycle target boundaries must be step.port strings");
                    const auto ref=target[direction].get<std::string>();
                    const auto dot=ref.find('.');
                    require(dot!=std::string::npos && dot>0 && dot+1<ref.size() && members.count(ref.substr(0,dot)),
                            "cycle target boundary must belong to its steps");
                    const auto step=std::find_if(expanded["steps"].begin(),expanded["steps"].end(),[&](const auto& item){return item.value("step_id",std::string())==ref.substr(0,dot);});
                    // Boundaries name producer output ports, including outputs of
                    // fixed acquisition steps. A single observer sees both ends.
                    const auto outputs=step->value("outputs",Json::object());
                    require(outputs.is_object() && outputs.contains(ref.substr(dot+1)),"cycle target boundary must reference a bound output port");
                    const auto spec=lookup(step->value("action",std::string()));
                    bool stream=false;
                    for(const auto& port:spec.value("outputs",Json::array()))
                        if(port.value("name",std::string())==ref.substr(dot+1) && port.value("method",std::string("stream"))=="stream")stream=true;
                    require(stream,"cycle target boundary requires a declared Stream output port");
                }
                require(target["input"]!=target["output"],"cycle target input and output must differ");
                const auto start=target["input"].get<std::string>();
                const auto finish=target["output"].get<std::string>();
                std::set<std::string> reached{start.substr(0,start.find('.'))};
                for(size_t i=0;i<members.size();++i)for(const auto& edge:stream_edges())
                    if(members.count(edge.from_step) && members.count(edge.to_step) && reached.count(edge.from_step))reached.insert(edge.to_step);
                require(reached.count(finish.substr(0,finish.find('.'))),"cycle target boundaries must be connected through its steps");
            }
            cycle_targets.push_back(target);
        }
    }
    std::set<std::string> affinity_owners,replica_owners,stream_only_owners;
    for(auto& owner:expanded["steps"]) {
        if(!owner.is_object())continue;
        auto params=owner.value("params",Json::object());
        if(!params.is_object() || !params.value("__replica_enabled",false))continue;
        auto action=owner.value("action",std::string());
        if(action.find('@')==std::string::npos && owner.value("requires",Json::object()).value("version",Json()).is_string())
            action=r2r::core::primitive_reference(action,owner["requires"]["version"].get<std::string>());
        auto spec=lookup(action);
        require(spec.is_object() && spec.value("spec_declared",false),"automatic replicas require a resolved primitive contract: "+action);
        auto scheduling=spec.value("scheduling",Json());
        auto contract=r2r::core::SchedulingContract::from_json(scheduling);
        require(contract.replica_safe,"automatic replicas require scheduling.replica_safe=true: "+action);
        const auto stream=scheduling.value("stream",Json::object());
        const bool ports=stream.contains("processing");
        const auto stages=spec.value("extensions",Json::object()).value("r2r.replica_stages",Json::object());
        if(!ports && !stages.empty()) {
            require(stages.is_object() && stages.size()==1,
                "scheduled stage maps require exactly one declared replica stage");
            const auto stage=stages.begin();
            for(const auto* direction:{"inputs","outputs"}) {
                require(stage.value().contains(direction) && stage.value()[direction].is_array() &&
                        !stage.value()[direction].empty(),"replica stage requires named Stream ports");
                std::set<std::string> names;
                for(const auto& port:spec.value(direction,Json::array()))
                    if(port.value("method",std::string("stream"))=="stream")names.insert(port.value("name",std::string()));
                for(const auto& name:stage.value()[direction])require(name.is_string() && names.count(name.get<std::string>()),
                    "replica stage references an undeclared Stream port");
            }
            require(stage.value().value("correlation_key",std::string())==stream.value("partition_key",std::string()),
                "replica stage correlation_key must match Stream partition_key");
            require(!contract.stateful_handoff,"replica stage maps require stateless computation");
            params["__replica_stage"]=stage.key();
        }
        require((spec.value("lang",std::string())=="python" || spec.value("lang",std::string())=="cpp") &&
                (ports || spec.value("supports_service",false)),
            "automatic replicas require Stream processing or serve(request, context)");
        if(ports && !spec.value("supports_service",false)) {
            params["__requires_serve"]=false;
            stream_only_owners.insert(owner.at("step_id").get<std::string>());
        }
        require(!spec.value("supports_arbitration",false),"arbitrators require their own authority and cannot be automatically replicated");
        require(spec.value("execution",Json::object()).value("side_effects",Json())==Json::array(),
            "automatic replicas require execution.side_effects=[]");
        require(contract.ram_mb>0 && contract.max_replicas<=8,"automatic replicas require ram_mb>0 and max_replicas<=8");
        const bool streams=scheduling.contains("stream");
        for(const auto* direction:{"waits","emits"}) {
            require(!owner.contains(direction) || owner[direction].empty(),"automatic replicas require a single signal owner outside the service");
            require(!spec.contains(direction) || spec[direction].empty(),"replica-safe primitives cannot emit or wait on signals");
        }
        for(const auto* direction:{"inputs","outputs"}) {
            if(!streams) {
                require(!owner.contains(direction) || owner[direction].empty(),"bound replica streams require scheduling.stream");
                require(!spec.contains(direction) || spec[direction].empty(),"replica Stream ports require scheduling.stream");
            } else {
                require(owner.contains(direction) && !owner[direction].empty(),std::string("stream replicas require bound ")+direction);
                require(spec.contains(direction) && spec[direction].is_array() && !spec[direction].empty(),std::string("stream replicas require declared ")+direction);
                if(ports) require(owner[direction].size()==1 && spec[direction].size()==1,
                    "whole-primitive Stream processing requires exactly one bound input and output");
                for(const auto& port:spec[direction])require(port.is_object() && port.contains("type") && port["type"].is_string(),"replica Stream ports require explicit types");
            }
        }
        if (ports) {
            const auto input = spec.at("inputs").at(0).at("name").get<std::string>();
            const auto& step = owner.at("step_id");
            const auto& edges = stream_edges();
            require(std::count_if(edges.begin(), edges.end(), [&](const auto& edge) {
                return edge.to_step == step && edge.to_port == input;
            }) == 1, "Stream processing input requires exactly one upstream producer: " + step.get<std::string>() + "." + input);
        }
        if(streams && contract.stateful_handoff)
            require(scheduling["stream"].value("input_mode",std::string())=="partitioned" || contract.state_model=="mergeable",
                "broadcast stateful streams require mergeable state");
        require(!owner.contains("depends_on") && !owner.contains("__devices") && !params.contains("__devices"),
            "automatic replica owners have framework-managed lifetime and no device grants");
        replica_owners.insert(owner.at("step_id").get<std::string>());
        if(contract.routing_mode=="affinity")affinity_owners.insert(owner.at("step_id").get<std::string>());
        params["__replica_policy"]={{"scheduling",scheduling},{"contract",spec}};
        if(streams && !cycle_targets.empty()) {
            Json selected=Json::array();
            const auto owner_id=owner.at("step_id").get<std::string>();
            for(const auto& target:cycle_targets) {
                const auto& members=target.at("steps");
                if(std::find(members.begin(),members.end(),owner_id)!=members.end()) selected.push_back(target);
            }
            if(!selected.empty()) params["__replica_policy"]["cycle_targets"]=std::move(selected);
        }
        owner["params"]=std::move(params);
    }
    for(const auto& target:cycle_targets) {
        bool selected=false;
        for(const auto& id:target["steps"])if(replica_owners.count(id.get<std::string>())) {
            for(const auto& owner:expanded["steps"])if(owner.value("step_id",std::string())==id.get<std::string>() &&
                owner.value("params",Json::object()).value("__replica_policy",Json::object()).value("scheduling",Json::object()).contains("stream"))selected=true;
        }
        require(selected,"cycle target requires at least one enabled replica Stream service");
    }
    for(const auto& call:expanded["steps"])if(call.is_object() && call.value("action",std::string())==call_action) {
        const auto params=call.value("params",Json::object());
        const auto service=params.value("service",std::string());
        if(replica_owners.count(service)) {
            require(!stream_only_owners.count(service),"service calls require serve(request, context): "+service);
            require(!call.contains("devices") && !call.contains("__devices") && !params.contains("__devices") && !params.contains("__device_grants"),
                "scheduled compute service calls cannot carry device grants");
            for(const auto* direction:{"inputs","outputs","waits","emits"})
                require(!call.contains(direction) || call[direction].empty(),"scheduled calls use request/result bindings instead of Stream or signal ports");
        }
        if(affinity_owners.count(service))
            require(params.contains("affinity_key"),"scheduled affinity service calls require affinity_key");
    }
}

void validate_task_services(const Json& expanded,
        const std::function<Json(const std::string&)>& lookup) {
    if (!expanded.is_object() || !expanded.contains("steps")) return;
    std::map<std::string,r2r::core::PrimitiveSpec> call_specs;
    for(const auto& owner:expanded["steps"])if(owner.is_object() && owner.contains("params") && owner["params"].is_object() && owner["params"].value("__requires_serve",false)) {
        auto action=owner.value("action",std::string());
        if(action.find('@')==std::string::npos && owner.contains("requires") && owner["requires"].is_object() && owner["requires"].value("version",Json()).is_string())
            action=r2r::core::primitive_reference(action,owner["requires"]["version"].get<std::string>());
        const auto spec=lookup?lookup(action):Json();
        if(spec.is_object() && spec.value("spec_declared",false))
            call_specs.emplace(owner.at("step_id").get<std::string>(),r2r::core::PrimitiveSpec::from_json(spec));
    }
    for(const auto& call:expanded["steps"])if(call.is_object() && call.value("action",std::string())==call_action) {
        const auto params=call.value("params",Json::object());
        if(!params.is_object())continue;
        const auto owner=params.value("service",std::string());
        if(call_specs.count(owner) && params.value("__call_interface",std::string("serve"))!="arbitrate")
            (void)r2r::core::normalize_primitive_request(call_specs.at(owner),params.value("request",Json::object()),false,true);
    }
    for (const auto& step : expanded["steps"]) {
        if (!step.contains("params")) continue;
        const bool arbitrate=step["params"].value("__requires_arbitrate",false);
        if (!arbitrate && !step["params"].value("__requires_serve", false)) continue;
        auto action = step.at("action").get<std::string>();
        if(action.find('@')==std::string::npos && step.contains("requires") && step["requires"].is_object() && step["requires"].value("version",Json()).is_string())
            action=r2r::core::primitive_reference(action,step["requires"]["version"].get<std::string>());
        const auto spec = lookup ? lookup(action) : Json();
        require(spec.is_object(), "service primitive not found: " + action);
        // Offline stub catalogs cannot import Python; runtime checks again.
        if (!spec.value("spec_declared", false)) continue;
        if(arbitrate) require(spec.value("supports_arbitration",false) && (spec.value("lang", "")=="python" || spec.value("lang", "")=="cpp") &&
            (spec.value("arbitration_protocol", "")=="r2r.arbitration.v1" || spec.value("arbitration_protocol", "")=="r2r.arbitration.v2"), "primitive must implement arbitrate(event, context): "+action);
        if (!step["params"].value("__requires_serve",false)) continue;
        require(spec.value("supports_service", false) && (spec.value("lang", "") == "python" || spec.value("lang", "") == "cpp") &&
                spec.value("operation_protocol", "") == "r2r.operation.v1",
                "service primitive must implement serve(request, context): " + action);
    }
}

TaskControl::TaskControl(Publish publish, Notify notify, Observation observation, Interrupt interrupt, DeviceTerminal device_terminal)
    : device_terminal_(std::move(device_terminal)), publish_(std::move(publish)), notify_(std::move(notify)), observation_(std::move(observation)), interrupt_(std::move(interrupt)) {}
void TaskControl::register_step(const std::string& sid, const std::string& step, const Json& params) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& ptr = sessions_[sid];
    if (!ptr) ptr = std::make_shared<Session>();
    if (!ptr->closed) {
        ptr->steps[step] = params.is_null()?Json::object():params;
        if(params.is_object() && params.value("__scope_exit",false)) {
            auto& scope=ptr->scopes[step];
            scope.when=params.at("when");scope.members=params.at("members").get<std::vector<std::string>>();
            scope.timeout_ms=params.value("stop_timeout_ms",5000);
        }
    }
}
void TaskControl::register_execution(const std::string& sid,const std::string& step,
                                     const std::shared_ptr<std::atomic<bool>>& flag) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it=sessions_.find(sid);if(it==sessions_.end() || it->second->closed)return;
    auto& execution=it->second->executions[step];execution.cancelled=flag;
    if(execution.interrupted && flag)flag->store(true);
}
void TaskControl::composition_stop(const std::string& sid,const std::string& step,bool confirmed) {
    std::lock_guard<std::mutex> lock(mutex_);auto it=sessions_.find(sid);if(it!=sessions_.end())it->second->executions[step].composition_confirmed=confirmed;
}
bool TaskControl::begin_execution(const std::string& sid,const std::string& step) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it=sessions_.find(sid);if(it==sessions_.end() || it->second->closed)return false;
    // Existing ordinary-step recovery keeps its original activation behavior.
    // Only guarded phase members have this single-admission contract.
    const auto& params=it->second->steps.at(step);
    if(!params.contains("__scope") && !params.contains("__devices") && !params.value("__dynamic_remote_v1",false) && !params.value("__coordinator_terminal_v2",false))return true;
    auto& e=it->second->executions[step];
    if(e.interrupted || e.terminal)return false;
    if(e.started)return false;
    e.started=true;return true;
}
TaskControl::Json TaskControl::service_availability(const std::string& sid,const std::set<std::string>& owners) {
    std::lock_guard<std::mutex> lock(mutex_);Json result=Json::object();auto session=sessions_.find(sid);
    for(const auto& owner:owners) {
        Json value={{"status","UNKNOWN"},{"instance_id",nullptr},{"generation",nullptr}};
        if(session!=sessions_.end()) {
            auto service=session->second->services.find(owner);
            if(service!=session->second->services.end() && service->second.ready.is_object() && Clock::now()-service->second.seen<=std::chrono::seconds(3)) {
                value["status"]=service->second.busy || !service->second.waiting.empty()?"WAITING":"AVAILABLE";
                value["instance_id"]=service->second.ready.value("instance_id",Json());
                value["generation"]=service->second.ready.value("generation",Json());
            }
        }
        result[owner]=value;
    }
    return result;
}
bool TaskControl::service_pending(const std::string& sid,const std::string& step) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto session=sessions_.find(sid);if(session==sessions_.end())return true;
    const auto& params=session->second->steps.at(step);
    const auto& service=session->second->services[params.at("service").get<std::string>()];
    return service.request==step && service.result.is_null();
}
TaskControl::Json TaskControl::finish_device_service(const std::string& sid,const std::string& step) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it=device_requests_.find({sid,step});
    if(it==device_requests_.end())return nullptr; // never submitted, or already consumed
    if(!it->second.terminal.is_null()) {
        auto terminal=it->second.terminal;device_requests_.erase(it);return terminal;
    }
    it->second.detached=true;
    return nullptr;
}
bool TaskControl::query_device_service(const std::string& sid,const std::string& step) {
    Json query;std::string topic;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it=device_requests_.find({sid,step});
        if(it==device_requests_.end() || !it->second.detached)return false;
        const auto& request=it->second;
        query={{"schema_version","r2r.service.control.v1"},{"session_id",sid},{"service_id",request.owner},
            {"instance_id",request.instance},{"request_id",step},{"command","query"}};
        topic="r2r/pubsub/operations/"+sid+"/task_services/control/"+request.owner;
    }
    publish_(topic,query); // Reads the original instance's settled history only.
    return true;
}
bool TaskControl::confirmed_stop(const Json& data,const std::string& activation) {
    if(!data.is_object() || !data.contains("stop_receipt"))return false;
    const auto& receipt=data["stop_receipt"];
    if(!receipt.is_object())return false;
    for(const auto& item:receipt.items())
        if(item.key()!="schema_version" && item.key()!="activation_id" && item.key()!="stopped" && item.key()!="evidence" && item.key()!="grants")return false;
    return receipt.value("schema_version",Json())=="r2r.stop.v1" && receipt.value("activation_id",Json())==activation &&
        receipt.value("stopped",Json())==true && (!receipt.contains("evidence") || receipt["evidence"].is_object());
}
bool TaskControl::complete_execution(const std::string& sid,const std::string& step,const Json& data,bool killed,bool not_started,bool succeeded) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it=sessions_.find(sid);if(it==sessions_.end() || it->second->closed)return false;
    auto& session=*it->second;auto& e=session.executions[step];if(e.terminal)return e.interrupted;
    e.terminal=true;
    if(not_started)e.effect_started=false;
    e.failed=e.started && !succeeded && !e.interrupted;
    const auto& p=session.steps.at(step);
    e.confirmed=!killed && (!e.started || !e.effect_started || p.value("__stop_confirmation","")=="return" || confirmed_stop(data,sid+"/"+step));
    if(p.contains("__composition"))e.confirmed=e.confirmed && e.composition_confirmed;
    if(p.contains("service")) {
        const auto& service=session.services[p["service"].get<std::string>()];
        if(e.effect_started && service.request==step && service.result.is_null())e.confirmed=false;
    }
    changed_.notify_all();return e.interrupted;
}
void TaskControl::publish_execution(const std::string& sid,const std::string& step) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it=sessions_.find(sid);
    if(it!=sessions_.end()) {
        auto& e=it->second->executions[step];
        if(!e.published) {e.published=true;e.published_at=Clock::now();}
    }
    changed_.notify_all();
}
void TaskControl::interrupt_executions(const std::string& sid,const std::vector<std::string>& steps) {
    std::lock_guard<std::mutex> lock(mutex_);auto it=sessions_.find(sid);if(it==sessions_.end())return;
    for(const auto& step:steps) {auto& e=it->second->executions[step];e.interrupted=true;if(e.cancelled)e.cancelled->store(true);}
    changed_.notify_all();
}
TaskControl::Json TaskControl::execution_state(const std::string& sid,const std::string& step) {
    std::lock_guard<std::mutex> lock(mutex_);auto it=sessions_.find(sid);if(it==sessions_.end())return Json();
    auto e=it->second->executions.find(step);if(e==it->second->executions.end())return Json();
    return {{"terminal",e->second.terminal},{"published",e->second.published},{"confirmed",e->second.confirmed},
        {"started",e->second.started},{"effect_started",e->second.effect_started},{"failed",e->second.failed},{"interrupted",e->second.interrupted}};
}
bool TaskControl::scope_cancelled(const std::string& sid,const std::string& step) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it=sessions_.find(sid);return it!=sessions_.end() && it->second->executions[step].interrupted && !it->second->executions[step].terminal;
}
ExecutionResult TaskControl::scope_exit(const std::string& sid,const std::string& step,const Json&,
                                       const std::shared_ptr<std::atomic<bool>>& cancelled) {
    std::unique_lock<std::mutex> lock(mutex_);auto ptr=sessions_.at(sid);auto& scope=ptr->scopes.at(step);
    for(;;) {
        if(ptr->closed || (cancelled && cancelled->load()))return ExecutionResult::error("scope exit cancelled");
        bool done=true, safe=true;
        Json unknown=Json::array();
        for(const auto& member:scope.members) {
            auto& e=ptr->executions[member];
            done&=e.terminal && e.published;
            if(e.failed && e.published) {
                scope.closed=true;
                return ExecutionResult::error("phase member failed; continuation blocked: "+member);
            }
            const bool stopped=e.terminal && (!e.interrupted || (e.confirmed && e.published && e.published_at<=scope.deadline));
            safe&=stopped;
            if(!stopped)unknown.push_back(member);
        }
        if(done && (!scope.interrupted || safe)) {
            scope.closed=true;
            ExecutionResult out;out.success=true;out.data={{"outcome",scope.interrupted?"INTERRUPTED":"COMPLETED"}};
            return out;
        }
        if(scope.interrupted && Clock::now()>=scope.deadline) {
            scope.closed=true;
            auto out=ExecutionResult::error("phase stop outcome UNKNOWN; action confirmation required");
            out.data={{"outcome","UNKNOWN"},{"unconfirmed_steps",unknown}};return out;
        }
        changed_.wait_for(lock,std::chrono::milliseconds(10));
    }
}
void TaskControl::close_session(const std::string& sid) {
    replicas_.close(sid);
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(sid);
    if (it != sessions_.end()) {
        it->second->closed = true;
        sessions_.erase(it); // active calls retain a shared owner until they return
    }
    changed_.notify_all();
}
void TaskControl::shutdown() {
    replicas_.shutdown();
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [id, session] : sessions_) session->closed = true;
    changed_.notify_all();
}
void TaskControl::signal(const std::string& sid, const std::string& step, const std::string& name, const Json& data, const std::string& event_id) {
    std::vector<std::string> refs;
    std::vector<std::string> aliases;
    std::vector<std::string> interrupted;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(sid);
        if (it == sessions_.end() || it->second->closed || !it->second->steps.count(step)) return;
        auto& s = *it->second;
        if (!event_id.empty()) {
            if (!s.seen_events.insert(event_id).second) return;
            s.seen_order.push_back(event_id);
            if (s.seen_order.size() > 4096) { s.seen_events.erase(s.seen_order.front()); s.seen_order.pop_front(); }
        }
        const auto& params = s.steps.at(step);
        auto execution=s.executions.find(step);
        if(params.contains("__devices")) {
            const auto mappings=params.value("__port_mappings__",Json::object()).value("emits",Json::object());
            bool success=name=="__success__" || name=="result" || name=="__selection__";
            if(mappings.contains("__success__") && mappings["__success__"]==name)success=true;
            // Device completion comes from the scheduler after durable receipt
            // validation, never from an early primitive lifecycle signal.
            if(success && !s.results.count(step))return;
            if(name=="__settled__" && (execution==s.executions.end() || !execution->second.terminal))return;
        }
        if(execution!=s.executions.end() && execution->second.interrupted && name!="__settled__")return;
        const bool watch=params.value("__control_action",std::string())==watch_action;
        if(watch && (name=="state" || name=="match" || name=="no_match" || name=="uncertain") &&
           s.facts.count(step+".__closed__"))return;
        if(watch && name=="__closed__") {
            const auto mappings=params.value("__port_mappings__",Json::object()).value("emits",Json::object());
            for(const auto* port:{"match","no_match","uncertain"})if(!s.facts.count(step+"."+port)) {
                refs.push_back(step+"."+port+"#UNSELECTED");
                if(mappings.contains(port))refs.push_back(mappings[port].get<std::string>()+"#UNSELECTED");
            }
        }
        // Generic result-discriminated branches and built-in verdicts share
        // the same selected/unselected contract.
        if (params.contains("__branches") && params["__branches"]["cases"].contains(name)) {
            auto result=s.results.find(step);
            if(result==s.results.end() || selected_task_branch(params["__branches"],result->second)!=name) return;
        }
        if (name == "__selection__") {
            std::vector<std::string> ports;
            std::string selected;
            if(params.contains("__branches")) {
                selected=selected_task_branch(params["__branches"],data);
                for(const auto& item:params["__branches"]["cases"].items())ports.push_back(item.key());
            } else if(params.contains("__control_action") && (params["__control_action"]==call_action || params["__control_action"]==gate_action)) {
                ports=params["__control_action"]==gate_action ?
                    std::vector<std::string>{"passed","rejected","unknown"} :
                    std::vector<std::string>{"match","no_match","uncertain"};
                selected=data.is_object()?data.value("verdict", ""):"";
            }
            // Continuous observers have many state transitions. Only terminal
            // closure can make a never-emitted port impossible for this Task.
            if (std::find(ports.begin(), ports.end(), selected) != ports.end()) {
                const auto mappings=params.value("__port_mappings__",Json::object()).value("emits",Json::object());
                for(const auto& port:ports)if(port!=selected) {
                    refs.push_back(step+"."+port+"#UNSELECTED");
                    if(mappings.contains(port))refs.push_back(mappings[port].get<std::string>()+"#UNSELECTED");
                }
            }
        }
        refs.push_back(step + "." + name);
        if (params.contains("__port_mappings__")) {
            const auto mappings = params["__port_mappings__"].value("emits", Json::object());
            if (mappings.contains(name) && mappings[name].is_string()) {
                const auto alias = mappings[name].get<std::string>();
                refs.push_back(alias);
                if (alias != name) aliases.push_back(alias);
            }
            // Older workers publish the mapped alias. Also restore its local port.
            for (const auto& m : mappings.items()) if (m.value() == name) refs.push_back(step + "." + m.key());
        }
        if (s.facts.size() + refs.size() > 16384) return;
        const auto now = Clock::now(); const auto sequence = ++s.sequence;
        Fact fact{data, now, sequence};
        for (const auto& ref : refs) s.facts[ref] = fact;
        s.history.push_back({refs, fact});
        if (s.history.size() > 4096) s.history.pop_front();
        for(auto& [id,scope]:s.scopes) {
            if(!scope.armed || scope.closed || scope.interrupted || std::find(refs.begin(),refs.end(),scope.when)==refs.end())continue;
            // Admission and cancellation share this lock. A dispatched but not
            // admitted invocation cannot cross the stop boundary.
            scope.interrupted=true;scope.deadline=now+std::chrono::milliseconds(scope.timeout_ms);
            for(const auto& member:scope.members) {
                auto& execution=s.executions[member];
                if(execution.terminal)continue;
                execution.interrupted=true;
                if(execution.cancelled)execution.cancelled->store(true);
                interrupted.push_back(member);
            }
        }
    }
    if(!interrupted.empty() && interrupt_)interrupt_(sid,interrupted);
    for (const auto& alias : aliases) {
        auto wire = r2r::core::signal_wire(sid, step, alias, data);
        if (!event_id.empty()) wire["event_id"] = event_id;
        publish_("r2r/signal/"+sid+"/"+step+"/"+alias, wire);
    }
    changed_.notify_all();
    for (const auto& ref : refs) notify_(task_signal_key(sid, ref));
}
void TaskControl::emit(const std::string& sid, const std::string& step, const std::string& name, const Json& data) {
    const auto wire=r2r::core::signal_wire(sid,step,name,data);
    // Commit the local snapshot before waking dependants. The transport copy
    // carries the same event id and therefore cannot refresh TTL a second time.
    signal(sid,step,name,data,wire.at("event_id").get<std::string>());
    publish_("r2r/signal/" + sid + "/" + step + "/" + name, wire);
}
void TaskControl::record_result(const std::string& sid, const std::string& step, const Json& result) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it=sessions_.find(sid);
    if(it!=sessions_.end() && !it->second->closed && it->second->steps.count(step))
        it->second->results.emplace(step,result); // settled results are immutable
}
std::optional<TaskControl::Json> TaskControl::step_result(const std::string& sid, const std::string& step) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(sid);
    if (it == sessions_.end() || it->second->closed) return std::nullopt;
    auto result = it->second->results.find(step);
    if (result == it->second->results.end()) return std::nullopt;
    return result->second;
}
TaskControl::Json TaskControl::bind(const std::string& sid, const std::string& step, const Json& params,
                                   const Json& committed_results) {
    Json roots;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it=sessions_.find(sid);
        if(it==sessions_.end() || it->second->closed)throw std::invalid_argument("task binding session closed");
        roots={{"input",params.value("__task_input",Json::object())},
               {"context",params.value("__task_context",Json::object())},
               {"activation",params.value("__activation",Json{{"scope_id","task"},{"round",1},{"step_id",step}})},{"steps",Json::object()}};
        roots["sources"]=params.value("__composition_sources",Json::object());
        roots["request"]=params.value("__composition_request",Json::object());
        roots["event"]=params.value("__composition_event",Json::object());
        roots["activation"]["session_id"]=sid;
        roots["activation"]["activation_id"]=sid+"/"+step;
        for(const auto& item:it->second->results)roots["steps"][item.first]={{"result",item.second}};
    }
    for (const auto& item : committed_results.items()) roots["steps"][item.key()] = {{"result", item.value()}};
    auto invocation=params.value("__invocation",Json::object());
    invocation["invocation_id"]=sid+"/"+step;
    if(!invocation.contains("parent_id"))invocation["parent_id"]="";
    if(!invocation.contains("batch_id")) {
        const auto scope=roots["activation"].value("scope_id",std::string("task"));
        invocation["batch_id"]=scope=="task"?sid+"/task":sid+"/"+scope+"/"+std::to_string(roots["activation"].value("round",1));
    }
    roots["invocation"]=invocation;
    if(params.value("__resolve_context",false))roots["context"]=bind_task_value(roots["context"],roots);
    Json result=params;
    result["__invocation"]=invocation;
    for(const auto& item:params.items())if(item.key().rfind("__",0)!=0)result[item.key()]=bind_task_value(item.value(),roots);
    if(params.contains("__projection")) {
        result["__projection"]=bind_task_value(params["__projection"],roots);
        if(params.contains("__projection_schema"))result["__projection"]=r2r::core::normalize_request_value(result["__projection"],params["__projection_schema"]);
        if(params.contains("__result_channels"))r2r::core::validate_flow_result({{"result_channels",params["__result_channels"]}},result["__projection"]);
    }
    if(params.contains("__activation"))result["__activation"]=roots["activation"];
    return result;
}
void TaskControl::service_event(const Json& event) {
    replicas_.event(event);
    if (!event.is_object() || event.value("schema_version", "") != "r2r.operation.v1") return;
    std::unique_lock<std::mutex> lock(mutex_);
    const auto sid=event.value("session_id", "");
    const auto id=event.value("service_id", "");
    const auto status=event.value("status", "");
    const bool terminal=status=="OPERATION_COMPLETED" || status=="OPERATION_FAILED" ||
        status=="OPERATION_CANCELLED" || status=="REJECTED";
    const auto key=std::make_pair(sid,event.value("request_id", ""));
    auto pending=device_requests_.find(key);
    bool deliver=false;
    DeviceRequest completion;
    if(terminal && pending!=device_requests_.end() && pending->second.owner==id &&
       pending->second.instance==event.value("instance_id", "") && event.value("operation_id", "")==key.second) {
        auto& request=pending->second;
        if(request.terminal.is_null())request.terminal=event; // first terminal is immutable
        if(request.detached && !request.processing && device_terminal_) {
            request.processing=true;completion=request;deliver=true;
        }
    }
    auto it=sessions_.find(sid);
    if(it!=sessions_.end() && !it->second->closed && it->second->steps.count(id)) {
        auto& service=it->second->services[id];
        if(status=="READY" && event.contains("instance_id") && event["instance_id"].is_string() && !event["instance_id"].get<std::string>().empty()) {
            if(service.ready.is_null() || service.ready.value("instance_id", "")==event["instance_id"]) {
                service.ready=event;service.seen=Clock::now();
            }
        } else if(terminal && service.busy && service.result.is_null() && !service.request.empty() &&
                  key.second==service.request && event.value("operation_id", "")==service.request &&
                  service.ready.is_object() && event.value("instance_id", "")==service.ready.value("instance_id", "")) {
            service.result=event;service.result_seen=Clock::now();
        } else if((status=="FAULT" || status=="STOPPED" || status=="INITIALIZING") && service.ready.is_object() &&
                  event.value("instance_id", "")==service.ready.value("instance_id", "")) service.ready=Json();
    }
    changed_.notify_all();
    if(!deliver)return;
    lock.unlock(); // Ledger, journal and transport callbacks may reenter TaskControl.
    try {
        device_terminal_(sid,key.second,completion.grants,completion.terminal);
    } catch(...) {
        lock.lock();
        auto retry=device_requests_.find(key);
        if(retry!=device_requests_.end())retry->second.processing=false;
        throw; // A duplicate/history query may retry a failed ledger write.
    }
    lock.lock();device_requests_.erase(key);
}
ExecutionResult TaskControl::run(const std::string& action, const std::string& sid, const std::string& step,
    const Json& params, const std::shared_ptr<std::atomic<bool>>& cancelled) {
    try {
        if(action=="R2R.Control.Barrier") {
            if(params.value("__flow_fail_on_error",false))for(const auto& child:params.at("__flow_members")) {
                auto state=execution_state(sid,child.get<std::string>());
                if(state.value("failed",false) || state.value("interrupted",false))return ExecutionResult::error("flow child did not succeed: "+child.get<std::string>());
            }
            if(params.contains("__scope_enter")) {
                std::lock_guard<std::mutex> lock(mutex_);
                sessions_.at(sid)->scopes.at(params.at("__scope_enter").get<std::string>()).armed=true;
            }
            if(params.contains("__projection"))return ExecutionResult::ok("projected",params["__projection"]);
            ExecutionResult result;result.success=!(cancelled && cancelled->load());result.data=params;
            return result;
        }
        if(action=="R2R.Control.CompositeCall") {
            if(!composite_)throw std::runtime_error("composite executor unavailable");
            return composite_(sid,step,params,cancelled);
        }
        if(action=="R2R.Control.ScopeExit")return scope_exit(sid,step,params,cancelled);
        if(action==watch_action)return watch(sid,step,params,cancelled);
        return action == call_action ? call(sid, step, params, cancelled) : gate(sid, step, params, cancelled);
    } catch (const std::exception& e) {
        return ExecutionResult::error(std::string("task control failure: ") + e.what());
    }
}
ExecutionResult TaskControl::call(const std::string& sid,const std::string& step,const Json& params,
        const std::shared_ptr<std::atomic<bool>>& cancelled) {
    if(replicas_.contains(sid,params.at("service").get<std::string>()))
        return replicas_.invoke(sid,step,params,cancelled,[&](const Json& routed) {return call_single(sid,step,routed,cancelled);});
    return call_single(sid,step,params,cancelled);
}
ExecutionResult TaskControl::call_single(const std::string& sid, const std::string& step, const Json& p,
                                 const std::shared_ptr<std::atomic<bool>>& cancelled) {
    if (!p.contains("request") || !p["request"].is_object()) {
        auto out = ExecutionResult::error("bound service request must be an object");
        out.not_started = true; return out;
    }
    const auto owner = p.at("service").get<std::string>();
    const auto deadline = Clock::now() + std::chrono::milliseconds(p.value("request_timeout_ms", 30000));
    std::unique_lock<std::mutex> lock(mutex_);
    auto session_ptr = sessions_.at(sid);
    auto& session = *session_ptr; auto& service = session.services[owner];
    if(p.contains("__scope") || p.contains("__devices"))session.executions[step].effect_started=false;
    if (service.waiting.size() >= 64) {
        auto out=ExecutionResult::error("service request queue full");out.not_started=true;return out;
    }
    if (service.request == step || std::find(service.waiting.begin(),service.waiting.end(),step) != service.waiting.end())
        return ExecutionResult::error("duplicate service invocation");
    service.waiting.push_back(step);
    auto stopped = [&] { return session.closed || (cancelled && cancelled->load()); };
    while (!stopped() && Clock::now() < deadline &&
           (service.busy || service.waiting.front() != step || service.ready.is_null() || Clock::now() - service.seen > std::chrono::seconds(3)))
        changed_.wait_for(lock, std::chrono::milliseconds(20));
    service.waiting.erase(std::find(service.waiting.begin(),service.waiting.end(),step));
    changed_.notify_all();
    if (stopped() || Clock::now() >= deadline) {
        if(p.contains("__scope") || p.contains("__devices"))session.executions[step].effect_started=false;
        auto out=ExecutionResult::error("service unavailable or request cancelled before admission");
        out.not_started=true;return out;
    }
    if(p.contains("__device_grants") && device_requests_.size()>=256) {
        auto out=ExecutionResult::error("unresolved device service limit reached");out.not_started=true;return out;
    }
    if(!session.invoked.insert(step).second) return ExecutionResult::error("duplicate service activation; no replay");
    // A step runs once per task session. Repeated wire deliveries never create a
    // new request; ambiguous outcomes are never automatically resubmitted.
    const auto request_id = step;
    service.busy = true; service.request = request_id; service.result = Json();
    const auto instance = service.ready.at("instance_id");
    const auto generation = p.value("__debug_trace",false)?service.ready.value("generation",Json()):Json();
    Json request = {{"schema_version", "r2r.operation.v1"}, {"session_id", sid}, {"service_id", owner},
        {"instance_id", instance}, {"operation_id", request_id}, {"request_id", request_id}, {"payload", p.at("request")}};
    if(p.contains("__call_interface"))request["interface"]=p["__call_interface"];
    if(p.contains("__replica_context"))request["replica_context"]=p["__replica_context"];
    if(p.contains("__activation"))request["activation"]=p["__activation"];
    if(p.contains("__invocation"))request["invocation"]=p["__invocation"];
    if(p.contains("__device_grants"))request["device_grants"]=p["__device_grants"];
    if(request.dump().size()>65536) {
        service.busy=false;service.request.clear();changed_.notify_all();
        auto out=ExecutionResult::error("bound service request exceeds control message limit");out.not_started=true;return out;
    }
    if(p.contains("__device_grants")) {
        DeviceRequest pending;pending.owner=owner;pending.instance=instance.get<std::string>();pending.grants=p["__device_grants"];
        device_requests_.emplace(std::make_pair(sid,step),std::move(pending));
    }
    if(p.contains("__scope") || p.contains("__devices"))session.executions[step].effect_started=true;
    lock.unlock();
    if(p.value("__debug_trace",false) && observation_)observation_(sid,step,
        {{"debug_service_admission",true},{"service_id",owner},{"instance_id",instance},
         {"request_id",request_id},{"generation",generation},{"invocation",request.value("invocation",Json())}});
    publish_("r2r/pubsub/operations/" + sid + "/task_services/command/" + owner, request);
    lock.lock();
    while (!stopped() && Clock::now() < deadline && service.result.is_null()) changed_.wait_for(lock, std::chrono::milliseconds(20));
    const bool request_expired=service.result.is_null()?Clock::now()>=deadline:service.result_seen>deadline;
    if (service.result.is_null()) {
        // Keep the service busy on an unknown result; a late terminal receipt
        // can be inspected but a second request must not overtake this one.
        lock.unlock();
        publish_("r2r/pubsub/operations/" + sid + "/task_services/control/" + owner,
            {{"schema_version", "r2r.service.control.v1"}, {"session_id", sid}, {"service_id", owner},
             {"instance_id", instance}, {"request_id", request_id}, {"command", "cancel"}});
        if(!p.contains("__scope") && !p.contains("__devices") && !p.value("__await_cancel_receipt",false))return ExecutionResult::error("service request outcome UNKNOWN; cancellation requested, no replay");
        lock.lock();
        {
            const auto stop_deadline=Clock::now()+std::chrono::milliseconds(p.value("__stop_timeout_ms",5000));
            while(!session.closed && service.result.is_null() && Clock::now()<stop_deadline)
                changed_.wait_for(lock,std::chrono::milliseconds(10));
        }
        if(service.result.is_null())return ExecutionResult::error("service request outcome UNKNOWN; cancellation requested, no replay");
    }
    const auto result = service.result;
    if(request_expired) {
        auto out=ExecutionResult::error("service request deadline exceeded; terminal receipt recorded, no replay");
        out.data=result.value("data",Json::object());out.checkpoint=result.value("checkpoint",Json());return out;
    }
    const bool unconfirmed=(p.contains("__devices") || (p.contains("__scope") && stopped() && p.value("__stop_confirmation","")!="return")) &&
        !confirmed_stop(result.value("data",Json::object()),sid+"/"+step);
    if(!unconfirmed) {service.busy = false; service.request.clear(); changed_.notify_all();}
    if (result.value("status", "") != "OPERATION_COMPLETED") {
        auto message = "service request " + result.value("status", std::string("FAILED"));
        if (result.contains("message") && result["message"].is_string()) {
            const auto detail = result["message"].get<std::string>();
            if (!detail.empty()) message += ": " + detail;
        }
        auto out=ExecutionResult::error(message);
        out.data=result.value("data",Json::object());out.checkpoint=result.value("checkpoint",Json());return out;
    }
    ExecutionResult out; out.success = true; out.message = result.value("message", ""); out.data = result.value("data", Json::object()); out.checkpoint=result.value("checkpoint",Json());
    return out;
}
ExecutionResult TaskControl::gate(const std::string& sid, const std::string&, const Json& p,
                                 const std::shared_ptr<std::atomic<bool>>& cancelled) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(p.value("timeout_ms", 30000));
    std::unique_lock<std::mutex> lock(mutex_);
    auto session_ptr = sessions_.at(sid);
    auto& session = *session_ptr;
    auto facts_snapshot = session.facts;
    uint64_t cursor = session.sequence;
    uint64_t reset_sequence = 0;
    auto evaluate = [&](const auto& facts, Clock::time_point now) {
        std::map<std::string, int> values;
        for (const auto& item : p.at("sources").items()) {
            const auto& source = item.value();
            auto f = facts.find(source.at("signal").template get<std::string>());
            const auto max_age = source.value("max_age_ms", p.value("max_age_ms", 0));
            const bool valid = f != facts.end() && f->second.sequence > reset_sequence &&
                (!max_age || now - f->second.time <= std::chrono::milliseconds(max_age));
            values[item.key()] = !valid ? -1 : p.value("mode", "state") == "event" ? 1 : fact_value(f->second.data, source);
        }
        return values;
    };
    auto stable_since = Clock::time_point{};
    const auto stable = std::chrono::milliseconds(p.value("stable_ms", 0));
    for (;;) {
        if (session.closed || (cancelled && cancelled->load())) return ExecutionResult::error("signal gate cancelled");
        if (p.contains("reset")) {
            auto reset = session.facts.find(p["reset"].get<std::string>());
            if (reset != session.facts.end() && reset->second.sequence > reset_sequence) {
                reset_sequence = reset->second.sequence; stable_since = {};
            }
        }
        const auto now = Clock::now();
        if (!session.history.empty() && session.history.front().fact.sequence > cursor + 1) {
            // Overflow is not evidence of continuous stability.
            stable_since = {}; facts_snapshot = session.facts;
        } else for (const auto& change : session.history) if (change.fact.sequence > cursor) {
            // A source can expire before the next update. A fresh sample must
            // not bridge that unknown interval into a continuous true window.
            if (truth(p.at("rule"), evaluate(facts_snapshot, change.fact.time)) != 1) stable_since = {};
            for (const auto& ref : change.refs) facts_snapshot[ref] = change.fact;
            if (truth(p.at("rule"), evaluate(facts_snapshot, change.fact.time)) != 1) stable_since = {};
        }
        cursor = session.sequence;
        const auto values = evaluate(session.facts, now);
        int value = truth(p.at("rule"), values);
        if (value != 1) stable_since = {};
        else if (stable_since == Clock::time_point{}) stable_since = now;
        const bool passed = value == 1 && now - stable_since >= stable;
        if (passed || (p.value("complete_on", "passed") == "settled" && value == 0) || now >= deadline) {
            Json facts = Json::object();
            for (const auto& [name, v] : values) facts[name] = v < 0 ? Json() : Json(v != 0);
            // A true predicate that did not satisfy its stability window is unknown.
            const auto verdict = passed ? "passed" : value == 0 ? "rejected" : "unknown";
            ExecutionResult result; result.success = true; result.message = "signal gate evaluated";
            result.data = {{"verdict", verdict}, {"facts", facts}, {"timed_out", now >= deadline}};
            return result;
        }
        changed_.wait_for(lock, std::chrono::milliseconds(10));
    }
}
ExecutionResult TaskControl::watch(const std::string& sid, const std::string& step, const Json& p,
                                  const std::shared_ptr<std::atomic<bool>>& cancelled) {
    const auto deadline=Clock::now()+std::chrono::milliseconds(p.value("timeout_ms",3600000));
    const auto stable=std::chrono::milliseconds(p.value("stable_ms",0));
    const auto until=p.at("until").get<std::string>();
    std::unique_lock<std::mutex> lock(mutex_);
    auto session_ptr=sessions_.at(sid);auto& session=*session_ptr;
    auto evaluate=[&](const auto& facts, Clock::time_point now) {
        std::map<std::string,int> values;
        for(const auto& item:p.at("sources").items()) {
            const auto& source=item.value();
            auto fact=facts.find(source.at("signal").template get<std::string>());
            const auto age=source.value("max_age_ms",p.value("max_age_ms",0));
            const bool valid=fact!=facts.end() && (!age || now-fact->second.time<=std::chrono::milliseconds(age));
            values[item.key()]=!valid?-1:p.value("mode","state")=="event"?1:fact_value(fact->second.data,source);
        }
        return values;
    };
    auto facts_snapshot=session.facts;
    uint64_t cursor=session.sequence;
    int candidate=truth(p.at("rule"),evaluate(session.facts,Clock::now()));
    int emitted=p.value("emit_initial",true)?-2:candidate;
    auto candidate_since=Clock::now();
    uint64_t emitted_count=0;
    auto publish_state=[&](int value, const auto& values, bool timed_out) {
        Json facts=Json::object();
        for(const auto& [name,v]:values)facts[name]=v<0?Json():Json(v!=0);
        const auto verdict=value>0?"match":value==0?"no_match":"uncertain";
        Json event={{"verdict",verdict},{"facts",facts},{"sequence",session.sequence},
                    {"activation",p.value("__activation",Json::object())},{"timed_out",timed_out}};
        emitted=value;++emitted_count;
        lock.unlock();
        if(observation_)observation_(sid,step,event);
        emit(sid,step,"state",event);
        emit(sid,step,verdict,event);
        lock.lock();
    };
    for(;;) {
        if(session.closed || (cancelled && cancelled->load()))return ExecutionResult::error("signal watch cancelled");
        const auto now=Clock::now();
        if(session.facts.count(until)) {
            lock.unlock();emit(sid,step,"__closed__",{{"status","STOPPED"}});
            ExecutionResult result;result.success=true;result.message="signal watch stopped at phase exit";
            result.data={{"status","STOPPED"},{"events",emitted_count}};
            return result;
        }
        if(now>=deadline) {
            if(emitted!=-1)publish_state(-1,std::map<std::string,int>{},true);
            lock.unlock();
            // No further match/no_match output is possible after this point.
            emit(sid,step,"__closed__",{{"status","TIMEOUT"}});
            ExecutionResult result;result.success=true;result.message="signal watch timed out";
            result.data={{"status","TIMEOUT"},{"events",emitted_count}};return result;
        }
        if(!session.history.empty() && session.history.front().fact.sequence>cursor+1) {
            candidate_since=now;facts_snapshot=session.facts;
        } else for(const auto& change:session.history)if(change.fact.sequence>cursor) {
            // A transient pulse or an expiry gap must break the debounce window,
            // even if both updates arrived between consecutive evaluations.
            if(truth(p.at("rule"),evaluate(facts_snapshot,change.fact.time))!=candidate)candidate_since=now;
            for(const auto& ref:change.refs)facts_snapshot[ref]=change.fact;
            if(truth(p.at("rule"),evaluate(facts_snapshot,change.fact.time))!=candidate)candidate_since=now;
        }
        cursor=session.sequence;
        const auto values=evaluate(session.facts,now);
        const int current=truth(p.at("rule"),values);
        if(current!=candidate){candidate=current;candidate_since=now;}
        // Invalid or expired evidence becomes unknown immediately. Known states
        // require the configured continuous stability interval before emission.
        const bool settled=current<0 || now-candidate_since>=stable;
        if(current!=emitted && settled) {
            publish_state(current,values,false);
            continue;
        }
        // Polling also detects source expiry without requiring another sample.
        // Do not advance cursor after publishing: samples received while the
        // publish callback released the lock must participate in pulse tracking.
        changed_.wait_until(lock,std::min(deadline,now+std::chrono::milliseconds(10)),[&]{
            return session.closed || session.sequence!=cursor || (cancelled && cancelled->load());
        });
    }
}
} // namespace r2r::collab
