#pragma once
#include <functional>
#include <string>
#include <nlohmann/json.hpp>
namespace r2r::collab {
using FlowSpecLookup = std::function<nlohmann::json(const std::string&)>;
std::string flow_canonical_bytes(const nlohmann::json& value);
std::string flow_digest(const nlohmann::json& value);
nlohmann::json flow_contract(const nlohmann::json& spec);
// No flow metadata -> null; claimed metadata -> strict content/live-contract check.
// Returns verified content reference only, never an approval or execution verdict.
nlohmann::json verify_flow_plan(const nlohmann::json& plan, const FlowSpecLookup& lookup,
                                const nlohmann::json& runtime_params = nlohmann::json::object());
}
