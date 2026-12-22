/**
 * @file daemon_protocol.hpp
 * @brief Daemon Definition of a communication agreement
 */

#pragma once

#include <string>
#include <stdexcept>
#include <functional>
#include <nlohmann/json.hpp>

namespace r2r {
namespace core {

using json = nlohmann::json;

/**
 * @brief command type count
 */
enum class CommandType {
    STATUS,
    LIST_TASKS,
    LIST_PEERS,
    LIST_NODES,
    EXECUTE_TASK,
    WARMUP_TASK,
    INJECT_PLAN,
    SIGNAL,
    TRIGGER,
    WAIT_UNTIL,
    WAIT_FOR,
    DISTRIBUTED_BARRIER,
    CANCEL,
    SHUTDOWN,
    CALL_REMOTE_BLOB,
    NTP_SYNC,
    NTP_SYNC_ONLINE,
    LIST_PRIMITIVES,
    DESCRIBE_PRIMITIVE,
    VALIDATE_PLAN,
    LIST_SESSIONS,
    SESSION_REPORT,
    START_TASK,
    SUBMIT_GOAL,
    GOAL_STATUS,
    // The project was loaded when it was running: daemon was not restarted to switch to / ' s heavy load order project (maintaining process /Zenoh/ identity).
    LOAD_PROJECT,
    RELOAD_PROJECT,
    CURRENT_PROJECT,
    // File transfer: Local remote end (push) / remote end local (pull); column remote directory (for tab completion).
    // transfer_file/pull_file current flow path (no caps, no memory), repeated with the same lifting,
    // params.recursive separates the / directory. list_remote_tree for -r pull to get the full list.
    TRANSFER_FILE,
    PULL_FILE,
    LIST_REMOTE_DIR,
    LIST_REMOTE_TREE,
    // CA Key System: Issue / rotation (CA only), authenticate single nodes, authenticate full clusters, state of key for this node.
    ISSUE_KEY,
    VERIFY_NODE,
    VERIFY_CLUSTER,
    KEY_STATUS,
    JOB,  // job_list / job_status / job_run / job_stop / job_enable / job_disable / job_reset / job_history
    UNKNOWN
};

/**
 * @brief Daemon command
 */
struct DaemonCommand {
    std::string command;
    json params = json::object();
    std::string request_id; // transport correlation, distinct from params.request_id idempotency
    std::function<bool()> cancelled; // server-only; never serialized or client supplied

    /**
     * @brief command acquisition type
     */
    CommandType type() const {
        if (command == "status") return CommandType::STATUS;
        if (command == "list_tasks") return CommandType::LIST_TASKS;
        if (command == "list_peers") return CommandType::LIST_PEERS;
        if (command == "list_nodes") return CommandType::LIST_NODES;
        if (command == "execute_task") return CommandType::EXECUTE_TASK;
        if (command == "warmup_task") return CommandType::WARMUP_TASK;
        if (command == "inject_plan") return CommandType::INJECT_PLAN;
        if (command == "signal") return CommandType::SIGNAL;
        if (command == "trigger") return CommandType::TRIGGER;
        if (command == "wait_until") return CommandType::WAIT_UNTIL;
        if (command == "wait_for") return CommandType::WAIT_FOR;
        if (command == "distributed_barrier") return CommandType::DISTRIBUTED_BARRIER;
        if (command == "cancel") return CommandType::CANCEL;
        if (command == "shutdown") return CommandType::SHUTDOWN;
        // Test support command: Call the primitive and carry the blob at the given node.
        // The reason for this is to cross the node blob, a zero caller, without which the path cannot be triggered from the outside.
        if (command == "call_remote_blob") return CommandType::CALL_REMOTE_BLOB;
        // Group Time Synchronization: This node is calibrated to NTP and the correction is sent to all peer.
        // ntp_sync is already in the main.cpp/server.cpp, but only calibrates itself;
        // The daemon structure had no such order at all.
        // LAN synchronization: Align clusters against this node clock, without contact with external time sources.
        // This is the default form - the clusters are mostly within the local area network (LAN) and have no extranet, and the task is only time-stamping consistent with each other.
        if (command == "ntp_sync") return CommandType::NTP_SYNC;
        // On-line Synchronization: First to NTP and then to all nodes within the cluster.
        if (command == "ntp_sync_online") return CommandType::NTP_SYNC_ONLINE;
        // Directory of capabilities: LLM has access to the grounding portal.
        // The system did not have any external query about "what capacity, what parameters each eats" before:
        // Models can only be based on original and parameter names.
        if (command == "list_primitives") return CommandType::LIST_PRIMITIVES;
        if (command == "describe_primitive") return CommandType::DESCRIBE_PRIMITIVE;
        // To LLM, a dry run entrance for "validation before subtask" will be used to verify that it is not executed.
        // I don't think it's possible to send a task every time I try and make a mistake.
        if (command == "validate_plan") return CommandType::VALIDATE_PLAN;
        // Session query: LLM's entry for long-range decision-making.
        // It used to exist only in WebSocket, real-time flows and private.
        // active_sessions_ (no getter) The newly awakened model is unknown.
        // "What's running now, why did you fail last time?"
        if (command == "list_sessions") return CommandType::LIST_SESSIONS;
        if (command == "session_report") return CommandType::SESSION_REPORT;
        if (command == "start_task") return CommandType::START_TASK;
        if (command == "submit_goal") return CommandType::SUBMIT_GOAL;
        if (command == "goal_status") return CommandType::GOAL_STATUS;
        // / toggle / reloading (not restarting daemon) when the project is running.
        if (command == "load_project") return CommandType::LOAD_PROJECT;
        if (command == "reload_project") return CommandType::RELOAD_PROJECT;
        if (command == "current_project") return CommandType::CURRENT_PROJECT;
        if (command == "transfer_file") return CommandType::TRANSFER_FILE;
        if (command == "pull_file") return CommandType::PULL_FILE;
        if (command == "list_remote_dir") return CommandType::LIST_REMOTE_DIR;
        if (command == "list_remote_tree") return CommandType::LIST_REMOTE_TREE;
        // CA Key System.
        if (command == "issue_key") return CommandType::ISSUE_KEY;
        if (command == "verify_node") return CommandType::VERIFY_NODE;
        if (command == "verify_cluster") return CommandType::VERIFY_CLUSTER;
        if (command == "key_status") return CommandType::KEY_STATUS;
        if (command.rfind("job_", 0) == 0) return CommandType::JOB;
        return CommandType::UNKNOWN;
    }

    /**
     * @brief sequence to JSON string
     */
    std::string serialize() const {
        json j;
        j["command"] = command;
        j["params"] = params;
        if(!request_id.empty())j["request_id"] = request_id;
        return j.dump();
    }

    /**
     * @brief deserialization from JSON
     */
    static DaemonCommand deserialize(const std::string& str) {
        json j = json::parse(str);
        if(!j.is_object())throw std::invalid_argument("request must be an object");
        if(j.contains("schema_version") && j["schema_version"]!="r2r.api.request.v1")
            throw std::invalid_argument("unsupported API request schema_version");
        DaemonCommand cmd;
        cmd.command = j.value("command", "");
        cmd.params = j.value("params", json::object());
        cmd.request_id = j.value("request_id", std::string());
        if(cmd.request_id.size()>128)throw std::invalid_argument("request_id exceeds 128 bytes");
        if(!cmd.params.is_object())throw std::invalid_argument("params must be an object");
        return cmd;
    }
};

/**
 * @brief Daemon Response
 */
struct DaemonResponse {
    bool success = false;
    std::string message;
    json data = json::object();
    std::string request_id;
    std::string error_code;

    /**
     * @brief Created Successful Response
     */
    static DaemonResponse ok(const std::string& msg, const json& result = json::object()) {
        DaemonResponse resp;
        resp.success = true;
        resp.message = msg;
        resp.data = result;
        return resp;
    }

    /**
     * @brief Creates the wrong response with structured data.
     * result can carry the valid/issues paragraph and use the same data structure as the successful response.
     */
    static DaemonResponse error(const std::string& msg, const json& result = json::object(),
                                const std::string& code = "COMMAND_FAILED") {
        DaemonResponse resp;
        resp.success = false;
        resp.error_code = code;
        resp.message = msg;
        resp.data = result;
        return resp;
    }

    /**
     * @brief sequence to JSON string
     */
    std::string serialize() const {
        return document().dump();
    }

    json document() const {
        const bool rejected=data.is_object() && data.contains("accepted") && data["accepted"]==false;
        const bool ok=success && !rejected;
        json result={{"schema_version","r2r.api.response.v1"},{"request_id",request_id},
                     {"success",ok},{"message",message},{"data",data},{"error",nullptr}};
        if(!ok) {
            const auto code=data.is_object()?data.value("code",error_code.empty()?std::string("COMMAND_FAILED"):error_code)
                                            :(error_code.empty()?std::string("COMMAND_FAILED"):error_code);
            result["error"]={{"code",code},{"message",data.is_object()?data.value("message",message):message},
                             {"details",data},{"retryable",code=="STORE_BUSY" || code=="OPERATION_PENDING"}};
        }
        return result;
    }

    /**
     * @brief deserialization from JSON
     */
    static DaemonResponse deserialize(const std::string& str) {
        json j = json::parse(str);
        DaemonResponse resp;
        resp.success = j.value("success", false);
        resp.message = j.value("message", "");
        resp.data = j.value("data", json::object());
        resp.request_id = j.value("request_id",std::string());
        if(j.contains("error") && j["error"].is_object())resp.error_code=j["error"].value("code",std::string());
        return resp;
    }
};

/**
 * @brief Daemon Event (for broadcasting)
 */
struct DaemonEvent {
    std::string event;
    json data;

    /**
     * @brief sequence to JSON string
     */
    std::string serialize() const {
        json j;
        j["event"] = event;
        j["data"] = data;
        return j.dump();
    }
};

} // namespace core
} // namespace r2r
