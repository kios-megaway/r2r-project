#include <r2r/collab/task_composition.hpp>
#include <r2r/collab/task_data.hpp>
#include "r2r/collab/task_arbitration.hpp"
#include "r2r/collab/task_control.hpp"
#include "r2r/collab/task_goal.hpp"
#include "r2r/collab/flow_asset.hpp"
#include "r2r/collab/operation_observation.hpp"
#include "r2r/collab/foreach_plan.hpp"
#include "r2r/collab/milestone_plan.hpp"
#include "r2r/collab/plan_validator.hpp"
#include "r2r/collab/task_authoring.hpp"
#include "r2r/core/msg_types.hpp"
#include "r2r/core/request_contract.hpp"
#include "r2r/core/cpu_affinity_policy.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>

namespace r2r::collab {

using r2r::core::ArgType;
using r2r::core::PrimitiveCatalog;
using r2r::core::PrimitiveSpec;

nlohmann::json PlanIssue::to_json() const {
    nlohmann::json j;
    j["severity"] = severity;
    j["code"] = code;
    if (!step_id.empty()) j["step_id"] = step_id;
    if (!field.empty()) j["field"] = field;
    j["message"] = message;
    if (!hint.empty()) j["hint"] = hint;
    if (!path.empty()) j["path"] = path;
    if (!expected_type.empty()) j["expected_type"] = expected_type;
    if (!actual_type.empty()) j["actual_type"] = actual_type;
    return j;
}

size_t PlanValidation::error_count() const {
    return static_cast<size_t>(
        std::count_if(issues.begin(), issues.end(),
                      [](const PlanIssue& i) { return i.severity == "error"; }));
}

size_t PlanValidation::warning_count() const {
    return static_cast<size_t>(
        std::count_if(issues.begin(), issues.end(),
                      [](const PlanIssue& i) { return i.severity == "warning"; }));
}

nlohmann::json PlanValidation::to_json() const {
    nlohmann::json j;
    j["valid"] = valid;
    j["error_count"] = error_count();
    j["warning_count"] = warning_count();
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& i : issues) arr.push_back(i.to_json());
    j["issues"] = arr;
    j["used_primitives"] = used_primitives;
    j["coverage"] = coverage;
    if (!review.is_null()) j["review"] = review;
    return j;
}

namespace {

/// Port binding: a step-by-step port attached to a tunnel variable
struct PortBinding {
    std::string step_id;
    std::string port_name;
};

bool contains_task_binding(const nlohmann::json& value) {
    if (value.is_object() && (value.contains("$ref") || value.contains("from"))) return true;
    if (value.is_structured())
        for (const auto& child : value)
            if (contains_task_binding(child)) return true;
    return false;
}

/**
 * @brief parsing inputs/outputs three ways to get "Tunnel Variable → Port bound"
 *
 * It must be fully consistent with the code_io (task_scheduler.cpp:543).
 * If there is no agreement between the two, the examiner will leave out what the compiler rejects (or vice versa), which is worse than not.
 *
 * Three ways:
 *   ["v"] port name = index "0"
 *   {video: "v"} port name = Key "video"
 *   [{port:"video",var:"v"}] port name = "video"
 */
void index_io(const nlohmann::json& io_node, const std::string& step_id, bool is_output,
              std::map<std::string, std::vector<PortBinding>>& out_map,
              std::vector<PlanIssue>& issues, std::set<std::string>* bound_ports = nullptr) {
    const char* dir = is_output ? "outputs" : "inputs";

    const auto bind = [&](const std::string& var, const std::string& port, const std::string& field) {
        if (var.empty()) {
            issues.push_back({"error", "missing-tunnel-var", step_id, field, "缺少隧道变量名", ""});
            return;
        }
        out_map[var].push_back({step_id, port});
        if (bound_ports) bound_ports->insert(port);
    };

    if (io_node.is_array()) {
        for (size_t i = 0; i < io_node.size(); ++i) {
            const auto& item = io_node[i];
            if (item.is_string()) {
                bind(item.get<std::string>(), std::to_string(i), std::string(dir) + "[" + std::to_string(i) + "]");
            } else if (item.is_object()) {
                // Report a non-string port name in advance to avoid an anomaly when the task is compiled using string-based values.
                if (item.contains("port") && !item["port"].is_string()) {
                    issues.push_back({"error", "bad-port-name", step_id,
                                      std::string(dir) + "[" + std::to_string(i) + "].port",
                                      "端口名必须是字符串，当前是 " + std::string(item["port"].type_name()),
                                      "端口名请用非数字的名字（如 \"joints\"）。"
                                      "数字端口名经 YAML->JSON 会变成数字而导致编译期类型错。"});
                    continue;
                }
                // Tunnel variable uses var or varable fields; reports before dispatch if missing.
                std::string var = item.contains("var")      ? item.value("var", "")
                                  : item.contains("variable") ? item.value("variable", "")
                                                              : "";
                if (var.empty()) {
                    std::string hint = "对象写法的键名是 \"var\"（隧道变量名），不是 \"topic\"。";
                    if (item.contains("topic")) {
                        hint = "这里写的是 \"topic\"，但编译器只认 \"var\"。改成 "
                               "{ port: \"...\", var: \"" + item.value("topic", "") + "\" }。";
                    }
                    issues.push_back({"error", "missing-tunnel-var", step_id,
                                      std::string(dir) + "[" + std::to_string(i) + "]",
                                      "缺少隧道变量名 var", hint});
                    continue;
                }
                std::string port = item.contains("port") ? item.value("port", "")
                                                         : std::to_string(i);
                bind(var, port, std::string(dir) + "[" + std::to_string(i) + "]");
            } else {
                issues.push_back({"error", "bad-field-type", step_id,
                                  std::string(dir) + "[" + std::to_string(i) + "]",
                                  "该项类型非法（应为字符串或对象）", ""});
            }
        }
    } else if (io_node.is_object()) {
        for (auto it = io_node.begin(); it != io_node.end(); ++it) {
            if (!it.value().is_string()) {
                issues.push_back({"error", "bad-field-type", step_id,
                                  std::string(dir) + "." + it.key(),
                                  "隧道变量名必须是字符串", ""});
                continue;
            }
            bind(it.value().get<std::string>(), it.key(), std::string(dir) + "." + it.key());
        }
    } else if (!io_node.is_null()) {
        issues.push_back({"error", "bad-field-type", step_id, dir,
                          "应为数组或对象", ""});
    }
}

/// Name of the step to collect leaves from depends_on (support for {and:[...]} / {or:[...]} logical tree)
void collect_deps(const nlohmann::json& node, std::vector<std::string>& out) {
    if (node.is_string()) {
        out.push_back(node.get<std::string>());
    } else if (node.is_array()) {
        for (const auto& x : node) collect_deps(x, out);
    } else if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it) collect_deps(it.value(), out);
    }
}

}  // namespace

PlanValidation validate_plan(const nlohmann::json& original, PrimitiveCatalog& catalog) {
    return validate_plan(original, catalog, false, false);
}

PlanValidation validate_plan(const nlohmann::json& original, PrimitiveCatalog& catalog, bool strict, bool include_review) {
    auto authored = inspect_task_authoring(original, catalog, strict);
    if (authored.error_count()) return authored;
    try {
        verify_flow_plan(original, [&](const std::string& action) {
            auto spec = catalog.describe(action);
            return spec ? spec->to_json() : nlohmann::json();
        });
    } catch (const std::exception& e) {
        PlanValidation rejected;
        rejected.issues.push_back({"error", "invalid-flow-lock", "", "metadata.flow_lock", e.what(), "Regenerate the lock from the intended task and current capabilities."});
        return rejected;
    }

    nlohmann::json source;
    try {
        auto normalized=prepare_composition_instances(normalize_task_data(original),[&](const std::string& action) {
            auto spec=catalog.describe(action);return spec?spec->to_json():nlohmann::json();
        });
        validate_task_compositions(normalized);
        for(const auto& probe:composition_validation_probes(normalized)) {
            auto child=validate_plan(probe,catalog);if(!child.valid)return child;
        }
        if(has_arbitration(original))normalized=arbitration_validation_plan(arbitration_blueprint(original,[&](const std::string& action) {
            auto spec=catalog.describe(action);return spec?spec->to_json():nlohmann::json();
        }));
        source=expand_task_control(expand_task_operations(normalized));
        prepare_replica_services(source, [&](const std::string& action) {
            auto spec = catalog.describe(action);
            return spec ? spec->to_json() : nlohmann::json();
        });
        validate_task_services(source, [&](const std::string& action) {
            auto spec = catalog.describe(action);
            return spec ? spec->to_json() : nlohmann::json();
        });
    }
    catch(const std::exception& e) {
        PlanValidation rejected;
        rejected.issues.push_back({"error","invalid-task-operations","","operations",e.what(),""});return rejected;
    }
    try {
        reject_foreach_internal(source);
        if(has_foreach(source))source=expand_foreach(source);
    } catch(const std::exception& e) {
        PlanValidation rejected;
        rejected.issues.push_back({"error","invalid-foreach","","foreach",e.what(),""});return rejected;
    }
    nlohmann::json plan;
    try {
        plan = expand_milestones(source, [&](const std::string& action, const std::string& port, bool input) {
            auto spec = catalog.describe(action);
            if (spec && spec->spec_declared) for (const auto& p : (input ? spec->inputs : spec->outputs))
                if (p.name == port) return p.method;
            return std::string();
        });
    } catch (const MilestonePlanError& e) {
        PlanValidation rejected;
        rejected.issues.push_back({"error", "invalid-milestone", e.step_id, "milestone", e.what(), ""});
        return rejected;
    } catch (const std::exception&) {
        PlanValidation rejected;
        rejected.issues.push_back({"error", "invalid-milestone", "", "milestone", "Invalid milestone field type", ""});
        return rejected;
    }
    PlanValidation v = std::move(authored);
    v.valid = false;
    auto& issues = v.issues;
    for(const auto& item:arbitration_authoring_issues(original))
        issues.push_back({item["severity"],item["code"],item["step_id"],item["field"],item["message"],item["hint"]});


    auto err = [&](const std::string& code, const std::string& step, const std::string& field,
                   const std::string& msg, const std::string& hint = "") {
        issues.push_back({"error", code, step, field, msg, hint});
    };
    auto warn = [&](const std::string& code, const std::string& step, const std::string& field,
                    const std::string& msg, const std::string& hint = "") {
        issues.push_back({"warning", code, step, field, msg, hint});
    };

    if (!plan.is_object()) {
        err("plan-not-object", "", "", "计划必须是一个 JSON 对象",
            "顶层形如 {\"id\": \"...\", \"steps\": [...]}");
        return v;
    }

    if (!plan.contains("steps") || !plan["steps"].is_array() || plan["steps"].empty()) {
        err("no-steps", "", "steps", "计划缺少非空的 steps 数组",
            "至少要有一个步骤，形如 {\"step_id\":\"s1\",\"action\":\"R2R.Motion.Navigate\"}");
        return v;
    }

    // --- Declared role groups for role reference check--
    std::set<std::string> known_roles;
    if (plan.contains("roles") && plan["roles"].is_array()) {
        for (const auto& r : plan["roles"]) {
            if (!r.is_object()) continue;
            std::string gid = r.value("id", "");
            if (!gid.empty()) known_roles.insert(gid);
            if (r.contains("members") && r["members"].is_array()) {
                for (const auto& m : r["members"]) {
                    if (m.is_object() && !m.value("id", "").empty())
                        known_roles.insert(gid + "." + m.value("id", ""));
                }
            }
        }
    }

    // --- Pass 1: Step-by-step inspection of ---
    std::vector<std::string> step_order;
    std::set<std::string> step_ids;
    std::map<std::string, std::vector<std::string>> deps;      // step -> dependent step
    std::map<std::string, bool> is_background;
    std::map<std::string, std::string> step_action;
    std::map<std::string, std::vector<PortBinding>> producers, consumers;
    std::set<std::string> used_prims;

    for (size_t si = 0; si < plan["steps"].size(); ++si) {
        const auto& sj = plan["steps"][si];
        std::string where = "steps[" + std::to_string(si) + "]";

        if (!sj.is_object()) {
            err("step-not-object", "", where, "步骤必须是对象", "");
            continue;
        }

        // === Sequencing point: first determine sid, then type check, and then take any value ===.
        //
        // The two constraints intersect here:
        //
        // The 1) type check must be before the value<T>(). nlohmann 's value() does not match the type.
        //    Throwing type_error.302 is not a retreat to the default value. The "value first, type later" allows
        //    The calibration machine threw itself out of normality -- and so, background: "yes", what this kind of program got was,
        //    A free copy of inject_plan's catch just bypasses this checker.
        //    This is what you want to provide for a structured error. This is what you find when you use the example of the "protocol field type being wrongly rejected".
        //
        // 2), however, must also have a step_id with a type error. Structured positioning is the full value of this design.
        //    A step_id-empty bad-field-type equals missing location information.
        //
        // sid therefore uses is_string() to refer directly to it (without value()).
        // The type does not match and degrades to steps[N], the location mark.
        bool sid_type_ok = !sj.contains("step_id") || sj["step_id"].is_string();
        std::string sid;
        if (sid_type_ok && sj.contains("step_id")) {
            sid = sj["step_id"].get<std::string>();
        }
        bool sid_missing = sid.empty();
        if (sid_missing) sid = where;  // steps[N], for reporting error.

        bool bg_type_ok = !sj.contains("background") || sj["background"].is_boolean();

        if (!sid_type_ok)
            err("bad-field-type", sid, "step_id", "step_id 必须是字符串", "");
        if (sj.contains("timeout_ms") && !sj["timeout_ms"].is_number_integer())
            err("bad-field-type", sid, "timeout_ms", "timeout_ms 必须是整数（毫秒）", "");
        if (sj.contains("loop") && !sj["loop"].is_number_integer())
            err("bad-field-type", sid, "loop", "loop 必须是整数", "");
        if (!bg_type_ok)
            err("bad-field-type", sid, "background", "background 必须是 true/false",
                "当前是字符串。YAML 里 background: \"true\" 带引号就会变成字符串。");
        bool advanced_execution = false;
        for (const auto* field : {"race", "re_auction"}) {
            if (!sj.contains(field)) continue;
            if (!sj[field].is_boolean())
                err("bad-field-type", sid, field, std::string(field) + " 必须是 true/false");
            else advanced_execution |= sj[field].get<bool>();
        }
        if (advanced_execution) {
            for (const auto* field : {"loop", "retry"})
                if (sj.contains(field))
                    err("single-admission-required", sid, field,
                        "race/re_auction 仅支持单次激活，不能组合 loop/retry");
            if (bg_type_ok && sj.value("background", false))
                err("single-admission-required", sid, "background", "race/re_auction 要求有限执行步骤");
        }
        if (sj.contains("params") && !sj["params"].is_object())
            err("bad-field-type", sid, "params", "params 必须是对象", "");
        for (const auto* field : {"cpu_cores", "cpu_exclude"}) {
            if (!sj.contains(field)) continue;
            try { (void)r2r::core::CpuAffinityPolicy::parse({{field, sj[field]}}); }
            catch (const std::exception& e) { err("invalid-cpu-affinity", sid, field, e.what()); }
        }
        if (sj.contains("params") && sj["params"].is_object()) {
            try { (void)r2r::core::CpuAffinityPolicy::parse(sj["params"], "__"); }
            catch (const std::exception& e) { err("invalid-cpu-affinity", sid, "params", e.what()); }
        }

        // step_id is automatically generated when it is missing, so it is only warning.
        // But without a stable ID, depends_on cannot be quoted or located in the status report.
        if (sid_missing) {
            warn("missing-step-id", sid, "step_id", "步骤没有 step_id",
                 "编译器会自动生成一个，但那样它无法被 depends_on 引用，"
                 "状态上报里也难以定位。建议显式命名。");
        } else if (!step_ids.insert(sid).second) {
            err("duplicate-step-id", sid, "step_id", "step_id 重复: " + sid,
                "depends_on 按 step_id 寻址，重名会让依赖指向不确定的步骤。");
            continue;
        }
        step_order.push_back(sid);

        // --- action ---
        if (!sj.contains("action") || !sj["action"].is_string() ||
            sj["action"].get<std::string>().empty()) {
            err("missing-action", sid, "action", "步骤缺少 action（要调用的原语 ID）",
                "如 \"R2R.Motion.Navigate\"。可用原语见 list_primitives。");
            continue;
        }
        std::string action = sj["action"].get<std::string>();
        step_action[sid] = action;
        used_prims.insert(action);

        // Type checked above. Continue with the default value when type is wrong -- the field itself is misreported,
        // The verification of the remaining fields should not be abandoned as a result.
        is_background[sid] = bg_type_ok && sj.value("background", false);

        // --- Dependency--
        if (sj.contains("depends_on")) {
            std::vector<std::string> d;
            collect_deps(sj["depends_on"], d);
            deps[sid] = d;
        }

        // --- role ---
        if (sj.contains("role") && sj["role"].is_string()) {
            std::string role = sj["role"].get<std::string>();
            if (role != "ANY" && role != "ALL" && !role.empty() && !known_roles.count(role)) {
                err("unknown-role", sid, "role", "role '" + role + "' 未在 roles 段声明",
                     "Declare the role and its requirements in roles, or remove role explicitly.");
            }
        }

        // --- Port ---
        if (sj.contains("outputs")) index_io(sj["outputs"], sid, true, producers, issues);
        std::set<std::string> bound_inputs;
        if (sj.contains("inputs")) index_io(sj["inputs"], sid, false, consumers, issues, &bound_inputs);

        // The cursor field type check has been moved forward to the value (see beginning of this cycle) and is not repeated here.

        // --- Validation of --- by spec
        if (is_task_control(action)) continue;
        std::string resolution_error;
        std::optional<PrimitiveSpec> spec_opt;
        if (action.find('@') == std::string::npos && sj.contains("requires") &&
            sj["requires"].is_object() && sj["requires"].contains("version") &&
            sj["requires"]["version"].is_string()) {
            const auto exact = action + "@" + sj["requires"]["version"].get<std::string>();
            spec_opt = catalog.describe(exact, &resolution_error);
            if (spec_opt) step_action[sid] = exact;
        }
        if (!spec_opt && resolution_error.empty()) {
            spec_opt = catalog.describe(action, &resolution_error);
        }
        if (!resolution_error.empty()) {
            err("invalid-primitive-spec", sid, "action", resolution_error,
                "检查原语声明及所在 Worker 环境的依赖。");
            continue;
        }
        if (!spec_opt) {
            err("unknown-action", sid, "action", "原语不存在: " + action,
                "检查拼写。可用原语见 list_primitives。");
            continue;
        }
        const PrimitiveSpec& spec = *spec_opt;
        try {
            const auto requirements = sj.value("requirements", nlohmann::json::object());
            if (!requirements.is_object()) throw std::invalid_argument("requirements must be an object");
            (void)r2r::core::intersect_robot_models(spec.compatible,
                requirements.contains("robot") ? r2r::core::robot_requirement_models(requirements["robot"]) : std::vector<r2r::core::RobotModel>{});
        } catch (const std::exception& error) {
            const std::string message = error.what();
            err(message.find("robot-model-conflict") == 0 ? "robot-model-conflict" : "invalid-robot-model", sid,
                "requirements.robot", message, "Use vendor or vendor/product and keep task constraints within the primitive contract.");
        }
        if(sj.contains("requires"))try {
            r2r::core::validate_primitive_lock(spec,sj["requires"]);
        } catch(const std::exception& error) {
            const std::string code=error.what();
            err(code=="primitive-version-mismatch" || code=="primitive-contract-mismatch"?code:"invalid-primitive-lock",sid,"requires",error.what(),"");
        }
        if (spec.execution.is_object() && spec.execution.value("retry", std::string("never")) != "safe") {
            auto retries = sj.value("retry", nlohmann::json(0));
            if (retries.is_object()) retries = retries.value("count", nlohmann::json(0));
            const auto params = sj.value("params", nlohmann::json::object());
            const auto internal_retries = params.is_object() ? params.value("retry", nlohmann::json(0)) : nlohmann::json(0);
            if ((retries.is_number() && retries > 0) || (internal_retries.is_number() && internal_retries > 0))
                err("unsafe-retry", sid, "retry", "Primitive execution contract forbids automatic retries", "");
        }


        // The primitive of a spec is not declared to be an existential check.
        // Take schema to reject the legal plan and it's worse than not verifying it.
        // Note: Offline lint does not read spec (no import) in the primitive of Python, which is used in all Python languages
        // Find spec_declared=false. Each one of them issued a undeclared-spec warning. It's noise and misleading.
        // (Current case has caused users to think they didn't write spec, actually lint could not read it offline) - so no more warnings, press silently.
        // Existence check release. Run at depth check `r2r valaidate ' (post daemon import nacec).
        if (!spec.spec_declared) {
            continue;
        }

        for (const auto& port : spec.inputs) {
            if (port.required && !bound_inputs.count(port.name))
                err("missing-required-input", sid, "inputs." + port.name,
                    "缺少必需输入端口 '" + port.name + "' 的绑定",
                    "在步骤 inputs 中将该端口连到生产端或公开输入数据源。");
        }

        // Permanently in the primitive with the background match.
        //
        // Only when ** downstream depends on ** error: in that case, downstream waits for it.
        // SUCCESS signals, and the native language does not appear in the entire task window - symptoms are
        // Quietly stuck, no mistakes, extremely difficult to locate.
        // background:false is reasonable without going downstream. It should not be wrong.
        // Specifically, it is decided to be placed in Pass 2 (know all dependencies first).

        const auto authored_params=sj.value("params",nlohmann::json::object());
        const auto request_channel=authored_params.is_object()?authored_params.value("channel",std::string()):std::string();
        if(!spec.request_schema.is_null() && authored_params.is_object() && request_channel!="task_services" && request_channel!="task_goal" && !authored_params.value("__operation_service",false))try {
            (void)r2r::core::normalize_primitive_request(spec,authored_params,true,true);
        } catch(const std::exception& e) {
            err("request-contract",sid,"params",e.what(),"");
        }

        if(!spec.config_schema.is_null())try {
            const auto config=authored_params.value("config",nlohmann::json::object());
            (void)r2r::core::normalize_request_value(config,spec.config_schema,"config",true);
        } catch(const std::exception& e) {
            err("config-contract",sid,"params.config",e.what(),"");
        }

        // --- Parameter ---
        if (sj.contains("params") && sj["params"].is_object()) {
            const auto& params = sj["params"];

            for (auto it = params.begin(); it != params.end(); ++it) {
                const std::string& key = it.key();
                // __ prefix is an internal field (__reqs/__signals/__tunnels) injected by a compiler.
                // profile is used in competitive bidding and is not an primitive parameter.
                if (key.rfind("__", 0) == 0 || key == "profile") continue;

                if (key == "channel" && (params.value("__requires_serve", false) || params.value("__arbitration_only", false))) continue;
                if (key == "channel" && original.contains("operations")) {
                    bool generated = false;
                    for (const auto& authored : original["steps"])
                        if (authored.value("step_id", nlohmann::json()) == sid &&
                            (!authored.contains("params") || !authored["params"].contains("channel"))) generated = true;
                    if (generated) continue; // Framework binding, not a business parameter to declare.
                }
                if(key=="config" && !spec.config_schema.is_null())continue;
                if(!spec.request_schema.is_null() && spec.request_schema.value("properties",nlohmann::json::object()).contains(key))continue;
                const auto* a = spec.find_arg(key);
                if (!a) {
                    if (spec.request_schema.is_object() && spec.request_schema.value("additionalProperties", nlohmann::json(true)) != false) continue;
                    std::string hint;
                    if (!spec.args.empty()) {
                        hint = "该原语接受的参数：";
                        for (size_t k = 0; k < spec.args.size(); ++k) {
                            if (k) hint += ", ";
                            hint += spec.args[k].name;
                        }
                    }
                    if (strict) err("unknown-arg", sid, "params." + key, "原语 " + action + " 没有参数 " + key, hint);
                    else warn("unknown-arg", sid, "params." + key, "原语 " + action + " 没有参数 " + key, hint);
                    continue;
                }

                // Dynamic bindings are validated after activation resolves the value.
                if (contains_task_binding(it.value())) continue;
                if (!r2r::core::json_matches_arg_type(it.value(), a->type)) {
                    err("arg-type-mismatch", sid, "params." + key,
                        "参数 " + key + " 类型应为 " + r2r::core::arg_type_to_string(a->type) +
                            "，实际是 " + std::string(it.value().type_name()),
                        "");
                    continue;
                }

                if (!a->enum_values.empty() && it.value().is_string()) {
                    std::string val = it.value().get<std::string>();
                    if (std::find(a->enum_values.begin(), a->enum_values.end(), val) ==
                        a->enum_values.end()) {
                        std::string hint = "可选值：";
                        for (size_t k = 0; k < a->enum_values.size(); ++k) {
                            if (k) hint += ", ";
                            hint += a->enum_values[k];
                        }
                        err("arg-not-in-enum", sid, "params." + key,
                            "参数 " + key + " 的值 '" + val + "' 不在允许取值内", hint);
                    }
                }
            }

            for (const auto& a : spec.args) {
                if (a.required && !params.contains(a.name)) {
                    err("missing-required-arg", sid, "params." + a.name,
                        "缺少必填参数 " + a.name,
                        a.summary.empty() ? "" : (a.name + ": " + a.summary));
                }
            }
        } else {
            for (const auto& a : spec.args) {
                if (a.required) {
                    err("missing-required-arg", sid, "params." + a.name,
                        "缺少必填参数 " + a.name,
                        a.summary.empty() ? "" : (a.name + ": " + a.summary));
                }
            }
        }
    }

    // --- Pass 2: Cross-step inspection of ---

    // Normalize step.port dependencies (including phase terminal markers) to
    // their producer for static graph validation. Runtime retains port identity.
    std::map<std::string,std::string> signal_owners;
    for(const auto& step:plan["steps"])if(step.is_object() && step.contains("emits") && step["emits"].is_object())
        for(const auto& item:step["emits"].items())if(item.value().is_string())signal_owners[item.value()]=step.value("step_id", "");
    for(auto& entry:deps)for(auto& dep:entry.second) {
        if(step_ids.count(dep))continue;
        const auto dot=dep.find('.');
        if(dot!=std::string::npos && step_ids.count(dep.substr(0,dot)))dep=dep.substr(0,dot);
        else if(signal_owners.count(dep))dep=signal_owners[dep];
    }
    // Reliance on reference
    for (const auto& [sid, dlist] : deps) {
        for (const auto& d : dlist) {
            if (d == sid) {
                err("self-dependency", sid, "depends_on", "步骤依赖自己", "");
                continue;
            }
            if (!step_ids.count(d)) {
                std::string hint = "已定义的步骤：";
                for (size_t k = 0; k < step_order.size(); ++k) {
                    if (k) hint += ", ";
                    hint += step_order[k];
                }
                err("unknown-dependency", sid, "depends_on",
                    "depends_on 引用了不存在的步骤: " + d, hint);
            }
        }
    }

    // Cyclops (DFS three colours)
    {
        std::map<std::string, int> color;  // 0 did not visit 1 on the 2 on the stack finished
        std::vector<std::string> stack;
        bool reported = false;

        std::function<void(const std::string&)> dfs = [&](const std::string& n) {
            if (reported) return;
            color[n] = 1;
            stack.push_back(n);
            auto it = deps.find(n);
            if (it != deps.end()) {
                for (const auto& d : it->second) {
                    if (!step_ids.count(d) || d == n) continue;
                    if (color[d] == 1) {
                        // It's just the first one: one for all the participants, and one for all the participants.
                        // The output is loud and does not add to the repair.
                        std::string cyc;
                        auto pos = std::find(stack.begin(), stack.end(), d);
                        for (auto i2 = pos; i2 != stack.end(); ++i2) cyc += *i2 + " -> ";
                        cyc += d;
                        err("dependency-cycle", n, "depends_on", "依赖存在环: " + cyc,
                            "DAG 不能有环，去掉其中一条依赖。");
                        reported = true;
                        return;
                    }
                    if (color[d] == 0) {
                        dfs(d);
                        if (reported) return;
                    }
                }
            }
            stack.pop_back();
            color[n] = 2;
        };

        for (const auto& s : step_order) {
            if (color[s] == 0) dfs(s);
            if (reported) break;
        }
    }

    // The native language must be matched with background - only when it depends on it downstream
    {
        std::set<std::string> depended_upon;
        for (const auto& [sid, dlist] : deps)
            for (const auto& d : dlist) depended_upon.insert(d);

        for (const auto& sid : step_order) {
            auto ai = step_action.find(sid);
            if (ai == step_action.end()) continue;
            auto spec_opt = catalog.describe(ai->second);
            if (!spec_opt || !spec_opt->spec_declared || !spec_opt->resident) continue;
            if (is_background[sid]) continue;

            if (depended_upon.count(sid)) {
                err("resident-without-background", sid, "background",
                    "常驻原语 " + ai->second + " 未声明 background: true，但有下游依赖它",
                    "下游等的是它的 SUCCESS 信号，而常驻原语在整个任务窗口内都不会发 —— "
                    "症状是静默卡住、无报错。加 background: true 后下游改为等它的"
                    "「已启动」信号。");
            } else {
                warn("resident-without-background", sid, "background",
                     "常驻原语 " + ai->second + " 未声明 background: true",
                     "当前没有下游依赖它，会话会等它跑完，可以正常工作。"
                     "但一旦有步骤 depends_on 它就会卡住。");
            }
        }
    }

    // Whether port name has been declared in spec
    auto check_ports = [&](const std::map<std::string, std::vector<PortBinding>>& m,
                           bool is_output) {
        for (const auto& [var, binds] : m) {
            for (const auto& b : binds) {
                auto ai = step_action.find(b.step_id);
                if (ai == step_action.end()) continue;
                auto spec_opt = catalog.describe(ai->second);
                if (!spec_opt || !spec_opt->spec_declared) continue;

                const auto& ports = is_output ? spec_opt->outputs : spec_opt->inputs;
                // spec does not declare that any port will not be checked: the author may have only stated the parameters.
                if (ports.empty()) continue;

                bool found = is_output ? (spec_opt->find_output(b.port_name) != nullptr)
                                       : (spec_opt->find_input(b.port_name) != nullptr);
                if (!found) {
                    std::string hint = "该原语的";
                    hint += is_output ? "输出端口：" : "输入端口：";
                    for (size_t k = 0; k < ports.size(); ++k) {
                        if (k) hint += ", ";
                        hint += ports[k].name;
                    }
                    hint += "。注意数组写法下端口名是下标（\"0\"、\"1\"…），"
                            "要用具名端口得写 { port: \"名字\", var: \"变量\" }。";
                    err("unknown-port", b.step_id, is_output ? "outputs" : "inputs",
                        "端口 '" + b.port_name + "' 不是 " + ai->second + " 的" +
                            (is_output ? "输出" : "输入") + "端口",
                        hint);
                }
            }
        }
    };
    check_ports(producers, true);
    check_ports(consumers, false);

    std::map<std::string,nlohmann::json> public_inputs,public_outputs;
    if(plan.contains("__io"))for(const auto* direction:{"inputs","outputs"})for(const auto& item:plan["__io"].at(direction).items()) {
        const auto& def=item.value();
        if(!r2r::core::MsgTypeRegistry::global().contains(def.value("type",std::string())))err("unknown-public-type","","data_sources."+item.key(),"外部数据源需要已注册的标准消息类型","");
        if(def.value("kind",std::string("event"))!="stream")continue;
        auto& bindings=std::string(direction)=="inputs"?public_inputs:public_outputs;
        bindings[def.value("binding",item.key())]=def;
    }
    for(const auto* direction:{"inputs","outputs"}) {
        const bool input=std::string(direction)=="inputs";const auto& external=input?public_inputs:public_outputs;
        const auto& connected=input?consumers:producers;
        for(const auto& binding:external) {
            auto found=connected.find(binding.first);
            if(found==connected.end()) {err("unconnected-public-source","","data_sources","外部流数据源没有连接内部端口: "+binding.first,"");continue;}
            for(const auto& endpoint:found->second) {
                auto action=step_action.find(endpoint.step_id);if(action==step_action.end())continue;
                auto spec=catalog.describe(action->second);if(!spec)continue;
                auto port=input?spec->find_input(endpoint.port_name):spec->find_output(endpoint.port_name);if(!port)continue;
                if(port->method!="stream")err("public-port-method",endpoint.step_id,direction,"外部流数据源需要 stream 端口","");
                if(r2r::core::normalize_type_name(port->type).full!=r2r::core::normalize_type_name(binding.second.at("type").get<std::string>()).full)err("public-port-type",endpoint.step_id,direction,"外部数据源与内部端口类型不一致","");
            }
        }
    }
    // There are no producers in the input tunnel -- the flow never gets the data.
    for (const auto& [var, binds] : consumers) {
        if (producers.count(var) || public_inputs.count(var)) continue;
        for (const auto& b : binds) {
            std::string hint;
            if (!producers.empty()) {
                hint = "已有生产者的隧道变量：";
                bool first = true;
                for (const auto& [pv, _] : producers) {
                    if (!first) hint += ", ";
                    hint += pv;
                    first = false;
                }
            } else {
                hint = "整个计划里没有任何步骤声明 outputs。";
            }
            err("unconnected-input", b.step_id, "inputs",
                "输入隧道 '" + var + "' 没有任何步骤生产它", hint);
        }
    }

    // Port method Same end: method from the same tunnel, the production-end output port and the consumption-end input port
    // (stream|rpc) must be consistent. stream port construction tunnel. rpc port follows the blob channel - both ends are not consistent.
    // At one end of the flow, at the other end of the blob (or vice versa), the data is never correct and silently fails.
    // The port does not declare a default stream (consistent with PortSpec::from_json) for method.
    {
        auto method_of = [&](const PortBinding& b, bool is_output) -> std::optional<std::string> {
            auto ai = step_action.find(b.step_id);
            if (ai == step_action.end()) return std::nullopt;
            auto spec_opt = catalog.describe(ai->second);
            if (!spec_opt || !spec_opt->spec_declared) return std::nullopt;
            const auto* p = is_output ? spec_opt->find_output(b.port_name)
                                      : spec_opt->find_input(b.port_name);
            if (!p) return std::nullopt;
            return p->method;
        };
        for (const auto& [var, cbinds] : consumers) {
            auto pit = producers.find(var);
            if (pit == producers.end()) continue;  // No producers have been reported by unconnected-input.
            for (const auto& pb : pit->second) {
                const auto pm = method_of(pb, true);
                if (!pm) continue;  // spec did not declare the port, unknown-port overwrited
                for (const auto& cb : cbinds) {
                    const auto cm = method_of(cb, false);
                    if (!cm) continue;
                    if (*pm != *cm) {
                        err("port-method-mismatch", cb.step_id, "inputs",
                            "隧道 '" + var + "' 两端传输方式不一致：生产端 " + pb.step_id +
                                " 端口 '" + pb.port_name + "' 是 " + *pm +
                                "，消费端端口 '" + cb.port_name + "' 是 " + *cm,
                            "两端 method 必须都为 stream 或都为 rpc。stream 建流隧道、"
                            "rpc 走 blob 通道，不一致会一端等流另一端发 blob，数据静默对不上。"
                            "在两端原语 spec 的对应端口上统一 method 字段。");
                    }
                }
            }
        }
    }

    // Port data type:
    //   The ports used by - must declare type (not declared port-type-undeclared)
    //   - type must be in the registry (ROS in / r2r_msgs/ Project msgs) →unknown-port-type
    //   - Tunnels are standardized and have the same type of port-type-mismatch
    // The strength is determined by type_check_mode(): strict Report error, warn Report warning, off Skip.
    // Only the primitive stated by spec is examined (for the shell rationale for spec_declared=false, see primitive_spec.hpp).
    if (r2r::core::type_check_mode() != r2r::core::TypeCheckMode::Off) {
        const bool strict = r2r::core::type_check_mode() == r2r::core::TypeCheckMode::Strict;
        auto report = [&](const std::string& code, const std::string& step, const std::string& field,
                          const std::string& msg, const std::string& hint) {
            if (strict) err(code, step, field, msg, hint);
            else warn(code, step, field, msg, hint);
        };
        auto& reg = r2r::core::MsgTypeRegistry::global();
        // describe returns a copy; the std::map node address is stable and the returned port pointer is valid
        std::map<std::string, std::optional<r2r::core::PrimitiveSpec>> spec_cache;
        auto port_of = [&](const PortBinding& b, bool is_output) -> const r2r::core::PortSpec* {
            auto ai = step_action.find(b.step_id);
            if (ai == step_action.end()) return nullptr;
            auto ci = spec_cache.find(ai->second);
            if (ci == spec_cache.end()) ci = spec_cache.emplace(ai->second, catalog.describe(ai->second)).first;
            const auto& spec_opt = ci->second;
            if (!spec_opt || !spec_opt->spec_declared) return nullptr;
            return is_output ? spec_opt->find_output(b.port_name) : spec_opt->find_input(b.port_name);
        };
        std::set<std::string> reported;  // The same step is reported only once at the same port
        auto check_declared = [&](const PortBinding& b, bool is_output,
                                  const r2r::core::PortSpec& p) -> bool {
            const std::string key = b.step_id + (is_output ? "/out/" : "/in/") + b.port_name;
            const char* dir = is_output ? "outputs" : "inputs";
            if (p.type.empty()) {
                if (reported.insert(key).second)
                    report("port-type-undeclared", b.step_id, dir,
                           "端口 '" + b.port_name + "' 未声明数据类型",
                           "在原语 spec 的端口上写 type，如 \"sensor_msgs/msg/Image\"；"
                           "不想约束结构就写 \"r2r_msgs/msg/Json\" 或 \"r2r_msgs/msg/Bytes\"。"
                           "可用类型见 `r2r_cli msg list`。");
                return false;
            }
            if (!reg.contains(p.type)) {
                if (reported.insert(key).second)
                    report("unknown-port-type", b.step_id, dir,
                           "端口 '" + b.port_name + "' 的类型 '" + p.type + "' 不在类型注册表中",
                           "检查拼写（全名形如 pkg/msg/Name）；自定义类型放到工程 msgs/<pkg>/msg/*.msg。");
                return false;
            }
            return true;
        };
        for (const auto& [var, cbinds] : consumers) {
            auto pit = producers.find(var);
            for (const auto& cb : cbinds) {
                const auto* cp = port_of(cb, false);
                if (!cp || !check_declared(cb, false, *cp)) continue;
                if (pit == producers.end()) continue;
                for (const auto& pb : pit->second) {
                    const auto* pp = port_of(pb, true);
                    if (!pp || !check_declared(pb, true, *pp)) continue;
                    if(cp->semantic.is_object())for(const auto& constraint:cp->semantic.items()) {
                        if(!pp->semantic.is_object() || !pp->semantic.contains(constraint.key())) {
                            report("port-semantic-missing",cb.step_id,"inputs",
                                   "Producer does not declare required semantic constraint: "+constraint.key(),"Declare the producer guarantee or add an adapter.");
                            continue;
                        }
                        const auto& provided=pp->semantic[constraint.key()];const auto& required=constraint.value();
                        const bool compatible=constraint.key()=="max_age_ms"?provided<=required:
                            constraint.key()=="rate_hz"?provided>=required:provided==required;
                        if(!compatible)report("port-semantic-mismatch",cb.step_id,"inputs",
                            "Incompatible "+constraint.key()+" on channel "+var,"Add an explicit unit/frame/shape/time adapter.");
                    }
                    if (!r2r::core::port_types_compatible(pp->type, cp->type)) {
                        report("port-type-mismatch", cb.step_id, "inputs",
                               "隧道 '" + var + "' 两端类型不一致：生产端 " + pb.step_id + " 端口 '" +
                                   pb.port_name + "' 是 " + r2r::core::normalize_type_name(pp->type).full +
                                   "，消费端端口 '" + cb.port_name + "' 是 " +
                                   r2r::core::normalize_type_name(cp->type).full,
                               "两端必须是同一个消息类型。需要转换时在中间加一个转换原语。");
                    }
                }
            }
        }
        // Only the tunnels at the end of production (no one consumes) require a declaration of type.
        for (const auto& [var, pbinds] : producers)
            for (const auto& pb : pbinds)
                if (const auto* pp = port_of(pb, true)) check_declared(pb, true, *pp);
    }

    try {
        managed_operation_sources(source, [&](const std::string& action) {
            auto spec = catalog.describe(action);
            return spec ? spec->operation_protocol : std::string();
        });
    } catch (const std::exception& e) {
        err("invalid-operation-pipeline", "", "params.record_business", e.what());
    }
    v.used_primitives.assign(used_prims.begin(), used_prims.end());
    for (auto& issue : v.issues) if (issue.path.empty()) {
        for (size_t i = 0; original.is_object() && original.contains("steps") && original["steps"].is_array() && i < original["steps"].size(); ++i) {
            const auto& step = original["steps"][i];
            if (step.is_object() && step.value("step_id", nlohmann::json()) == issue.step_id) {
                issue.path = "/steps/" + std::to_string(i);
                auto field = issue.field;
                std::replace(field.begin(), field.end(), '.', '/');
                if (!field.empty()) issue.path += "/" + field;
                break;
            }
        }
    }
    v.valid = (v.error_count() == 0);
    if (include_review && v.valid) {
        v.review = task_review(original, catalog);
        v.review["execution_steps"] = task_review(plan, catalog)["steps"];
    }
    return v;
}

}  // namespace r2r::collab
