/**
 * @file task_event.hpp
 * Structured task state, failure reasons, and primitive results.
 *
 * Events share a representation across live streams and session journals.
 * Dependency signals drive scheduling independently of these queryable events.
 */

#pragma once

#include <string>
#include <cstdint>
#include <vector>

#include <nlohmann/json.hpp>

namespace r2r::collab {

/**
 * The @brief scheduler can determine the type of failure.
 *
 * error_class is used in the programme branch; detailed reasons within the primitive are supplemented by error_detail.
 */
enum class ErrorClass {
    /// No failures.
    None,
    /// Unsatisfactory pre-condition: failure of steps to rely on, or denial of planned translation period
    Precondition,
    /// Timeout: with timeout_ms and future not within time limit ready
    Timeout,
    /// success=false returns its own primitive
    PrimitiveError,
    /// Load node offline (watchdog ruling) or bid not found no node
    NodeLost,
    /// Canceled: cacel command, global suspension, or stop_on signal upstream
    Cancelled,
    /// Resources are missing: resources such as the primitive does not exist and the model / map is not available at this node
    ResourceMissing,
    /// A task RPC could not be confirmed; this is not evidence that a node died.
    Transport,
};

std::string error_class_to_string(ErrorClass c);
ErrorClass error_class_from_string(const std::string& s);

/**
 * @brief is also used for WebSocket, Zenoh r2r/task/status and JSONL log assignments.
 */
struct TaskEvent {
    /// Local journal cursor; unrelated to input event sequence. Zero on unjournaled events.
    uint64_t journal_cursor = 0;
    std::string session_id;
    std::string task_name;
    std::string step_id;
    std::string node_uid;
    /// ID, the primitive for the implementation of this step.
    std::string action;

    /// "RUNNING" | "COMPLETED" | "FAILED" | "RETRYING" | "CANCELLED" | "TIMEOUT"
    std::string status;

    ErrorClass error_class = ErrorClass::None;
    /// Details of the reasons for the failure; error_class is used in the branch of the procedure.
    std::string error_detail;

    /// Current number of attempts (starting with 1) and maximum number of re-tests.
    int attempt = 1;
    int max_retries = 0;

    /// Cluster time microseconds. Use cluster time instead of local clocks to sequence events across the nodes.
    int64_t timestamp_us = 0;
    /// Step takes milliseconds. Only COMPLETED/FAILED/TIMEOUT makes sense, and the rest is 0.
    int64_t duration_ms = 0;

    /**
     * @briefStructural output (ExchangeResult.data)
     *
     * DAG's path was completely abandoned before it was taken. Then, "Certified 3's defects and their coordinates" etc.
     * The result is to move to the next stage of decision-making without having to write documents in the primitive.
     */
    nlohmann::json result;

    /// The primitive of the user 's LLM planr layer when submitting the task. It's from inject_plan
    /// Plan. metadata.description coming through, default empty string -- do not enforce caller compliance
    /// This agreement, which is not a LLM scenario (YAML task /CLI execute_task) can be left empty.
    std::string task_description;
    /// The planning chain ID (LLM planning layer). sidecar generation, identification of ", is the first time " has been reprogrammed;
    /// From plan.metadata.context_id, the default empty string. R2R core is only passing through,
    /// Without explaining the meaning of this value, semantics are defined entirely by sidecar.
    std::string context_id;
    /// Verified content identity (not approval). Absent on legacy tasks.
    nlohmann::json flow_ref;
    /// Actual scheduler dispatch observation, not a loaded model/code attestation.
    nlohmann::json execution_binding;

    nlohmann::json to_json() const;
    static TaskEvent from_json(const nlohmann::json& j);
};

}  // namespace r2r::collab
