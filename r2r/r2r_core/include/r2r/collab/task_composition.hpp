#pragma once
#include <nlohmann/json.hpp>
#include <functional>
#include <string>
namespace r2r::collab {
// Give each service-capable internal node a task-owned resident instance.
nlohmann::json prepare_composition_instances(const nlohmann::json&,
    const std::function<nlohmann::json(const std::string&)>& lookup);
// Normalize composite definitions and validate the service call graph.
nlohmann::json expand_task_composition(const nlohmann::json&);
// Lower one request to a scheduler-owned subgraph call. Leaves retain service bindings.
nlohmann::json lower_composite_call(nlohmann::json, const nlohmann::json& services);
nlohmann::json composition_validation_probes(const nlohmann::json&);
void validate_task_compositions(const nlohmann::json&);
}
