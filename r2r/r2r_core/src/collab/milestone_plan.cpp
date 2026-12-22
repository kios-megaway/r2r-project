#include "r2r/collab/milestone_plan.hpp"
#include <set>
#include <algorithm>
#include <cmath>
#include <regex>
#include <map>
#include <vector>

namespace r2r::collab {
using json = nlohmann::json;
namespace {
void check(bool ok, const std::string& sid, const std::string& message) {
    if (!ok) throw MilestonePlanError(sid, message);
}
void keys(const json& j, const std::set<std::string>& allowed, const std::string& sid) {
    check(j.is_object(), sid, "milestone sections must be objects");
    for (auto it = j.begin(); it != j.end(); ++it)
        check(allowed.count(it.key()), sid, "unsupported milestone field: " + it.key());
}
void duration(const json& j, const char* key, int low, int high, const std::string& sid) {
    if (j.contains(key)) check(j[key].is_number_integer() && j[key] >= low && j[key] <= high,
                               sid, std::string(key) + " out of range");
}
}
json expand_milestones(const json& original, const MilestonePortLookup& lookup) {
    if (!original.is_object() || !original.contains("steps") || !original["steps"].is_array()) return original;
    bool any = false;
    for (const auto& s : original["steps"])
        if (s.is_object() && s.contains("milestone")) any = true;
    if (!any) return original;
    json plan = original, expanded = json::array();
    for (const auto& s : original["steps"]) {
        if (s.is_object()) for (const auto* key : {"waits","depends_on","signals"})
            if (s.contains(key)) check(s[key].dump().find("__ms_action_") == std::string::npos,"","user dependency references reserved milestone internals");
        if (s.is_object() && s.contains("step_id") && s["step_id"].is_string())
            check(s["step_id"].get<std::string>().find("__ms_action_") != 0,
                  s["step_id"], "reserved internal step prefix __ms_action_");
    }
    for (const auto& s : original["steps"]) {
        if (!s.is_object() || !s.contains("milestone")) { expanded.push_back(s); continue; }
        const std::string sid = s.contains("step_id") && s["step_id"].is_string() ? s["step_id"].get<std::string>() : "";
        const auto& m = s["milestone"];
        check(m.is_object(), sid, "milestone must be an object");
        check(!m.contains("enabled") || m["enabled"].is_boolean(), sid, "enabled must be boolean");
        if (!m.value("enabled", true)) { auto off = s; off.erase("milestone"); expanded.push_back(off); continue; }
        check(!sid.empty(), sid, "enabled milestone requires explicit step_id");
        keys(m, {"enabled","inputs","context_inputs","observation","evaluator","criteria","decision","on_fail","on_uncertain","on_error"}, sid);
        // No accidental expansion or hidden control routes in the first version.
        for (const auto* field : {"background","loop","race","role","reinject","re_auction","retry","max_retries","signals","emits","streams"})
            check(!s.contains(field), sid, std::string("milestone does not yet support step field: ") + field);
        check(!original.contains("reinject") || original["reinject"] == false, sid, "milestone does not support task reinject");
        check(s.contains("action") && s["action"].is_string(), sid, "action is required");
        auto evaluator = m.value("evaluator", json::object());
        keys(evaluator, {"primitive", "profile", "timeout_ms", "requires"}, sid);
        const auto evaluator_action = evaluator.value("primitive", json("R2R.VLM.Milestone"));
        check(evaluator_action.is_string() && !evaluator_action.get<std::string>().empty(), sid, "invalid evaluator.primitive");
        check(s["action"] != evaluator_action, sid, "milestone cannot recursively wrap evaluator");
        if(s.contains("outputs")) {
            check(s["outputs"].is_object(),sid,"milestone action outputs must be a Stream mapping");
            for(auto it=s["outputs"].begin();it!=s["outputs"].end();++it) {
                check(it.value().is_string() && !it.value().get<std::string>().empty(),sid,"invalid output tunnel");
                check(lookup && lookup(s["action"],it.key(),false)=="stream",sid,"milestone action supports Stream outputs only, not Blob/RPC forwarding");
                int sources=0;
                for(const auto& candidate:original["steps"])if(candidate.is_object()&&candidate.contains("outputs")&&candidate["outputs"].is_object())
                    for(auto binding=candidate["outputs"].begin();binding!=candidate["outputs"].end();++binding)if(binding.value()==it.value())++sources;
                check(sources==1,sid,"milestone output tunnel requires a unique producer");
                // Live outputs exist before gate verdict. Consumers must already
                // be independently started services; control dependents still wait
                // for logical step success, never raw action success.
                for(const auto& consumer:original["steps"])if(consumer.is_object()&&consumer.contains("inputs")&&consumer["inputs"].is_object())
                    for(auto input=consumer["inputs"].begin();input!=consumer["inputs"].end();++input)if(input.value()==it.value()) {
                        check(consumer.contains("background")&&consumer["background"]==true&&!consumer.contains("waits")&&!consumer.contains("depends_on"),sid,
                              "live milestone output consumers must be independently started background services");
                        check(consumer.contains("action")&&consumer["action"].is_string()&&lookup(consumer["action"],input.key(),true)=="stream",sid,"output consumer must declare Stream input");
                    }
            }
        }

        check(m.contains("inputs"), sid, "milestone.inputs.image is required");
        keys(m["inputs"], {"image"}, sid);
        check(m["inputs"].contains("image") && m["inputs"]["image"].is_string() && !m["inputs"]["image"].get<std::string>().empty(), sid, "image must name an existing stream tunnel");
        const std::string tunnel = m["inputs"]["image"];
        std::string producer;
        int matches = 0;
        for (const auto& source : original["steps"]) {
            if (!source.is_object() || !source.contains("outputs") || !source["outputs"].is_object()) continue;
            for (auto out = source["outputs"].begin(); out != source["outputs"].end(); ++out) {
                if (out.value() != tunnel) continue;
                ++matches;
                check(source.contains("step_id") && source["step_id"].is_string() && source.contains("action") && source["action"].is_string(), sid, "stream producer needs step_id/action");
                producer = source["step_id"];
                check(producer != sid, sid, "milestone cannot observe its own action output");
                check(source.contains("background") && source["background"] == true, sid, "milestone stream producer must be background");
                check(!source.contains("role") && !source.contains("loop") && !source.contains("race"), sid, "expanded stream producers are not supported");
                check(lookup && lookup(source["action"], out.key(), false) == "stream", sid, "milestone source must be a declared stream output (RPC/Blob rejected)");
            }
        }
        check(matches == 1, sid, "milestone image must have exactly one stream producer");
        check(lookup && lookup(evaluator_action, "image", true) == "stream", sid, "stream milestone evaluator capability is unavailable");
        std::string goal_producer;
        if (m.contains("context_inputs")) {
            keys(m["context_inputs"], {"goal"}, sid);
            check(m["context_inputs"].contains("goal") && m["context_inputs"]["goal"].is_string() &&
                  !m["context_inputs"]["goal"].get<std::string>().empty(),sid,"context_inputs.goal must name an existing goal Stream");
            const auto goal_tunnel = m["context_inputs"]["goal"];
            check(s.contains("inputs") && s["inputs"].is_object() && s["inputs"].contains("goal") &&
                  s["inputs"]["goal"] == goal_tunnel,sid,"action and milestone must consume the same goal Stream");
            check(lookup(s["action"],"goal",true)=="stream" && lookup(evaluator_action,"goal",true)=="stream",
                  sid,"action and milestone goal ports must be declared Stream inputs");
            int count = 0;
            for (const auto& source : original["steps"]) {
                if (!source.is_object() || !source.contains("outputs") || !source["outputs"].is_object()) continue;
                for (auto out=source["outputs"].begin(); out!=source["outputs"].end(); ++out) {
                    if (out.value()!=goal_tunnel) continue;
                    ++count;
                    check(source.contains("step_id") && source["step_id"].is_string() && source.contains("action") &&
                          source["action"]=="R2R.FC.Goal.WebSocket" && out.key()=="goal",sid,
                          "goal context requires the single-session R2R.FC.Goal.WebSocket producer");
                    goal_producer=source["step_id"].get<std::string>();
                    check(goal_producer!=sid && source.contains("background") && source["background"]==true &&
                          !source.contains("role") && !source.contains("loop") && !source.contains("race"),sid,
                          "goal producer must be unexpanded background step");
                    check(lookup(source["action"],out.key(),false)=="stream",sid,"goal producer cannot use Blob/RPC");
                }
            }
            check(count==1,sid,"goal context must have exactly one producer");
        }
        auto observation = m.value("observation", json::object());
        keys(observation, {"selection","settle_ms","timeout_ms","max_age_ms"}, sid);
        check(observation.value("selection", json("first_after_action")) == "first_after_action", sid, "only first_after_action selection is supported");
        duration(observation,"settle_ms",0,30000,sid);
        duration(observation,"timeout_ms",1,120000,sid);
        duration(observation,"max_age_ms",1,120000,sid);
        check(!evaluator.contains("profile") || (evaluator["profile"].is_string() &&
              std::regex_match(evaluator["profile"].get<std::string>(), std::regex("[A-Za-z0-9_-]{1,64}"))), sid, "invalid evaluator.profile");
        duration(evaluator,"timeout_ms",1,120000,sid);
        check(m.contains("criteria") && m["criteria"].is_array() && !m["criteria"].empty() && m["criteria"].size() <= 20, sid, "criteria requires 1..20 items");
        std::set<std::string> ids;
        for (const auto& c : m["criteria"]) {
            keys(c,{"id","description"},sid);
            check(c.contains("id") && c["id"].is_string() && c.contains("description") && c["description"].is_string(),sid,"criterion requires id/description");
            std::string id = c["id"], desc = c["description"];
            check(std::regex_match(id,std::regex("[A-Za-z0-9_-]{1,64}")) && ids.insert(id).second && desc.find_first_not_of(" \t\r\n") != std::string::npos && std::count_if(desc.begin(), desc.end(), [](unsigned char c) { return (c & 0xc0) != 0x80; }) <= 2000,sid,"invalid/duplicate criterion");
        }
        auto decision = m.value("decision",json::object());
        keys(decision,{"aggregation","min_confidence"},sid);
        check(decision.value("aggregation",json("all")) == "all",sid,"only all aggregation is supported");
        if (decision.contains("min_confidence")) check(decision["min_confidence"].is_number() && decision["min_confidence"] >= 0 && decision["min_confidence"] <= 1,sid,"invalid min_confidence");
        for (const auto* k : {"on_fail","on_uncertain","on_error"})
            check(m.value(k,json("fail")) == "fail" || m.value(k,json("fail")) == "continue",sid,std::string(k)+" supports fail/continue only");
        // Rename only action execution. The public ID belongs to the gate, so all
        // existing downstream start dependencies wait for policy resolution.
        const std::string internal = "__ms_action_" + sid;
        json action = s; action.erase("milestone"); action["step_id"] = internal;
        json gate = {{"step_id",sid},{"action",evaluator_action},
                     {"inputs",m["inputs"]},{"waits",{{"start",{{"and",json::array({internal,producer})}}}}},
                     {"params",{{"logical_step_id",sid},{"milestone",m}}}};
        if (evaluator.contains("requires")) gate["requires"] = evaluator["requires"];
        if (gate["params"]["milestone"].contains("evaluator")) {
            gate["params"]["milestone"]["evaluator"].erase("requires");
            gate["params"]["milestone"]["evaluator"].erase("primitive");
        }
        if(s.contains("params") && s["params"].contains("__foreach_goal"))
            gate["params"]["__foreach_goal"]=s["params"]["__foreach_goal"];
        if (!goal_producer.empty()) {
            gate["inputs"]["goal"] = m["context_inputs"]["goal"];
            gate["waits"]["start"]["and"].push_back(goal_producer);
        }
        expanded.push_back(action); expanded.push_back(gate);
    }
    // The legacy validator indexes depends_on only, not waits. Validate the
    // lowered start graph here as well; otherwise action -> next -> gate cycles
    // silently pass validation. Custom signal/control routes are out of v1 scope.
    bool enabled = expanded.size() != original["steps"].size();
    if (enabled) {
        std::set<std::string> ids;
        std::map<std::string, std::vector<std::string>> deps;
        for (const auto& s : expanded) {
            check(s.is_object() && s.contains("step_id") && s["step_id"].is_string(), "", "milestone plans require explicit step IDs");
            std::string id = s["step_id"];
            check(ids.insert(id).second, id, "duplicate step_id");
        }
        std::function<void(const json&, const std::string&)> collect = [&](const json& node, const std::string& owner) {
            if (node.is_string()) {
                std::string ref = node;
                check(ids.count(ref), owner, "milestone v1 start dependencies must reference a step (no custom signals): " + ref);
                deps[owner].push_back(ref);
            } else if (node.is_array()) {
                check(!node.empty(),owner,"empty dependency expression");
                for (const auto& child : node) collect(child,owner);
            } else if (node.is_object()) {
                check(node.size()==1 && (node.contains("and") || node.contains("or")),owner,"only and/or start dependencies are supported");
                auto value=node.begin().value();
                check(value.is_array(),owner,"and/or requires array"); collect(value,owner);
            } else check(false,owner,"invalid dependency expression");
        };
        for (const auto& s : expanded) {
            std::string id = s["step_id"];
            check(!s.contains("signals"),id,"milestone plans use waits.start, not legacy signals");
            if (s.contains("waits")) {
                keys(s["waits"],{"start"},id);
                if (s["waits"].contains("start")) collect(s["waits"]["start"],id);
            }
            if (s.contains("depends_on")) collect(s["depends_on"],id);
        }
        std::map<std::string,int> color;
        std::function<void(const std::string&)> visit = [&](const std::string& id) {
            check(color[id] != 1,id,"milestone dependency cycle");
            if (color[id] == 2) return;
            color[id]=1;
            for (const auto& d : deps[id]) visit(d);
            color[id]=2;
        };
        for (const auto& id : ids) visit(id);
    }
    plan["steps"] = expanded;
    return plan;
}
}
