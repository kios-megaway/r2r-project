#include "r2r/collab/task_event.hpp"

namespace r2r::collab {

std::string error_class_to_string(ErrorClass c) {
    switch (c) {
        case ErrorClass::Precondition:    return "PRECONDITION";
        case ErrorClass::Timeout:         return "TIMEOUT";
        case ErrorClass::PrimitiveError:  return "PRIMITIVE_ERROR";
        case ErrorClass::NodeLost:        return "NODE_LOST";
        case ErrorClass::Cancelled:       return "CANCELLED";
        case ErrorClass::ResourceMissing: return "RESOURCE_MISSING";
        case ErrorClass::Transport:       return "TRANSPORT_ERROR";
        case ErrorClass::None:            break;
    }
    return "NONE";
}

ErrorClass error_class_from_string(const std::string& s) {
    if (s == "PRECONDITION")     return ErrorClass::Precondition;
    if (s == "TIMEOUT")          return ErrorClass::Timeout;
    if (s == "PRIMITIVE_ERROR")  return ErrorClass::PrimitiveError;
    if (s == "NODE_LOST")        return ErrorClass::NodeLost;
    if (s == "CANCELLED")        return ErrorClass::Cancelled;
    if (s == "RESOURCE_MISSING") return ErrorClass::ResourceMissing;
    if (s == "TRANSPORT_ERROR")  return ErrorClass::Transport;
    return ErrorClass::None;
}

nlohmann::json TaskEvent::to_json() const {
    nlohmann::json j;
    // type Reservations: The types of messages identified by it at the front end (original task_scheduler.cpp)
    // status_json["type"] = "task_update". The change of name would destroy the existing consumer of WebSocket.
    j["type"] = "task_update";
    if (journal_cursor) j["journal_cursor"] = journal_cursor;
    j["session_id"] = session_id;
    j["task_name"] = task_name;
    j["step_id"] = step_id;
    j["node_uid"] = node_uid;
    j["action"] = action;
    j["status"] = status;

    // error_class Output Unconditionally (NONE also writes). Missing field versus "field is NONE" model
    // In both cases, the former asked it to judge the existence of the key, and the latter only needed to compare the value -- one layer less.
    j["error_class"] = error_class_to_string(error_class);
    j["error_detail"] = error_detail;

    j["attempt"] = attempt;
    j["max_retries"] = max_retries;
    j["timestamp_us"] = timestamp_us;
    j["duration_ms"] = duration_ms;

    // Result may be very large (including detection boxes, cloud summaries, etc.).
    // Reason is the same as error_class.
    j["result"] = result.is_null() ? nlohmann::json::object() : result;

    // LLM Planning Layer Field: Unconditional output (symmetrically with error_detail), an empty string is "unleashed"
    // LLM plan path" does not require model / to export the extra key to the script.
    j["task_description"] = task_description;
    j["context_id"] = context_id;
    if (!flow_ref.is_null()) j["flow_ref"] = flow_ref;
    if (!execution_binding.is_null()) j["execution_binding"] = execution_binding;
    return j;
}

TaskEvent TaskEvent::from_json(const nlohmann::json& j) {
    TaskEvent e;
    e.journal_cursor = j.value("journal_cursor", uint64_t(0));
    e.session_id = j.value("session_id", "");
    e.task_name = j.value("task_name", "");
    e.step_id = j.value("step_id", "");
    e.node_uid = j.value("node_uid", "");
    e.action = j.value("action", "");
    e.status = j.value("status", "");
    e.error_class = error_class_from_string(j.value("error_class", "NONE"));
    e.error_detail = j.value("error_detail", "");
    e.attempt = j.value("attempt", 1);
    e.max_retries = j.value("max_retries", 0);
    e.timestamp_us = j.value("timestamp_us", static_cast<int64_t>(0));
    e.duration_ms = j.value("duration_ms", static_cast<int64_t>(0));
    if (j.contains("result")) e.result = j["result"];
    e.task_description = j.value("task_description", "");
    e.context_id = j.value("context_id", "");
    if (j.contains("flow_ref")) e.flow_ref = j["flow_ref"];
    if (j.contains("execution_binding")) e.execution_binding = j["execution_binding"];
    return e;
}

}  // namespace r2r::collab
