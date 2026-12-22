#pragma once
#include <functional>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace r2r::collab {
struct MilestonePlanError : std::runtime_error {
    std::string step_id;
    MilestonePlanError(const std::string& id, const std::string& message)
        : std::runtime_error(message), step_id(id) {}
};
// A pure plan pass shared by validation, named/dynamic execution and warmup.
// lookup returns the declared port method, or empty if unknown/undeclared.
using MilestonePortLookup = std::function<std::string(const std::string&, const std::string&, bool)>;
nlohmann::json expand_milestones(const nlohmann::json& plan, const MilestonePortLookup& lookup);
}
