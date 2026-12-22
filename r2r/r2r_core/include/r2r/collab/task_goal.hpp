#pragma once
#include <nlohmann/json.hpp>
#include <string>
namespace r2r::collab {
// Pure lowering; public task declares only operations and real sensor data flows.
nlohmann::json expand_task_operations(const nlohmann::json& plan);
nlohmann::json task_service_spec();
std::string operation_audit_root();
// Local private IPC to the registered in-session built-in service, not arbitrary paths.
nlohmann::json call_task_goal(const std::string& session_id, const nlohmann::json& request);
}
