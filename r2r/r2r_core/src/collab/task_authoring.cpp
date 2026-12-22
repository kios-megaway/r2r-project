#include "r2r/collab/task_authoring.hpp"
#include "r2r/core/request_contract.hpp"
#include "r2r/collab/task_control.hpp"
#include "r2r/transport/stream_sha256.hpp"
#include <algorithm>
#include <functional>
#include <map>
#include <set>

namespace r2r::collab {
using Json = nlohmann::json;
namespace {
std::string token(std::string value) {
    std::string out;
    for (char c : value) out += c == '~' ? "~0" : c == '/' ? "~1" : std::string(1, c);
    return out;
}
std::string canonical_type(std::string type) {
    static const std::map<std::string, std::string> aliases = {
        {"int", "integer"}, {"float", "number"}, {"bool", "boolean"}, {"dict", "object"}, {"list", "array"}};
    auto it = aliases.find(type);
    return it == aliases.end() ? type : it->second;
}
bool matches(const Json& value, const std::string& type) {
    if (type == "integer") return value.is_number_integer();
    if (type == "number") return value.is_number();
    if (type == "object") return value.is_object();
    if (type == "array") return value.is_array();
    if (type == "string") return value.is_string();
    if (type == "boolean") return value.is_boolean();
    return true;
}
void add(PlanValidation& out, const std::string& code, const std::string& sid,
         const std::string& field, const std::string& path, const std::string& message,
         const std::string& hint = "", const std::string& expected = "", const std::string& actual = "") {
    out.issues.push_back({"error", code, sid, field, message, hint, path, expected, actual});
}
std::string reference(const std::string& action, const Json& step) {
    if (action.find('@') == std::string::npos && step.contains("requires") && step["requires"].is_object() &&
        step["requires"].contains("version") && step["requires"]["version"].is_string())
        return action + "@" + step["requires"]["version"].get<std::string>();
    return action;
}
std::string digest(const Json& value) {
    r2r::transport::StreamSha256 hash;
    const auto bytes = value.dump();
    hash.update(bytes.data(), bytes.size());
    const auto result = hash.finalize();
    if (result.empty()) throw std::runtime_error("Cannot compute the review content digest");
    return result;
}
Json resolve_spec(const std::string& action, const Json& step, r2r::core::PrimitiveCatalog& catalog) {
    auto spec = catalog.describe(reference(action, step));
    return spec && spec->spec_declared ? spec->to_json() : Json();
}
Json output_schema(const Json& step, const Json& services, r2r::core::PrimitiveCatalog& catalog) {
    if (step.contains("result_channels")) return r2r::core::result_channel_schema(step["result_channels"]);
    if (step.contains("action") && step["action"].is_string()) {
        const auto spec = resolve_spec(step["action"], step, catalog);
        if (spec.is_object() && spec.contains("result_channels") && !spec["result_channels"].is_null())
            return r2r::core::result_channel_schema(spec["result_channels"]);
    }
    if (step.contains("service") && step["service"].is_string() && services.is_object()) {
        auto it = services.find(step["service"].get<std::string>());
        if (it != services.end() && it->is_object()) {
            if (it->contains("result_channels")) return r2r::core::result_channel_schema((*it)["result_channels"]);
            if (it->contains("primitive") && (*it)["primitive"].is_string()) {
                Json primitive = *it;
                primitive["action"] = primitive["primitive"];
                return output_schema(primitive, Json::object(), catalog);
            }
        }
    }
    return Json();
}
Json input_schema(const Json& step, const Json& services, r2r::core::PrimitiveCatalog& catalog) {
    if (step.contains("service") && step["service"].is_string() && services.is_object()) {
        auto it = services.find(step["service"].get<std::string>());
        if (it != services.end() && it->is_object()) {
            if (it->contains("request_schema")) return (*it)["request_schema"];
            if (it->contains("primitive") && (*it)["primitive"].is_string()) {
                const auto spec = resolve_spec((*it)["primitive"], *it, catalog);
                if (spec.is_object()) return spec.value("request_schema", Json());
            }
        }
    }
    if (step.contains("action") && step["action"].is_string()) {
        const auto spec = resolve_spec(step["action"], step, catalog);
        if (!spec.is_object()) return Json();
        Json schema = {{"type", "object"}, {"properties", Json::object()}};
        if (spec.value("request_schema", Json()).is_object()) schema = spec["request_schema"];
        for (const auto& arg : spec.value("args", Json::array()))
            schema["properties"][arg.at("name").get<std::string>()] = {{"type", canonical_type(arg.value("type", "any"))}};
        return schema;
    }
    return step.value("request_schema", Json());
}
}

const Json& task_authoring_schema() {
    static const Json schema = Json::parse(
#include "task_authoring_schema.inc"
    );
    return schema;
}

PlanValidation inspect_task_authoring(const Json& plan, r2r::core::PrimitiveCatalog& catalog, bool strict) {
    PlanValidation out;
    out.coverage = {{"contracts_complete", true}, {"missing_contracts", Json::array()}, {"dynamic_bindings", Json::array()}};
    if (!plan.is_object()) return out;
    const auto& schema = task_authoring_schema();
    auto fields = [&](const Json& node, const Json& properties, const std::string& path, const std::string& sid) {
        for (const auto& item : node.items()) {
            const auto field_path = path + "/" + token(item.key());
            auto found = properties.find(item.key());
            if (found == properties.end()) {
                // Compiler-created plans keep their private bookkeeping fields.
                if (!strict && item.key().rfind("__", 0) == 0) continue;
                std::string hint;
                if (item.key() == "depend_on" || item.key() == "depends") hint = "Use depends_on.";
                else if (item.key() == "signals") hint = "Use depends_on for completion, or waits for signal ports.";
                else if (item.key() == "timeout_mss") hint = "Use timeout_ms.";
                add(out, "unknown-field", sid, item.key(), field_path, "Unknown task field: " + item.key(), hint);
                continue;
            }
            if (item.key() == "cpu_cores" || item.key() == "cpu_exclude") continue;
            if (found->contains("type") && (*found)["type"].is_string()) {
                const auto type = (*found)["type"].get<std::string>();
                if (!matches(item.value(), type)) {
                    add(out, "bad-field-type", sid, item.key(), field_path, "Expected " + type, item.key() == "arbiter" ? "Use a name declared in arbitrators, for example arbiter: reception." : "", type, item.value().type_name());
                    continue;
                }
            }
            if (item.value().is_string() && found->contains("minLength") && item.value().get_ref<const std::string&>().size() < (*found)["minLength"].get<size_t>())
                add(out, "invalid-field-value", sid, item.key(), field_path, "Value must be a nonempty name.");
            if (found->contains("enum") && std::find((*found)["enum"].begin(), (*found)["enum"].end(), item.value()) == (*found)["enum"].end())
                add(out, "invalid-field-value", sid, item.key(), field_path, "Value is outside the supported values.");
            if (item.value().is_number_integer() && found->contains("minimum") && item.value() < (*found)["minimum"])
                add(out, "invalid-field-value", sid, item.key(), field_path, "Value is below the supported minimum.");
            if (item.value().is_number_integer() && found->contains("maximum") && item.value() > (*found)["maximum"])
                add(out, "invalid-field-value", sid, item.key(), field_path, "Value is above the supported maximum.");
        }
    };
    fields(plan, schema["properties"], "", "");
    if (strict && !plan.contains("graph_version"))
        add(out, "missing-graph-version", "", "graph_version", "/graph_version", "New plans must declare graph_version: 2.");
    if (strict && plan.contains("graph_version") && plan["graph_version"] != 2)
        add(out, "legacy-graph-version", "", "graph_version", "/graph_version", "Strict authoring uses graph_version: 2.");

    std::set<std::string> missing;
    auto record_contract = [&](const std::string& action, const Json& node, const std::string& path) {
        if (action.rfind("R2R.Control.", 0) == 0 || action == "R2R.Core.TaskService") return;
        const auto ref = reference(action, node);
        const auto spec = resolve_spec(action, node, catalog);
        if (!spec.is_object() && missing.insert(ref).second) {
            out.coverage["contracts_complete"] = false;
            out.coverage["missing_contracts"].push_back(ref);
            if (strict) add(out, "contract-unavailable", node.value("step_id", std::string()), "action", path,
                            "Full primitive contract is unavailable: " + ref, "Warm the catalog or supply a complete contracts snapshot.");
        }
    };
    std::function<void(const Json&, Json, const std::string&)> graph;
    graph = [&](const Json& node, Json services, const std::string& path) {
        if (!node.is_object()) return;
        if (node.contains("services") && node["services"].is_object())
            for (const auto& service : node["services"].items()) services[service.key()] = service.value();
        if (node.contains("services") && node["services"].is_object()) for (const auto& service : node["services"].items()) {
            if (!service.value().is_object()) continue;
            const auto service_path = path + "/services/" + token(service.key());
            fields(service.value(), schema["$defs"]["service"]["properties"], service_path, "");
            if (service.value().contains("primitive") && service.value()["primitive"].is_string())
                record_contract(service.value()["primitive"], service.value(), service_path + "/primitive");
            graph(service.value(), services, service_path);
        }
        for (const auto* kind : {"arbitrators", "arbitration"}) if (node.contains(kind) && node[kind].is_object()) {
            const auto inspect = [&](const Json& binding, const std::string& binding_path) {
                if (binding.is_object() && binding.value("primitive", Json()).is_string())
                    record_contract(binding["primitive"], binding, binding_path + "/primitive");
                graph(binding, services, binding_path);
            };
            if (std::string(kind) == "arbitration") inspect(node[kind], path + "/arbitration");
            else for (const auto& binding : node[kind].items()) inspect(binding.value(), path + "/arbitrators/" + token(binding.key()));
        }
        if (!node.contains("steps") || !node["steps"].is_array()) return;
        std::map<std::string, Json> results;
        for (const auto& step : node["steps"]) if (step.is_object() && step.value("step_id", Json()).is_string()) {
            try { results[step["step_id"].get<std::string>()] = output_schema(step, services, catalog); }
            catch (const std::exception&) {} // The boundary validator reports malformed result declarations.
        }
        for (size_t index = 0; index < node["steps"].size(); ++index) {
            const auto& step = node["steps"][index];
            if (!step.is_object()) continue;
            const auto step_path = path + "/steps/" + std::to_string(index);
            const auto sid = step.value("step_id", Json()).is_string() ? step["step_id"].get<std::string>() : std::string();
            fields(step, schema["$defs"]["step"]["properties"], step_path, sid);
            if (strict && sid.empty()) add(out, "missing-step-id", sid, "step_id", step_path + "/step_id", "A stable step_id is required.");
            int kinds = 0;
            for (const auto* kind : {"action", "service", "steps", "foreach"}) kinds += step.contains(kind);
            if (kinds > 1) add(out, "conflicting-step-kind", sid, "action", step_path, "Choose exactly one of action, service, steps or foreach.");
            if (step.contains("action") && step["action"].is_string()) record_contract(step["action"], step, step_path + "/action");
            Json expected;
            try { expected = input_schema(step, services, catalog); } catch (const std::exception&) {}
            if (step.contains("service") && expected.is_object() && (!step.contains("arbiter") || step.contains("request"))) {
                try {
                    const auto request = normalize_task_bindings(step.value("request", Json::object()));
                    r2r::core::normalize_request_value(request, expected, "request", true);
                } catch (const std::exception& error) {
                    std::string field = "request", message = error.what();
                    const auto colon = message.find(':');
                    if (colon != std::string::npos && message.rfind("request", 0) == 0) field = message.substr(0, colon);
                    auto pointer = field;
                    std::replace(pointer.begin(), pointer.end(), '.', '/');
                    add(out, "request-contract", sid, field, step_path + "/" + pointer, message);
                }
            }
            std::function<void(const Json&, const Json&, const std::string&, const std::string&)> bindings;
            bindings = [&](const Json& value, const Json& target, const std::string& value_path, const std::string& field) {
                std::string ref;
                bool has_default = false;
                if (value.is_string()) {
                    const auto& text = value.get_ref<const std::string&>();
                    if (text.size() >= 4 && text.rfind("${", 0) == 0 && text.back() == '}') ref = text.substr(2, text.size() - 3);
                } else if (value.is_object()) {
                    for (const auto* key : {"from", "$ref"}) if (value.contains(key) && value[key].is_string()) ref = value[key].get<std::string>();
                    has_default = value.contains("default");
                }
                if (!ref.empty()) {
                    if (ref.rfind("steps.", 0) != 0) { out.coverage["dynamic_bindings"].push_back(value_path); return; }
                    const auto boundary = ref.find(".result", 6);
                    if (boundary == std::string::npos) return;
                    const auto producer = ref.substr(6, boundary - 6);
                    auto found = results.find(producer);
                    if (found == results.end()) {
                        add(out, "unknown-result-step", sid, field, value_path, "Result producer is not defined in this scope: " + producer);
                        return;
                    }
                    if (!found->second.is_object()) { out.coverage["dynamic_bindings"].push_back(value_path); return; }
                    Json source = found->second;
                    size_t pos = boundary + 7;
                    bool absent = false, uncertain = false;
                    while (pos < ref.size()) {
                        if (ref[pos] == '.') ++pos;
                        const auto end = ref.find('.', pos);
                        const auto key = ref.substr(pos, end - pos);
                        const auto properties = source.value("properties", Json::object());
                        if (properties.contains(key)) source = properties[key];
                        else if (source.value("additionalProperties", Json()) == false) { absent = true; break; }
                        else { uncertain = true; break; }
                        if (end == std::string::npos) break;
                        pos = end;
                    }
                    if (absent && !has_default) {
                        add(out, "unknown-result-channel", sid, field, value_path, "Result path is not declared: " + ref, "Use a declared result_channels field.");
                        return;
                    }
                    if (uncertain || absent) { out.coverage["dynamic_bindings"].push_back(value_path); return; }
                    std::function<void(const Json&, const Json&, const std::string&)> compatible;
                    compatible = [&](const Json& produced, const Json& accepted, const std::string& suffix) {
                        const auto actual = canonical_type(produced.value("type", std::string("any")));
                        const auto wanted = accepted.is_object() ? canonical_type(accepted.value("type", std::string("any"))) : "any";
                        if (actual == "any") { out.coverage["dynamic_bindings"].push_back(value_path); return; }
                        if (wanted != "any" && actual != wanted && !(actual == "integer" && wanted == "number")) {
                            add(out, "binding-type-mismatch", sid, field, value_path, "Result type at " + ref + suffix + " is " + actual + ", expected " + wanted,
                                "", wanted, actual);
                            return;
                        }
                        if (actual == "object" && wanted == "object") {
                            const auto provided = produced.value("properties", Json::object());
                            const auto required = accepted.value("properties", Json::object());
                            for (const auto& name : accepted.value("required", Json::array())) {
                                const auto key = name.get<std::string>();
                                if (!provided.contains(key) && produced.value("additionalProperties", Json()) == false &&
                                    (!required.contains(key) || !required[key].contains("default")))
                                    add(out, "binding-shape-mismatch", sid, field, value_path, "Result does not declare required request field: " + key);
                            }
                            for (const auto& property : provided.items()) {
                                if (required.contains(property.key())) compatible(property.value(), required[property.key()], suffix + "." + property.key());
                                else if (accepted.value("additionalProperties", Json()) == false) {
                                    const auto names = produced.value("required", Json::array());
                                    if (std::find(names.begin(), names.end(), Json(property.key())) != names.end())
                                        add(out, "binding-shape-mismatch", sid, field, value_path, "Result field is outside the request contract: " + property.key());
                                    else out.coverage["dynamic_bindings"].push_back(value_path);
                                }
                            }
                        }
                        if (actual == "array" && wanted == "array" && produced.value("items", Json()).is_object())
                            compatible(produced["items"], accepted.value("items", Json()), suffix + "[]");
                    };
                    compatible(source, target, "");
                    return;
                }
                if (value.is_object()) for (const auto& item : value.items()) {
                    if (item.key() == "__composition" || item.key() == "__composition_services" ||
                        item.key() == "__composition_request" || item.key() == "__composition_event" ||
                        item.key() == "__composition_sources") continue;
                    Json child;
                    if (target.is_object() && target.value("properties", Json::object()).contains(item.key())) child = target["properties"][item.key()];
                    bindings(item.value(), child, value_path + "/" + token(item.key()), field + "." + item.key());
                }
                else if (value.is_array()) for (size_t i = 0; i < value.size(); ++i)
                    bindings(value[i], target.is_object() ? target.value("items", Json()) : Json(), value_path + "/" + std::to_string(i), field + "[" + std::to_string(i) + "]");
            };
            for (const auto* field : {"params", "request", "context"}) if (step.contains(field))
                bindings(step[field], expected, step_path + "/" + field, field);
            graph(step, services, step_path);
            if (step.contains("foreach")) graph(step["foreach"], services, step_path + "/foreach");
            if (step.contains("milestone") && step["milestone"].is_object() && step["milestone"].value("enabled", true))
                record_contract("R2R.VLM.Milestone", Json::object(), step_path + "/milestone");
            if (step.contains("on_intent") && step["on_intent"].is_object()) for (const auto& intent : step["on_intent"].items())
                graph(intent.value(), services, step_path + "/on_intent/" + token(intent.key()));
        }
    };
    graph(plan, Json::object(), "");
    out.valid = out.error_count() == 0;
    return out;
}

Json reviewed_execution_plan(Json plan, const Json& review) {
    const auto& contracts = review.at("contracts");
    std::function<void(Json&)> lock = [&](Json& node) {
        if (!node.is_object()) return;
        for (const auto* field : {"action", "primitive"}) if (node.value(field, Json()).is_string()) {
            const auto selected = reference(node[field], node);
            if (contracts.contains(selected) && contracts[selected].is_object()) {
                const auto& contract = contracts[selected];
                node["requires"] = {{"version", contract.at("version")}, {"contract", contract}};
            }
        }
        for (const auto* field : {"steps", "services", "on_intent", "arbitrators"})
            if (node.contains(field) && node[field].is_structured()) for (auto& child : node[field]) lock(child);
        for (const auto* field : {"arbitration", "foreach"}) if (node.contains(field)) lock(node[field]);
    };
    lock(plan);
    return plan;
}

Json task_review(const Json& plan, r2r::core::PrimitiveCatalog& catalog) {
    Json rows = Json::array(), contracts = Json::object();
    std::function<void(const Json&, Json, const std::string&)> walk;
    walk = [&](const Json& node, Json services, const std::string& path) {
        if (!node.is_object()) return;
        if (node.contains("services") && node["services"].is_object()) for (const auto& service : node["services"].items()) services[service.key()] = service.value();
        if (node.contains("services") && node["services"].is_object()) for (const auto& service : node["services"].items()) {
            if (service.value().is_object() && service.value().value("primitive", Json()).is_string()) {
                const auto action = reference(service.value()["primitive"], service.value());
                contracts[action] = resolve_spec(service.value()["primitive"], service.value(), catalog);
            }
            walk(service.value(), services, path + "/services/" + token(service.key()));
        }
        for (const auto* kind : {"arbitrators", "arbitration"}) if (node.contains(kind) && node[kind].is_object()) {
            const auto inspect = [&](const Json& binding, const std::string& binding_path) {
                if (binding.is_object() && binding.value("primitive", Json()).is_string()) {
                    const auto action = reference(binding["primitive"], binding);
                    contracts[action] = resolve_spec(binding["primitive"], binding, catalog);
                }
                walk(binding, services, binding_path);
            };
            if (std::string(kind) == "arbitration") inspect(node[kind], path + "/arbitration");
            else for (const auto& binding : node[kind].items()) inspect(binding.value(), path + "/arbitrators/" + token(binding.key()));
        }
        if (!node.contains("steps") || !node["steps"].is_array()) return;
        for (size_t i = 0; i < node["steps"].size(); ++i) {
            const auto& step = node["steps"][i];
            if (!step.is_object()) continue;
            Json row = step;
            row["path"] = path + "/steps/" + std::to_string(i);
            row.erase("steps");
            row["kind"] = step.contains("service") ? "service" : step.contains("steps") ? "group" : step.contains("foreach") ? "foreach" : "action";
            if (step.value("action", Json()).is_string()) {
                const auto action = reference(step["action"], step);
                const auto spec = resolve_spec(step["action"], step, catalog);
                contracts[action] = spec;
                row["primitive_reference"] = spec.is_object() ? r2r::core::primitive_reference(spec.value("id", action), spec.value("version", "")) : action;
            }
            if (step.value("service", Json()).is_string() && services.contains(step["service"].get<std::string>()))
                row["service_definition"] = services[step["service"].get<std::string>()];
            Json model_spec;
            if (step.value("action", Json()).is_string()) model_spec = resolve_spec(step["action"], step, catalog);
            else if (row.contains("service_definition") && row["service_definition"].value("primitive", Json()).is_string()) {
                const auto& definition = row["service_definition"];
                model_spec = resolve_spec(definition["primitive"], definition, catalog);
            }
            if (model_spec.is_object()) {
                auto requirements = row.contains("service_definition") ? row["service_definition"].value("requirements", Json::object()) : Json::object();
                requirements.update(row.value("requirements", Json::object()));
                auto target = row.value("target", row.contains("service_definition") ? row["service_definition"].value("target", Json()) : Json());
                if (target.is_null()) {
                    target = Json::object();
                    for (const auto* field : {"uuid", "name", "group"}) if (requirements.contains(field)) target[field] = requirements[field];
                    if (row.contains("role")) target["role"] = row["role"];
                }
                const auto primitive_models = model_spec.contains("compatible") ? r2r::core::robot_models_from_json(model_spec["compatible"]) : std::vector<r2r::core::RobotModel>{};
                const auto task_models = requirements.contains("robot") ? r2r::core::robot_requirement_models(requirements["robot"]) : std::vector<r2r::core::RobotModel>{};
                row["model_binding"] = {{"primitive_compatible", r2r::core::robot_models_to_json(primitive_models)},
                    {"task_robot", r2r::core::robot_models_to_json(task_models)},
                    {"effective_robot", r2r::core::robot_models_to_json(r2r::core::intersect_robot_models(primitive_models, task_models))},
                    {"target", target}, {"verification", "executor_manifest"}};
            }
            row["input_schema"] = input_schema(step, services, catalog);
            row["result_schema"] = output_schema(step, services, catalog);
            row["data_dependencies"] = Json::array();
            std::function<void(const Json&, const std::string&)> references = [&](const Json& value, const std::string& field) {
                std::string ref;
                if (value.is_string()) {
                    const auto text = value.get<std::string>();
                    if (text.rfind("${", 0) == 0 && text.size() > 3 && text.back() == '}') ref = text.substr(2, text.size() - 3);
                } else if (value.is_object()) for (const auto* key : {"from", "$ref"})
                    if (value.contains(key) && value[key].is_string()) ref = value[key].get<std::string>();
                if (ref.rfind("steps.", 0) == 0) row["data_dependencies"].push_back({{"field", field}, {"source", ref}});
                else if (value.is_object()) for (const auto& child : value.items()) references(child.value(), field + "." + child.key());
                else if (value.is_array()) for (size_t i = 0; i < value.size(); ++i) references(value[i], field + "[" + std::to_string(i) + "]");
            };
            for (const auto* field : {"params", "request", "context", "result"}) if (step.contains(field)) references(step[field], field);
            if (step.contains("service")) row["instance_owner"] = step["service"];
            rows.push_back(row);
            walk(step, services, row["path"]);
            if (step.contains("foreach")) walk(step["foreach"], services, row["path"].get<std::string>() + "/foreach");
            if (step.contains("milestone") && step["milestone"].is_object() && step["milestone"].value("enabled", true))
                contracts["R2R.VLM.Milestone"] = resolve_spec("R2R.VLM.Milestone", Json::object(), catalog);
            if (step.contains("on_intent") && step["on_intent"].is_object()) for (const auto& intent : step["on_intent"].items())
                walk(intent.value(), services, row["path"].get<std::string>() + "/on_intent/" + token(intent.key()));
        }
    };
    walk(plan, Json::object(), "");
    return {{"schema_version", "r2r.plan-review.v1"}, {"plan_digest", digest(plan)}, {"contracts_digest", digest(contracts)},
            {"graph_version", plan.value("graph_version", 1)}, {"steps", rows}, {"contracts", contracts},
            {"roles", plan.value("roles", Json::array())}, {"services", plan.value("services", Json::object())},
            {"arbitrators", plan.value("arbitrators", Json::object())}};
}
}
