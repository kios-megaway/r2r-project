/**
 * @file plan_validator.hpp
 * Validate task plans before execution and report structured field-level issues.
 *
 * Checks cover plan structure, primitive declarations, parameters, and ports.
 * Node eligibility is determined during bidding.
 */

#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "r2r/core/primitive_catalog.hpp"

namespace r2r::collab {

/**
 * A @brief verification.
 */
struct PlanIssue {
    /// "error" prevents execution; "warning" only hints
    std::string severity = "error";
    /**
     * Machine-readable issue code.
     *
     * Stable lowercase, hyphenated codes let clients branch on structural,
     * dependency, parameter, and port errors independently of diagnostic wording.
     */
    std::string code;
    /// Error Steps ID; plan level is empty
    std::string step_id;
    /// Error field name, e. g. "action" / "params.rate"
    std::string field;
    /// Issues note.
    std::string message;
    /// The restoration proposal may contain the permitted values.
    std::string hint;

    std::string path;
    std::string expected_type;
    std::string actual_type;

    nlohmann::json to_json() const;
};

/**
 * @brief validation results
 */
struct PlanValidation {
    bool valid = false;
    nlohmann::json coverage = nlohmann::json::object();
    nlohmann::json review = nullptr;
    std::vector<PlanIssue> issues;

    /// Primitive used in the plan ID (reduced) for preheating the caller or pertask check
    std::vector<std::string> used_primitives;

    size_t error_count() const;
    size_t warning_count() const;
    nlohmann::json to_json() const;
};

/**
 * Validate one task entry using its capability declarations.
 *
 * The catalog loads only primitives referenced by the plan. Entries with
 * spec_declared=false receive existence checks; their unknown parameter schema
 * is preserved for legacy compatibility.
 */
PlanValidation validate_plan(const nlohmann::json& plan, r2r::core::PrimitiveCatalog& catalog);
PlanValidation validate_plan(const nlohmann::json& plan, r2r::core::PrimitiveCatalog& catalog,
                             bool strict, bool include_review = false);

}  // namespace r2r::collab
