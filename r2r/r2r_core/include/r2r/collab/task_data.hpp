#pragma once
#include <nlohmann/json.hpp>
#include <set>
#include <string>
namespace r2r::collab {
nlohmann::json normalize_task_data(nlohmann::json);
std::set<std::string> task_event_trigger_sources(const nlohmann::json& trigger);
void validate_data_schema(const nlohmann::json& schema,int depth=0);
void validate_data_value(const nlohmann::json& value,const nlohmann::json& schema,const std::string& path="data");
}
