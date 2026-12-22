#pragma once
#include <nlohmann/json.hpp>
#include <functional>
#include <string>

namespace r2r::collab {
// A Task capability, sharing the existing scheduler, workers and service owners.
bool has_arbitration(const nlohmann::json& plan);
using ArbitrationLookup = std::function<nlohmann::json(const std::string&)>;
nlohmann::json arbitration_authoring_issues(const nlohmann::json& plan);
nlohmann::json arbitration_blueprint(const nlohmann::json& plan, const ArbitrationLookup& lookup);
// Ordinary validation/compilation shape; Intent entries remain dormant at runtime.
nlohmann::json arbitration_validation_plan(const nlohmann::json& blueprint);
// Explicit migration: materialize legacy arbitration barriers; input stays unchanged.
nlohmann::json migrate_task_graph(const nlohmann::json& plan);
nlohmann::json arbitration_slots_schema(const nlohmann::json& slots);
nlohmann::json primitive_capability_contract(const nlohmann::json& spec);
std::string arbitration_contract_digest(const nlohmann::json& value);
void validate_arbitration_decision(const nlohmann::json& decision);
}
