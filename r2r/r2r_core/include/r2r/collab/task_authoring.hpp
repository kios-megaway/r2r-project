#pragma once
#include "r2r/collab/plan_validator.hpp"

namespace r2r::collab {
const nlohmann::json& task_authoring_schema();
PlanValidation inspect_task_authoring(const nlohmann::json& plan,
                                     r2r::core::PrimitiveCatalog& catalog, bool strict);
nlohmann::json reviewed_execution_plan(nlohmann::json plan, const nlohmann::json& review);
nlohmann::json task_review(const nlohmann::json& plan, r2r::core::PrimitiveCatalog& catalog);
}
