#pragma once
#include <nlohmann/json.hpp>
#include <string>
#include <vector>
namespace r2r::collab {
struct ForeachPlan {
    std::string group_id, source_step, source_tunnel;
    int timeout_ms = 120000;
    nlohmann::json backgrounds, body, suffix;
};
bool has_foreach(const nlohmann::json& plan);
void reject_foreach_internal(const nlohmann::json& plan);
ForeachPlan parse_foreach(const nlohmann::json& plan);
// Pure, shared validation/execution lowering. An absent batch produces one shape-only iteration.
nlohmann::json expand_foreach(const nlohmann::json& plan, const nlohmann::json& batch = nullptr,
                             const std::string& session_id = "");
nlohmann::json validate_foreach_batch(const nlohmann::json& batch, const std::string& session_id);
std::string foreach_item_tail(const ForeachPlan& plan, size_t index);
}
