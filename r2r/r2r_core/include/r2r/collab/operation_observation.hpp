#pragma once
#include <functional>
#include <string>
#include <nlohmann/json.hpp>

namespace r2r::collab {
// Only explicit record_business chains opt in. Legacy tasks are unchanged.
using OperationProtocolLookup = std::function<std::string(const std::string&)>;
nlohmann::json managed_operation_sources(const nlohmann::json& plan,
                                         const OperationProtocolLookup& lookup,
                                         const nlohmann::json& runtime_params = nlohmann::json::object());
// Read-only, local registered source. No caller-supplied path and no command dispatch.
nlohmann::json read_business_page(const std::string& audit_root,
                                  const std::string& session_id,
                                  const nlohmann::json& sources,
                                  const nlohmann::json& options);
}
