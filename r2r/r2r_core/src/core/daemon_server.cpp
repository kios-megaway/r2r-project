#include "r2r/hardware/resource_telemetry.hpp"
#include "r2r/collab/task_goal.hpp"
#include "r2r/collab/operation_observation.hpp"
/**
 * @file daemon_server.cpp
 * @brief R2R Damon Server Achieved
 */

#include <r2r/core/daemon_server.hpp>
#include "r2r/core/resource_store.hpp"
#include <r2r/core/r2r_context.hpp>
#include <r2r/core/time_manager.hpp>
#include <r2r/core/primitive_factory.hpp>
#include <r2r/core/primitives.hpp>
#include <r2r/transport/transport_manager.hpp>
#include <r2r/core/msg_types.hpp>
#include <r2r/core/manifest_parser.hpp>   // manifest YAML (with capabilities) for the remote peer
#include <yaml-cpp/yaml.h>
#include <fstream>       // transfer: Read local files as blob
#include <filesystem>
#include <set>           // A white list of sensitive commands.
#include <r2r/collab/collaboration_manager.hpp>
#include <r2r/collab/task_scheduler.hpp>
#include <r2r/collab/task_registry.hpp>
#include <r2r/collab/plan_validator.hpp>
#include <r2r/collab/task_authoring.hpp>
#include <r2r/core/time_barrier.hpp>
#include <r2r/core/python_process_pool.hpp>

#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <optional>

namespace r2r {
namespace core {

DaemonServer::DaemonServer(const DaemonConfig& config)
    : config_(config) {
    spdlog::info("[DaemonServer] Initialized with config:");
    spdlog::info("  Unix Socket: {}", config_.unix_socket_path);
    spdlog::info("  WebSocket: {}:{}", config_.websocket_config.host, config_.websocket_config.port);
}

DaemonServer::~DaemonServer() {
    stop();
}

// Natural separation of thread_local writers for every thread connected. Default empty = does not release progress frames
// (non-flow command, or connection without a writer).
thread_local DaemonServer::ProgressWriter DaemonServer::tl_progress_writer_;

bool DaemonServer::emit_progress(const DaemonResponse& pr) {
    if (tl_progress_writer_) return tl_progress_writer_(pr);
    return true;  // No writer (non-flow connection): Unable to judge and continue permanently
}

namespace {

// -----------------------------------------------------------------------------
// Parameter resolution support for three barrier commands
//
// The reason for this is that ** availability **: the original interface of the barrier recognizes only "microseconds of epoch at the moment of absolute clustering".
// That's the right form for the program, it's completely useless for people -- nobody's gonna count 1757000000000000.
// So here's the support for "5s" / "500ms" / "14:30", which translates to absolute times on the side of daemon.
//
// daemon instead of CLI: The conversion requires ** cluster time ** (after correction).
// The CLI process does not have a TimeManager, nor should it. CLI will use its own uncorrected system.
// The clock calculation benchmark, "in five seconds" becomes "in five seconds" -- just to erase the time sync.
// -----------------------------------------------------------------------------

/// "5s" / "500ms" / "2.5s" / "1m" / "1500" (naked numbers in milliseconds) -> microseconds
std::optional<int64_t> parse_duration_us(const json& v) {
    // The numerical form is explained by ** milliseconds of ** and is consistent with the delay_ms of trigger.
    // The second will make `trigger x 500` and `wait_until in=500` double the 1000.
    if (v.is_number()) {
        double ms = v.get<double>();
        if (ms < 0) return std::nullopt;
        return static_cast<int64_t>(ms * 1000);
    }
    if (!v.is_string()) return std::nullopt;

    std::string s = v.get<std::string>();
    if (s.empty()) return std::nullopt;

    size_t pos = 0;
    double num = 0;
    try {
        num = std::stod(s, &pos);
    } catch (...) {
        return std::nullopt;
    }
    if (num < 0) return std::nullopt;

    std::string unit = s.substr(pos);
    unit.erase(std::remove_if(unit.begin(), unit.end(),
                              [](unsigned char c) { return std::isspace(c); }),
               unit.end());

    double mult_us = 0;
    if (unit.empty() || unit == "ms") mult_us = 1000.0;
    else if (unit == "us") mult_us = 1.0;
    else if (unit == "s") mult_us = 1e6;
    else if (unit == "m" || unit == "min") mult_us = 60e6;
    else if (unit == "h") mult_us = 3600e6;
    else return std::nullopt;

    return static_cast<int64_t>(num * mult_us);
}

/// "HH:MM"/ "HH:MM:SS" - absolute cluster time. The past is counted as ** tomorrow at the same time.**
std::optional<int64_t> parse_wallclock_us(const std::string& s, int64_t now_us) {
    int hh = 0, mm = 0, ss = 0;
    int n = std::sscanf(s.c_str(), "%d:%d:%d", &hh, &mm, &ss);
    if (n < 2) return std::nullopt;
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59) return std::nullopt;

    // ** cluster time ** takes zero points on the day, not the system clock: otherwise the node is corrected, and the clock is closed.
    // "14:30" falls at different absolute times on each node, and multi-node agreements expire at the same time.
    std::time_t now_sec = static_cast<std::time_t>(now_us / 1000000);
    std::tm lt{};
    localtime_r(&now_sec, &lt);
    lt.tm_hour = hh;
    lt.tm_min = mm;
    lt.tm_sec = ss;
    std::time_t target_sec = std::mktime(&lt);
    if (target_sec == static_cast<std::time_t>(-1)) return std::nullopt;

    int64_t target_us = static_cast<int64_t>(target_sec) * 1000000;
    // It's over until tomorrow. It's more " than ", but it's really an accident to run "00:30" late at night.
    if (target_us <= now_us) target_us += 24LL * 3600 * 1000000;
    return target_us;
}

/// BarrierResult -> JSON. The three orders are shared and field names are consistent to facilitate script determination.
json barrier_result_json(const BarrierResult& r) {
    json d;
    d["reached"] = r.reached;
    d["reason"] = r.reason;
    d["target_us"] = r.target_us;
    d["actual_us"] = r.actual_us;
    // skew = Actual - target. The barrier accuracy looks at this, not reached -
    // reached=true just said it wasn't time-out, it couldn't be right.
    d["skew_us"] = r.skew_us;
    // Watered_us taken from stage_clock, not related to cluster time.
    // It's not in line with (target - cluster time at entry) and it's just evidence of corrections that have taken place on the way.
    d["waited_us"] = r.waited_us;
    d["retargeted"] = r.retargeted;
    // Whether or not the time frame is credible. Both fallback times mean only within this node --
    // The accuracy limit of the barrier is the quality of time synchronization, which must be visible to the caller.
    d["ntp_authority"] = r.ntp_authority;
    d["cluster_synced"] = r.cluster_synced;
    if (r.latched) {
        d["latched"] = true;
        d["latched_ago_us"] = r.latched_ago_us;
    }
    if (r.expected > 0) {
        d["expected"] = r.expected;
        d["arrived"] = r.arrived;
        d["arrived_count"] = r.arrived.size();
        if (!r.missing.empty()) d["missing"] = r.missing;
        if (r.pruned_stale > 0) d["pruned_stale"] = r.pruned_stale;
    }
    return d;
}

}  // namespace

void DaemonServer::initialize_services(
    std::shared_ptr<R2RContext> context,
    std::shared_ptr<transport::TransportManager> transport_mgr,
    std::shared_ptr<collab::CollaborationManager> collab_mgr,
    std::shared_ptr<collab::TaskScheduler> task_scheduler,
    std::shared_ptr<collab::TaskRegistry> task_registry,
    std::shared_ptr<TimeBarrier> time_barrier) {

    context_ = context;
    transport_mgr_ = transport_mgr;
    collab_mgr_ = collab_mgr;
    task_scheduler_ = task_scheduler;
    task_registry_ = task_registry;
    time_barrier_ = time_barrier;

    spdlog::info("[DaemonServer] Services initialized");
}

bool DaemonServer::start() {
    if (running_.load()) {
        spdlog::warn("[DaemonServer] Already running");
        return false;
    }

    spdlog::info("[DaemonServer] Starting...");

    // Start WebSocket server
    if (config_.enable_websocket) {
        websocket_server_ = std::make_unique<WebSocketServer>(config_.websocket_config);
        websocket_server_->set_command_handler(
            [this](const DaemonCommand& cmd) { return handle_command(cmd); }
        );
        if(!local_token_.empty())websocket_server_->set_event_authenticator([this](const DaemonCommand& cmd) {
            return cmd.params.contains("__token") && cmd.params["__token"].is_string() &&
                cmd.params["__token"]==local_token_;
        });
        // Fluid command (transfer): WS side worker thread running, emit echoing tl_process_writer_
        // Repeat the same multi-framed progress mechanism (handle_committee) as unix socket
        // handler to emit_progress→ tl_progress_writer_. emit returns false (client)
        // Disconnected) transmits to the transfer layer to abort.
        websocket_server_->set_streaming_predicate([](const std::string& c) {
            if(c=="memory" || c=="capability_catalog" || c=="session_trace")return true;
            return c == "scheduler_status" || c == "scheduler_migrate" || c == "network_status" || c == "channel_capture" || c == "resource_snapshot" || c == "session_stream" || c == "session_debug" || c == "session_snapshot" || c == "session_logs" || c == "session_payload" || c == "session_artifact" || c == "task_run_lookup" || c == "session_events" || c == "session_report" || c == "conversation_status" || c == "conversation_snapshot" || c == "conversation_events" || c == "arbitration_describe" || c == "session_inspect" || c == "describe_primitive" || c == "list_primitives" || c == "validate_plan" || c == "task_register" || c == "step_get" || c == "step_configure" || c == "step_restart" || c == "step_bind_resource" || c == "task_run" || c == "task_load" || c == "task_reload" || c == "resource_import" || c == "transfer_file" || c == "pull_file" || c == "wait_for" ||
                   c == "wait_until" || c == "distributed_barrier";
        });
        websocket_server_->set_streaming_command_handler(
            [this](const DaemonCommand& cmd,
                   const WebSocketServer::ProgressEmit& emit) -> DaemonResponse {
                // thread_local progress writer (this worker thread only): transfer handler
                // Transfer emit_progress en route to write a frame of is_final:false. Return to false= client disconnected.
                tl_progress_writer_ = [&emit](const DaemonResponse& pr) -> bool {
                    return emit(pr);
                };
                DaemonResponse r = handle_command(cmd);
                tl_progress_writer_ = nullptr;  // Clear and avoid emit.
                return r;
            });

        if (!websocket_server_->start()) {
            spdlog::error("[DaemonServer] Failed to start WebSocket server");
            return false;
        }
        spdlog::info("[DaemonServer] WebSocket server started on {}:{}",
                     config_.websocket_config.host, config_.websocket_config.port);
    }

    // Start Unix Socket server
    if (config_.enable_unix_socket) {
        // Remove old socket file
        unlink(config_.unix_socket_path.c_str());

        unix_socket_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        if (unix_socket_fd_ < 0) {
            spdlog::error("[DaemonServer] Failed to create Unix socket");
            return false;
        }

        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, config_.unix_socket_path.c_str(), sizeof(addr.sun_path) - 1);

        if (bind(unix_socket_fd_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            spdlog::error("[DaemonServer] Failed to bind Unix socket");
            close(unix_socket_fd_);
            return false;
        }

        if (listen(unix_socket_fd_, 5) < 0) {
            spdlog::error("[DaemonServer] Failed to listen on Unix socket");
            close(unix_socket_fd_);
            return false;
        }

        // running_ must position ** before the start-up **.
        //
        // The accept thread cycle is `while (running_.load())`, which was finished here.
        // _Other Organiser _Other Organiser
        // The consequences are hidden: bind/listen is finished, socket files exist, client connect()
        // backlog ** can succeed with **, but there's no connection. accept(), so the client hangs up to
        // Timeout, and daemon here is the usual printout of "Started successfully".
        // 10 is measured to hit 1 several times (log feature: thread started follows thread stopped).
        running_.store(true);

        unix_socket_thread_ = std::make_unique<std::thread>(&DaemonServer::unix_socket_thread, this);
        spdlog::info("[DaemonServer] Unix socket server started on {}", config_.unix_socket_path);
    }

    // The branch above will not be executed when the unix socket is not enabled.
    // store is et cetera, repeat without side effects.
    running_.store(true);
    spdlog::info("[DaemonServer] Started successfully");
    return true;
}

void DaemonServer::stop() {
    if (!running_.load()) {
        return;
    }

    spdlog::info("[DaemonServer] Stopping...");
    running_.store(false);

    // Stop WebSocket Server
    if (websocket_server_) {
        websocket_server_->stop();
        websocket_server_.reset();
    }

    // Stop Unix Socket Server
    if (unix_socket_fd_ >= 0) {
        close(unix_socket_fd_);
        unix_socket_fd_ = -1;
    }

    if (unix_socket_thread_ && unix_socket_thread_->joinable()) {
        unix_socket_thread_->join();
    }

    close_step_management();
    unlink(config_.unix_socket_path.c_str());
    spdlog::info("[DaemonServer] Stopped");
}

void DaemonServer::broadcast_task_event(const nlohmann::json& event) {
    if(!websocket_server_ || !websocket_server_->connection_count())return;
    DaemonEvent ev;ev.event="task_update";ev.data=event;websocket_server_->broadcast_event(ev);
}
void DaemonServer::broadcast_log_event(const nlohmann::json& log_entry) {
    if(task_scheduler_)task_scheduler_->observe_debug_log(log_entry);
    if (!websocket_server_) return;
    DaemonEvent ev;
    ev.event = "task_log";
    ev.data = log_entry;
    websocket_server_->broadcast_event(ev);
}

nlohmann::json DaemonServer::memory_command(nlohmann::json params) {
    auto target=params.value("node",std::string());
    if(target.empty())if(const char* value=std::getenv("R2R_MEMORY_NODE"))target=value;
    if(target.size()>256 || target.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-@")!=std::string::npos)
        throw MemoryError("INVALID_ARGUMENT","memory node must be one exact node UUID");
    params.erase("node");
    if(!target.empty() && context_ && target!=context_->manifest().uuid) {
        if(!transport_mgr_)throw MemoryError("RUNTIME_UNAVAILABLE","memory transport unavailable");
        if(!context_->config().require_auth)throw MemoryError("UNAUTHORIZED","remote memory requires authenticated cluster RPC");
        auto reply=transport_mgr_->call_remote_primitive(target,"__memory_v1__",params.dump(),context_->manifest().uuid);
        if(!reply.success)throw MemoryError(reply.data.value("code",std::string("MEMORY_UNAVAILABLE")),reply.message);
        return reply.data;
    }
    std::shared_ptr<MemoryStore> store;
    {
        std::lock_guard<std::mutex> lock(memory_mutex_);
        if(!memory_store_)memory_store_=std::make_shared<MemoryStore>(config_.memory_path.empty()?config_.unix_socket_path+".memory.sqlite3":config_.memory_path);
        store=memory_store_;
    }
    return store->call(params);
}

DaemonResponse DaemonServer::handle_command(const DaemonCommand& cmd) {
    spdlog::debug("[DaemonServer] Handling command: {}", cmd.command);

    // Local access rights: When local_auth opens (local_token_ non-empty), sensitive commands must match
    // __token. Read-only commands (status/list/session, etc.) are exempted for ease of transport. Sensitivity = will
    // Changes the status or triggers the execution/transmit/off. CLI automatically reads and injects __token from the token file.
    if(!cmd.params.is_object())return DaemonResponse::error("params must be an object",json::object(),"INVALID_ARGUMENT");
    if (!local_token_.empty()) {
        static const std::set<std::string> kSensitive = {
            "memory", "capability_catalog", "session_trace", "scheduler_status", "scheduler_migrate", "network_status", "resource_snapshot", "session_events", "arbitration_describe", "conversation_status", "conversation_snapshot", "conversation_events", "conversation_reply", "conversation_reset", "conversation_output_receipt", "session_inspect", "session_report", "list_sessions", "task_devices", "list_primitives", "describe_primitive", "validate_plan",
            "session_io", "channel_capture", "session_stream", "session_debug", "session_payload", "session_artifact", "session_snapshot", "task_run_lookup", "session_logs", "task_list", "task_get", "task_register", "task_remove", "task_load", "task_reload", "task_run",
            "resource_import", "resource_list", "resource_get", "step_bind_resource", "step_list", "step_get", "step_configure", "step_restart", "shutdown", "task_event", "inject_plan", "execute_task", "warmup_task", "cancel",
            "start_task", "submit_goal", "goal_status",
            "transfer_file", "pull_file", "load_project", "reload_project",
            "signal", "trigger", "issue_key", "call_remote_blob",
            "job_run", "job_stop", "job_enable", "job_disable", "job_reset",
            "workflow_start", "workflow_cancel", "workflow_reconcile", "workflow_publish", "reconcile_task_device", "query_task_device"
        };
        if (kSensitive.count(cmd.command)) {
            std::string tok = cmd.params.value("__token", std::string(""));
            if (tok != local_token_) {
                spdlog::warn("[DaemonServer] '{}' rejected: missing/invalid local token", cmd.command);
                return DaemonResponse::error("unauthorized: local_auth on, valid --token required",json::object(),"UNAUTHORIZED");
            }
        }
    }

    try {
        if(cmd.command=="memory") {
            try {
                auto params=cmd.params;params.erase("__token");
                return DaemonResponse::ok("Memory",memory_command(std::move(params)));
            }catch(const MemoryError& error){return DaemonResponse::error(error.what(),json::object(),error.code);}
            catch(const std::exception& error){return DaemonResponse::error(error.what(),json::object(),"INVALID_ARGUMENT");}
        }
        if(cmd.command=="scheduler_migrate") {
            if(!task_scheduler_)return DaemonResponse::error("scheduler unavailable");
            try {return DaemonResponse::ok("Replica affinity migrated",task_scheduler_->migrate_replica(cmd.params));}
            catch(const std::exception& error) {return DaemonResponse::error(error.what(),json::object(),"INVALID_ARGUMENT");}
        }
        if (cmd.command == "scheduler_status") {
            if(!context_)return DaemonResponse::error("Runtime unavailable");
            size_t offset=0,limit=64;
            for(const auto* field:{"offset","limit"})if(cmd.params.contains(field)) {
                const auto& value=cmd.params[field];
                if(!value.is_number_integer() || value.get<double>()<0 || value.get<double>()>1000000)
                    return DaemonResponse::error("Invalid scheduler pagination",json::object(),"INVALID_ARGUMENT");
                (std::string(field)=="offset"?offset:limit)=value.get<size_t>();
            }
            if(!limit || limit>256)return DaemonResponse::error("Scheduler limit must be between 1 and 256",json::object(),"INVALID_ARGUMENT");
            auto result=context_->scheduling_profiles().snapshot(offset,limit);
            result["node_uid"]=context_->manifest().uuid;
            result["placement_policy"]="stsa";
            result["replica_placement_policy"]="virtual_queues";
            result["routing_policy"]="task_service_binding_with_opt_in_replica_pools";
            result["profile_bid_adjustment"]=true;
            result["automatic_replication"]=true;
            result["replication_scope"]="opt_in_python_task_services";
            result["replica_pools"]=task_scheduler_?task_scheduler_->replica_status():json::array();
            result["automatic_handoff"]=true;
            result["handoff_scope"]="acknowledged_requests_and_partitioned_stream_frame_boundaries";
            result["automatic_stream_scale_in"]=true;
            result["stream_recovery"]="durable_local_ledger_with_acknowledged_peer_replication";
            result["stream_publication"]="at_least_once";
            result["replica_state_sync"]="partitioned_snapshots_and_mergeable_deltas";
            result["profile_scope"]="finite_worker_invocations";
            return DaemonResponse::ok("Scheduler status",result);
        }
        if (cmd.command == "network_status") {
            if (!transport_mgr_) return DaemonResponse::error("transport unavailable", json::object(), "RUNTIME_UNAVAILABLE");
            return DaemonResponse::ok("Network status", transport_mgr_->network_status());
        }
        if (cmd.command == "resource_snapshot") {
            if (!task_scheduler_) return DaemonResponse::error("scheduler unavailable", json::object(), "RUNTIME_UNAVAILABLE");
            try {
                return DaemonResponse::ok("Runtime resources", task_scheduler_->resource_snapshot(cmd.params));
            } catch (const std::invalid_argument& e) {
                return DaemonResponse::error(e.what(), json::object(), "INVALID_ARGUMENT");
            }
        }
        static const std::set<std::string> task_commands={"task_list","task_get","task_register","task_remove","task_load","task_reload","task_run","task_run_lookup"};
        if(task_commands.count(cmd.command))return handle_task_management(cmd);
        if(cmd.command=="resource_import" || cmd.command=="resource_list" || cmd.command=="resource_get") {
            try {
                ResourceStore store;
                if(cmd.command=="resource_list") {
                    for(const auto* key:{"offset","limit"})if(cmd.params.contains(key) &&
                        (!cmd.params[key].is_number_integer() || cmd.params[key].get<int64_t>()<0))
                        return DaemonResponse::error(std::string(key)+" must be a nonnegative integer",json::object(),"INVALID_ARGUMENT");
                    return DaemonResponse::ok("Installed resources",store.list(cmd.params.value("offset",size_t(0)),cmd.params.value("limit",size_t(100))));
                }
                if(cmd.command=="resource_get")return DaemonResponse::ok("Resource package",store.get(cmd.params.at("package_id").get<std::string>()));
                return DaemonResponse::ok("Resource package installed",store.import_package(cmd.params.at("source").get<std::string>(),
                    cmd.params.at("request_id").get<std::string>(),cmd.cancelled));
            } catch(const ResourceStoreError& e) {return DaemonResponse::error(e.what(),json::object(),e.code);}
              catch(const std::exception& e) {return DaemonResponse::error(e.what(),json::object(),"INVALID_PACKAGE");}
        }
        if(cmd.command=="step_bind_resource")return handle_step_management(cmd);
        if(cmd.command=="step_list" || cmd.command=="step_get" || cmd.command=="step_configure" || cmd.command=="step_restart")
            return handle_step_management(cmd);
        if (cmd.command == "channel_capture") {
            if (!task_scheduler_) return DaemonResponse::error("scheduler unavailable", json::object(), "RUNTIME_UNAVAILABLE");
            try { auto options = cmd.params; options.erase("__token"); return DaemonResponse::ok("Channel capture", task_scheduler_->channel_capture(options)); }
            catch (const std::invalid_argument& e) { return DaemonResponse::error(e.what(), json::object(), "INVALID_CAPTURE"); }
            catch (const std::exception& e) { return DaemonResponse::error(e.what(), json::object(), "CAPTURE_FAILED"); }
        }
        if(cmd.command=="session_stream" || cmd.command=="session_debug" || cmd.command=="session_snapshot" || cmd.command=="session_logs" || cmd.command=="session_payload" || cmd.command=="session_artifact") {
            if(!task_scheduler_)return DaemonResponse::error("scheduler unavailable",json::object(),"RUNTIME_UNAVAILABLE");
            try {
                auto number=[&](const char* key,size_t fallback) {
                    if(!cmd.params.contains(key))return fallback;
                    const auto& v=cmd.params[key];
                    if(!v.is_number_integer() || v.get<int64_t>()<0)throw std::invalid_argument(std::string(key)+" must be a nonnegative integer");
                    return v.get<size_t>();
                };
                if(cmd.command=="session_artifact")return DaemonResponse::ok("Artifact segment",task_scheduler_->journal().read_artifact(
                    cmd.params.at("artifact_id").get<std::string>(),number("offset",0),number("limit",65536)));
                const auto sid=cmd.params.at("session_id").get<std::string>();
                if(sid.empty() || sid.size()>128 || sid.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos)
                    throw std::invalid_argument("invalid session_id");
                if(!task_scheduler_->journal().get_session(sid))return DaemonResponse::error("unknown session",json::object(),"SESSION_NOT_FOUND");
                if(cmd.command=="session_debug") {
                    const auto action=cmd.params.value("action",std::string("get"));
                    if(cmd.params.contains("expected_revision"))number("expected_revision",0);
                    return DaemonResponse::ok("Debug state",action=="get"?task_scheduler_->debug_state(sid):task_scheduler_->debug_control(sid,action,cmd.params));
                }
                if(cmd.command=="session_stream")return DaemonResponse::ok("Stream sample",task_scheduler_->capture_stream(sid,
                    cmd.params.at("step_id").get<std::string>(),cmd.params.at("port").get<std::string>(),number("timeout_ms",1000),number("max_bytes",65536)));
                if(cmd.command=="session_payload")return DaemonResponse::ok("Event payload segment",task_scheduler_->journal().event_payload(sid,
                    number("cursor",0),number("offset",0),number("limit",65536)));
                if(cmd.command=="session_snapshot") {
                    auto snapshot=task_scheduler_->journal().snapshot(sid);
                    const auto offset=number("offset",0),limit=number("limit",100);
                    if(!limit || limit>1000)throw std::invalid_argument("limit must be 1..1000");
                    if(cmd.params.contains("expected_cursor") && number("expected_cursor",0)!=snapshot["cursor"].get<size_t>())
                        return DaemonResponse::error("snapshot changed; restart pagination",json::object(),"SNAPSHOT_CHANGED");
                    const auto total=std::max({snapshot["steps"].size(),snapshot["structure"].size(),snapshot["details"].size()});
                    if(offset>total)throw std::invalid_argument("offset exceeds snapshot collections");
                    for(const auto* key:{"steps","structure","details"}) {
                        const auto count=snapshot[key].size();
                        snapshot[std::string("total_")+key]=count;
                        json page=json::array();
                        for(size_t i=offset;i<std::min(count,offset+limit);++i)page.push_back(std::move(snapshot[key][i]));
                        snapshot[key]=std::move(page);
                    }
                    snapshot["next_offset"]=std::min(total,offset+limit);snapshot["has_more"]=offset+limit<total;
                    auto shrink=[&](json& event) {
                        if(event.dump().size()>65536) {
                            const auto cursor=event.value("journal_cursor",uint64_t(0));event.erase("result");
                            event["payload_omitted"]=true;event["payload_ref"]={{"session_id",sid},{"cursor",cursor}};
                        }
                    };
                    for(const auto* key:{"steps","structure","details"})for(auto& event:snapshot[key])shrink(event);
                    if(snapshot["definition"].dump().size()>65536)snapshot["definition"]={{"payload_ref",{{"session_id",sid},{"cursor",snapshot["definition_cursor"]},{"pointer","/result"}}}};
                    // Runtime readiness is advisory; the journal state above is atomic at cursor.
                    if(cmd.params.value("include_runtime",false))snapshot["runtime"]=task_scheduler_->execution_readiness(sid);
                    if(snapshot.dump().size()>3*1024*1024)return DaemonResponse::error("snapshot page too large; lower limit",{{"cursor",snapshot["cursor"]}},"PAGE_TOO_LARGE");
                    return DaemonResponse::ok("Consistent execution snapshot",snapshot);
                }
                auto page=task_scheduler_->journal().events_page(sid,number("after",0),number("limit",100));
                json logs=json::array();for(const auto& event:page["events"])if(event.value("status",std::string())=="LOG")logs.push_back(event);
                page["events"]=std::move(logs);page["coverage"]="debug_sessions_only";
                return DaemonResponse::ok("Session logs",page);
            }catch(const std::exception& e){return DaemonResponse::error(e.what(),json::object(),std::string(e.what()).rfind("DEBUG_",0)==0?std::string(e.what()):"INVALID_ARGUMENT");}
        }
        if(cmd.command=="session_events" || cmd.command=="session_inspect") {
            if(!task_scheduler_)return DaemonResponse::error("scheduler unavailable",json::object(),"RUNTIME_UNAVAILABLE");
            try {
                const auto sid=cmd.params.at("session_id").get<std::string>();
                if(sid.empty() || sid.size()>128 || sid.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos)
                    throw std::invalid_argument("invalid session_id");
                if(cmd.command=="session_inspect") {
                    if(!task_scheduler_->journal().get_session(sid))
                        return DaemonResponse::error("unknown session",json::object(),"SESSION_NOT_FOUND");
                    return DaemonResponse::ok("Session runtime snapshot",task_scheduler_->inspect_session(sid,cmd.params.value("include_data",false)));
                }
                auto number=[&](const char* key,size_t fallback) {
                    if(!cmd.params.contains(key)) return fallback;
                    const auto& value=cmd.params[key];
                    if(!value.is_number_integer() || value.get<int64_t>()<0)
                        throw std::invalid_argument(std::string(key)+" must be a nonnegative integer");
                    return static_cast<size_t>(value.get<uint64_t>());
                };
                auto page=task_scheduler_->journal().events_page(sid,number("after",0),number("limit",100));
                if(page["total"]==0)return DaemonResponse::error("unknown session",json::object(),"SESSION_NOT_FOUND");
                return DaemonResponse::ok("Session events",page);
            } catch(const std::exception& e) {return DaemonResponse::error(e.what(),json::object(),"INVALID_ARGUMENT");}
        }
        if(cmd.command=="conversation_status" || cmd.command=="conversation_snapshot" || cmd.command=="conversation_events" || cmd.command=="conversation_reset" || cmd.command=="conversation_output_receipt" || cmd.command=="conversation_reply") {
            if(!task_scheduler_)return DaemonResponse::error("scheduler unavailable",json::object(),"RUNTIME_UNAVAILABLE");
            try {
                if(cmd.command=="conversation_reply") {
                    const auto& text=cmd.params.at("text");
                    if(!text.is_string() || text.get<std::string>().empty() || text.get<std::string>().size()>4096)throw std::invalid_argument("text must contain 1..4096 UTF-8 bytes");
                    task_scheduler_->conversation_query("conversation_snapshot",cmd.params);
                    json event={{"event_id",cmd.params.at("event_id")},{"type","text.final"},{"data",{{"text",text}}}};
                    if(cmd.params.contains("clarification_id"))event["correlation"]={{"clarification_id",cmd.params["clarification_id"]}};
                    return DaemonResponse::ok("Conversation input admission",task_scheduler_->submit_task_event(cmd.params.at("session_id").get<std::string>(),cmd.params.at("source").get<std::string>(),event));
                }
                return DaemonResponse::ok("Conversation",task_scheduler_->conversation_query(cmd.command,cmd.params));
            } catch(const std::exception& e){return DaemonResponse::error(e.what(),json::object(),"INVALID_ARGUMENT");}
        }
        if(cmd.command=="capability_catalog" || cmd.command=="session_trace") {
            if(!task_scheduler_)return DaemonResponse::error("scheduler unavailable",json::object(),"RUNTIME_UNAVAILABLE");
            try {
                return DaemonResponse::ok("Harness",cmd.command=="capability_catalog"?
                    task_scheduler_->capability_catalog(cmd.params):task_scheduler_->session_trace(cmd.params));
            }catch(const std::exception& e){return DaemonResponse::error(e.what(),json::object(),"INVALID_ARGUMENT");}
        }
        if(cmd.command=="arbitration_describe") {
            if(!task_scheduler_)return DaemonResponse::error("scheduler unavailable",json::object(),"RUNTIME_UNAVAILABLE");
            try {
                auto limit=cmd.params.value("limit",json(64));
                if(!limit.is_number_integer() || limit<1 || limit>128)throw std::invalid_argument("limit must be 1..128");
                return DaemonResponse::ok("Arbitration capability contract",task_scheduler_->describe_arbitration(
                    cmd.params.at("session_id").get<std::string>(),cmd.params.value("scope_path",std::string("/task")),
                    cmd.params.value("after",std::string()),limit.get<size_t>(),cmd.params.value("details",true)));
            } catch(const std::exception& e){return DaemonResponse::error(e.what(),json::object(),"INVALID_ARGUMENT");}
        }
        if(cmd.command=="session_io") {
            try {return DaemonResponse::ok("Task IO",task_scheduler_->task_io(cmd.params));}
            catch(const std::exception& e){return DaemonResponse::error(e.what());}
        }
        if(cmd.command=="task_event") {
            if(!task_scheduler_)return DaemonResponse::error("scheduler unavailable",json::object(),"RUNTIME_UNAVAILABLE");
            try {
                auto result=task_scheduler_->submit_task_event(
                    cmd.params.at("session_id").get<std::string>(),cmd.params.at("source").get<std::string>(),cmd.params.at("event"));
                if(!result.value("accepted",false) && result.contains("reason") && !result.contains("code")) {
                    auto code=result["reason"].get<std::string>();
                    std::transform(code.begin(),code.end(),code.begin(),[](unsigned char c){return std::toupper(c);});
                    result["code"]=code;
                }
                return DaemonResponse::ok("Task event admission",result);
            }catch(const std::exception& e){return DaemonResponse::error(e.what(),json::object(),"INVALID_EVENT");}
        }
        if(cmd.command=="task_devices" || cmd.command=="reconcile_task_device" || cmd.command=="query_task_device") {
            if(!task_scheduler_)return DaemonResponse::error("Task scheduler not initialized");
            if(cmd.command=="task_devices")return DaemonResponse::ok("Device actions",
                {{"actions",task_scheduler_->device_actions(cmd.params.is_object()?cmd.params.value("activation_id",std::string()):std::string())}});
            if(cmd.command=="query_task_device") {
                if(!cmd.params.contains("activation_id") || !cmd.params["activation_id"].is_string())
                    return DaemonResponse::error("query_task_device requires activation_id");
                return DaemonResponse::ok("Original service receipt query; no action replay",
                    task_scheduler_->query_device(cmd.params["activation_id"]));
            }
            if(!cmd.params.contains("activation_id") || !cmd.params["activation_id"].is_string() ||
               !cmd.params.contains("receipt") || !cmd.params["receipt"].is_object())
                return DaemonResponse::error("reconcile_task_device requires activation_id and a controller stop receipt");
            return DaemonResponse::ok("Device action reconciled; original task is not replayed",
                {{"action",task_scheduler_->reconcile_device(cmd.params["activation_id"],cmd.params["receipt"])}});
        }
        if (cmd.command.rfind("workflow_", 0) == 0) {
            static const std::set<std::string> methods = {
                "definitions", "start", "get", "list", "cancel", "reconcile", "publish", "events", "calls", "devices"};
            auto method = cmd.command.substr(9);
            if (!methods.count(method)) return DaemonResponse::error("unknown workflow command");
            if (!workflow_fn_) return DaemonResponse::error("workflow service disabled; launch daemon with --workflow-config FILE");
            auto params = cmd.params;
            params.erase("__token");
            return DaemonResponse::ok("workflow " + method, workflow_fn_(method, params));
        }
        CommandType type = cmd.type();

        switch (type) {
            case CommandType::STATUS: {
                json status;
                status["running"] = running_.load();
                status["runtime_features"] = {"r2r.arbitration.v1","r2r.arbitration.v2","r2r.arbitration.contract.v1","r2r.conversation.memory.v1","r2r.conversation.stream.v1","r2r.arbitration.observations.v1"};
                status["node_id"] = context_ ? context_->manifest().uuid : "unknown";
                status["websocket_connections"] = websocket_server_ ? websocket_server_->connection_count() : 0;

                // Time state. The correction on the HotSync node changes only its own offset, not these fields.
                // Could not verify whether the synchronisation from the external cluster really reaches the opposite end –
                // If you look at the author's response, it's like accepting its own account.
                if (context_) {
                    const auto resources = context_->get_resource_status();
                    status["resources"] = r2r::hardware::resource_telemetry_json(resources);
                    status["battery_soc"] = resources.battery_soc;
                    status["battery_known"] = resources.battery_soc_known();
                    status["ready"] = context_->project_ready();
                    status["starting"] = context_->project_starting();
                    status["time_us"] = context_->time().get_time_us();
                    status["time_offset_us"] = context_->time().get_offset_us();
                    // ntp_authority is separated from cluster_synced: the former is the external time portal.
                    // The latter is second-hand time. Combining a field will mask the accumulation of multi-jump-transtask errors.
                    status["ntp_authority"] = context_->time().is_ntp_synced();
                    status["cluster_synced"] = context_->time().is_cluster_synced();

                    // Security / Identity: One glance at the security of this node.
                    json sec;
                    sec["role"] = context_->config().role;
                    sec["require_auth"] = context_->config().require_auth;
                    sec["encrypt"] = context_->config().encrypt;
                    sec["local_auth"] = context_->config().local_auth;
                    sec["current_key_id"] = context_->keys().current_key_id();
                    sec["has_valid_key"] = context_->keys().has_valid_key();
                    status["security"] = sec;
                    // Grouping labels (node status).
                    json grps = json::array();
                    for (const auto& g : context_->manifest().groups) grps.push_back(g);
                    status["groups"] = grps;
                }
                return DaemonResponse::ok("Status retrieved", status);
            }

            case CommandType::LIST_TASKS: {
                if (!task_registry_) {
                    return DaemonResponse::error("Task registry not initialized");
                }
                json tasks = json::array();
                auto task_list = task_registry_->list_tasks();
                for (const auto& task : task_list) {
                    tasks.push_back(task);
                }
                return DaemonResponse::ok("Tasks listed", tasks);
            }

            case CommandType::LIST_PEERS: {
                if (!transport_mgr_) {
                    return DaemonResponse::error("Transport manager not initialized");
                }
                // Optional uuid: `list peers <id>` only check the device and ** takes the initiative to pull a remote manifest**
                // The remote capacity does not follow a heartbeat, but is based on uuid
                // __manifest__ RPC pull - only peer for which specified / needs details, avoid all
                // peer synchronizes the RPC drag list one by one.
                std::string want_uuid = cmd.params.value("uuid", std::string());
                bool detail = cmd.params.value("detail", false) || !want_uuid.empty();

                // A list of the capabilities of a peer (best-effort: No / timeout, no error, no interruption).
                // Just capabilities[].id, read directly with yaml-cpp, don't smuggle some ManifestParser.
                auto fetch_caps = [&](const std::string& uuid) -> json {
                    json caps = json::array();
                    auto yaml = transport_mgr_->get_remote_manifest(uuid);
                    if (!yaml || yaml->empty()) return caps;
                    try {
                        YAML::Node root = YAML::Load(*yaml);
                        if (root["capabilities"] && root["capabilities"].IsSequence()) {
                            for (const auto& c : root["capabilities"]) {
                                if (c["id"]) caps.push_back(c["id"].as<std::string>());
                            }
                        }
                    } catch (...) { /* Parsing failed. Empty capacity, without prejudice to the remaining fields */ }
                    return caps;
                };

                json peers = json::array();
                auto peer_list = transport_mgr_->get_peers();
                bool matched = false;
                for (const auto& p : peer_list) {
                    if (!want_uuid.empty() && p.uuid != want_uuid) continue;
                    matched = true;
                    json peer;
                    peer["uuid"] = p.uuid;
                    peer["ip"] = p.ip;
                    peer["grpc_port"] = p.grpc_port;
                    peer["link_measured"] = p.link.measured;
                    peer["bandwidth_measured"] = p.link.bandwidth_measured;
                    peer["link_sample_age_ms"] = p.link.sample_age_ms;
                    // Numeric legacy fields require the validity flags above.
                    peer["rtt_ms"] = p.link.rtt_ms;
                    peer["packet_loss_rate"] = p.link.packet_loss_rate;
                    peer["jitter_ms"] = p.link.jitter_ms;
                    peer["bandwidth_mbps"] = p.link.bandwidth_mbps;
                    peer["bandwidth_std_mbps"] = p.link.bandwidth_std_mbps;
                    peer["current_distance"] = p.link.current_distance;
                    peer["resources"] = r2r::hardware::resource_telemetry_json(p.status);
                    peer["battery_soc"] = p.status.battery_soc;
                    peer["battery_known"] = p.status.battery_soc_known();
                    peer["ready"] = p.ready;
                    peer["starting"] = p.starting;
                    peer["cpu_usage"] = p.status.cpu_usage;
                    peer["ram_usage"] = p.status.ram_usage;
                    peer["available_ram_mb"] = p.status.available_ram_mb;
                    peer["temperature_c"] = p.status.temperature_c;
                    peer["loaded_models"] = p.status.loaded_models;
                    // Capability: Detailed mode (designated uuid) only pulls automatically, list mode leaves blank and hints to list peers <id>
                    if (detail) peer["capabilities"] = fetch_caps(p.uuid);
                    peers.push_back(peer);
                }
                json data;
                data["peers"] = peers;
                data["count"] = peers.size();
                data["detail"] = detail;
                if (!want_uuid.empty() && !matched)
                    return DaemonResponse::error("未找到该设备（不在当前邻居列表）: " + want_uuid, data);
                return DaemonResponse::ok("Peers listed", data);
            }

            case CommandType::LIST_NODES: {
                if (!context_) {
                    return DaemonResponse::error("Context not initialized");
                }
                json nodes = json::array();
                // Local Nodes
                json local_node;
                local_node["uuid"] = context_->manifest().uuid;
                local_node["is_local"] = true;
                auto res = context_->get_resource_status();
                local_node["battery"] = res.battery_soc;
                local_node["battery_known"] = res.battery_soc_known();
                local_node["ready"] = context_->project_ready();
                local_node["starting"] = context_->project_starting();
                local_node["cpu"] = res.cpu_usage;

                // Capability list: Extract from manifest
                json capabilities = json::array();
                for (const auto& cap : context_->manifest().capabilities) {
                    capabilities.push_back(cap.id);
                }
                local_node["capabilities"] = capabilities;

                // Group Tabs
                {
                    json grps = json::array();
                    for (const auto& g : context_->manifest().groups) grps.push_back(g);
                    local_node["groups"] = grps;
                }
                local_node["robot"] = context_->manifest().robot.to_json();
                if (!context_->manifest().robot_name.empty())
                    local_node["name"] = context_->manifest().robot_name;

                nodes.push_back(local_node);

                // Remote Nodes
                if (transport_mgr_) {
                    auto peers = transport_mgr_->get_peers();
                    for (const auto& p : peers) {
                        json remote_node;
                        remote_node["uuid"] = p.uuid;
                        remote_node["ip"] = p.ip;
                        remote_node["is_local"] = false;
                        remote_node["battery"] = p.status.battery_soc;
                        remote_node["battery_known"] = p.status.battery_soc_known();
                        remote_node["ready"] = p.ready;
                        remote_node["starting"] = p.starting;
                        // Remote nodes are temporarily untraceable (RPC query required)
                        // Go back to empty arrays, then expand.
                        remote_node["capabilities"] = json::array();
                        // Grouping labels: From the heartbeat, no additional RPC is required.
                        {
                            json grps = json::array();
                            for (const auto& g : p.groups) grps.push_back(g);
                            remote_node["groups"] = grps;
                        }
                        remote_node["robot"] = r2r::core::RobotModel{p.robot_vendor, p.robot_product}.to_json();
                        if (!p.robot_name.empty()) remote_node["name"] = p.robot_name;
                        nodes.push_back(remote_node);
                    }
                }

                json data;
                // The robot's name is renamed: the same node is called name_conflict, and CLI is a sharp reminder accordingly.
                {
                    std::map<std::string, int> name_count;
                    for (const auto& n : nodes)
                        if (n.contains("name")) name_count[n["name"].get<std::string>()]++;
                    for (auto& n : nodes)
                        if (n.contains("name") && name_count[n["name"].get<std::string>()] > 1)
                            n["name_conflict"] = true;
                }
                data["nodes"] = nodes;
                return DaemonResponse::ok("Nodes listed", data);
            }

            case CommandType::START_TASK: {
                if(!task_scheduler_ || !task_registry_) return DaemonResponse::error("task runtime unavailable");
                if(cmd.params.contains("plan") == cmd.params.contains("task_name"))
                    return DaemonResponse::error("provide exactly one of plan or task_name");
                json plan;
                if(cmd.params.contains("plan")) plan=cmd.params["plan"];
                else {
                    auto found=task_registry_->get_plan(cmd.params.at("task_name").get<std::string>());
                    if(!found) return DaemonResponse::error("task not found");
                    plan=*found;
                }
                if(!plan.is_object() || !plan.contains("operations"))
                    return DaemonResponse::error("start_task requires operations; finite tasks still use execute_task/inject_plan");
                auto validation=r2r::collab::validate_plan(plan,catalog_);
                if(!validation.valid)return DaemonResponse::error("task operations validation failed",validation.to_json());
                if(cmd.params.contains("context_id")) {
                    auto id=cmd.params.at("context_id").get<std::string>();
                    if(id.empty()||id.size()>128)return DaemonResponse::error("invalid start context_id");
                    plan["metadata"]["context_id"]=id;
                }
                std::string sid;
                if(!task_scheduler_->execute_dynamic_task(plan,json::object(),&sid))
                    return DaemonResponse::error("task failed to start",{{"session_id",sid}});
                return DaemonResponse::ok("task started; resource initialization may still be in progress",{{"session_id",sid}});
            }
            case CommandType::SUBMIT_GOAL:
            case CommandType::GOAL_STATUS: {
                if(!task_scheduler_)return DaemonResponse::error("task runtime unavailable");
                const auto sid=cmd.params.at("session_id").get<std::string>();
                const auto active=task_scheduler_->active_session_ids();
                if(std::find(active.begin(),active.end(),sid)==active.end())
                    return DaemonResponse::error("goal session not active; old execution outcome may be UNKNOWN");
                auto sources=task_scheduler_->journal().business_sources(sid);
                bool registered=false;
                for(const auto& source:sources)if(source.value("goal_service",false))registered=true;
                if(!registered)return DaemonResponse::error("session has no built-in goal service");
                json request={{"session_id",sid},{"command",type==CommandType::SUBMIT_GOAL?"submit":"status"}};
                if(cmd.params.contains("request_id"))request["request_id"]=cmd.params["request_id"];
                if(type==CommandType::SUBMIT_GOAL) {
                    if(!cmd.params.contains("payload")||!cmd.params.contains("request_id"))return DaemonResponse::error("request_id and payload required");
                    request["payload"]=cmd.params["payload"];
                }
                return DaemonResponse::ok("goal response",r2r::collab::call_task_goal(sid,request));
            }

            case CommandType::EXECUTE_TASK: {
                if (!task_scheduler_) {
                    return DaemonResponse::error("Task scheduler not initialized");
                }

                try {
                    // Fetch task name and parameters from params
                    if (!cmd.params.contains("task_name")) {
                        return DaemonResponse::error("Missing 'task_name' parameter");
                    }

                    std::string task_name = cmd.params["task_name"];
                    json task_params = cmd.params.contains("params") ? cmd.params["params"] : json::object();

                    const auto task_snapshot=task_registry_?task_registry_->get_plan(task_name):std::nullopt;
                    if(!task_snapshot)return DaemonResponse::error("task not found: "+task_name,json::object(),"TASK_NOT_FOUND");
                    spdlog::info("[DaemonServer] Executing task definition: {}", task_name);

                    // Pre-execut port type rejected and CPU policy error, and other verification questions are only recorded in logs.
                    // Maintaining existing mandate subtask behaviour.
                    if (task_registry_) {
                        if (task_snapshot) {
                            auto vr = r2r::collab::validate_plan(*task_snapshot, catalog_);
                            static const std::set<std::string> kTypeCodes = {
                                "port-type-undeclared", "unknown-port-type", "port-type-mismatch", "invalid-cpu-affinity"};
                            json type_issues = json::array();
                            for (const auto& i : vr.issues) {
                                if (i.severity != "error") continue;
                                if (kTypeCodes.count(i.code)) type_issues.push_back(i.to_json());
                                else spdlog::warn("[DaemonServer] 任务 '{}' 校验: {} {}", task_name, i.code, i.message);
                            }
                            if (!type_issues.empty()) {
                                json data = {{"valid", false}, {"issues", type_issues}};
                                return DaemonResponse::error(
                                    "端口类型或 CPU 配置校验未通过：" + std::to_string(type_issues.size()) + " 个错误", data);
                            }
                        }
                    }

                    // Capture the accepted definition before dispatch so a hot
                    // registry edit cannot change this submission's plan.
                    std::thread([this, task_name, task_params, plan=*task_snapshot]() {
                        try {
                            bool success = task_scheduler_->execute_named_plan(plan,task_name,task_params);

                            if (success) {
                                spdlog::info("[DaemonServer] Task '{}' started successfully", task_name);
                            } else {
                                spdlog::error("[DaemonServer] Task '{}' failed to start", task_name);
                            }
                        } catch (const std::exception& e) {
                            spdlog::error("[DaemonServer] Task execution exception: {}", e.what());
                        }
                    }).detach();

                    return DaemonResponse::ok("Task execution started");
                } catch (const std::exception& e) {
                    return DaemonResponse::error(std::string("Execute task error: ") + e.what());
                }
            }

            case CommandType::WARMUP_TASK: {
                if (!task_scheduler_) {
                    return DaemonResponse::error("Task scheduler not initialized");
                }

                try {
                    // Fetch task name and parameters from params
                    if (!cmd.params.contains("task_name")) {
                        return DaemonResponse::error("Missing 'task_name' parameter");
                    }

                    std::string task_name = cmd.params["task_name"];
                    json task_params = cmd.params.contains("params") ? cmd.params["params"] : json::object();

                    spdlog::info("[DaemonServer] Warming up task: {}", task_name);

                    // Synchronize preheat (short preheat time, synchronizeable)
                    json warmup_result = task_scheduler_->warmup_task(task_name, task_params);

                    if (warmup_result["success"].get<bool>()) {
                        return DaemonResponse::ok(warmup_result["message"].get<std::string>(), warmup_result);
                    } else {
                        return DaemonResponse::error(warmup_result["message"].get<std::string>(), warmup_result);
                    }
                } catch (const std::exception& e) {
                    return DaemonResponse::error(std::string("Warmup task error: ") + e.what());
                }
            }

            case CommandType::INJECT_PLAN: {
                if (!task_scheduler_) {
                    return DaemonResponse::error("Task scheduler not initialized");
                }

                try {
                    // Fetch Plan from Params
                    if (!cmd.params.contains("plan")) {
                        return DaemonResponse::error("Missing 'plan' parameter");
                    }

                    json plan = cmd.params["plan"];

                    // Synchronizes before dispatch so that the caller receives a structural error directly.
                    const bool reviewed = cmd.params.contains("expected_review");
                    auto vr = r2r::collab::validate_plan(plan, catalog_, reviewed || cmd.params.value("strict", false), reviewed);
                    if (reviewed) {
                        const auto& expected = cmd.params["expected_review"];
                        if (!expected.is_object() || !vr.review.is_object() ||
                            expected.value("plan_digest", json()) != vr.review.value("plan_digest", json()) ||
                            expected.value("contracts_digest", json()) != vr.review.value("contracts_digest", json()))
                            return DaemonResponse::error("Reviewed plan or capability contracts changed; review again.", vr.to_json(), "REVIEW_CHANGED");
                    }
                    if (!vr.valid) {
                        json data = vr.to_json();
                        // Could not close temporary folder: %s
                        return DaemonResponse::error(
                            "计划校验未通过：" + std::to_string(vr.error_count()) + " 个错误",
                            data);
                    }

                    if (reviewed) plan = r2r::collab::reviewed_execution_plan(std::move(plan), vr.review);

                    // Keeps force parameters; the above verification is performed at the current entrance.
                    bool force = cmd.params.value("force", false);
                    (void)force;  // Not currently in use.

                    std::thread([this, plan]() {
                        if (task_scheduler_) {
                            task_scheduler_->execute_dynamic_task(plan);
                        }
                    }).detach();

                    json data = vr.to_json();
                    return DaemonResponse::ok("计划校验通过，已派发执行", data);
                } catch (const std::exception& e) {
                    return DaemonResponse::error(std::string("Inject plan error: ") + e.what());
                }
            }

            case CommandType::VALIDATE_PLAN: {
                if (cmd.params.value("schema_only", false))
                    return DaemonResponse::ok("Task authoring schema", {{"schema", r2r::collab::task_authoring_schema()}});
                // Dry run: Only check not performed. LLM can verify it before sending it out.
                // It is important not to divert cluster resources from each test.
                if (!cmd.params.contains("plan")) {
                    return DaemonResponse::error("Missing 'plan' parameter");
                }
                try {
                    auto vr = r2r::collab::validate_plan(cmd.params["plan"], catalog_,
                        cmd.params.value("strict", false), cmd.params.value("review", false));
                    json data = vr.to_json();
                    // The "unlawful plan" does not count as an order failure: the order itself was successfully executed.
                    // According to data.valid. This is not the same as inject_plan -
                    // The unlawfulness of the plan there does mean that the request is not being fulfilled.
                    return DaemonResponse::ok(
                        vr.valid ? "计划校验通过"
                                 : "计划校验未通过：" + std::to_string(vr.error_count()) + " 个错误",
                        data);
                } catch (const std::exception& e) {
                    return DaemonResponse::error(std::string("Validate plan error: ") + e.what());
                }
            }

            case CommandType::LIST_SESSIONS: {
                if (!task_scheduler_) {
                    return DaemonResponse::error("Task scheduler not initialized");
                }
                if (cmd.params.contains("limit") && (!cmd.params["limit"].is_number_integer() ||
                    cmd.params["limit"].get<int64_t>() < 1 || cmd.params["limit"].get<int64_t>() > 1000))
                    return DaemonResponse::error("limit must be between 1 and 1000",json::object(),"INVALID_ARGUMENT");
                size_t limit = cmd.params.value("limit", static_cast<size_t>(20));
                auto sessions = task_scheduler_->journal().list_sessions(limit);

                json arr = json::array();
                for (const auto& s : sessions) arr.push_back(s.to_json());

                json data;
                data["sessions"] = arr;
                // Take stats: Report the number of sessions/incidents in memory and the number of obsolete.
                // Without reporting the phase-out, the 2000 Article in the memory will be misinterpreted as the 2000 Article in total.
                data["stats"] = task_scheduler_->journal().stats();
                return DaemonResponse::ok("Sessions listed", data);
            }

            case CommandType::SESSION_REPORT: {
                if (!task_scheduler_) {
                    return DaemonResponse::error("Task scheduler not initialized");
                }
                if (!cmd.params.contains("session_id")) {
                    return DaemonResponse::error("Missing 'session_id' parameter");
                }
                std::string sid = cmd.params["session_id"].get<std::string>();

                auto& journal = task_scheduler_->journal();
                auto summary = journal.get_session(sid);
                if (!summary) {
                    return DaemonResponse::error("会话不存在（内存与磁盘均未找到）: " + sid,json::object(),"SESSION_NOT_FOUND");
                }

                json data;
                data["summary"] = summary->to_json();
                if (cmd.params.value("include_business", false)) {
                    auto sources=journal.business_sources(sid);
                    const char* explicit_root=std::getenv("R2R_OPERATION_AUDIT_DIR");
                    std::string root=explicit_root?explicit_root:"";
                    for(const auto& source:sources)if(source.value("goal_service",false))root=r2r::collab::operation_audit_root();
                    data["business"] = r2r::collab::read_business_page(root, sid, sources, cmd.params);
                }


                // events default belt: Models are almost always based on event sequences when they are attributed.
                // But there may be thousands of sessions in a permanent setting, so there is support for turning it off.
                if (cmd.params.value("include_events", true)) {
                    json arr = json::array();
                    for (const auto& e : journal.get_events(sid)) arr.push_back(e.to_json());
                    data["events"] = arr;
                }
                return DaemonResponse::ok("OK", data);
            }

            case CommandType::LIST_PRIMITIVES: {
                // Capability directory. Default ** does not preheat ** Python spec: Preheat all import
                // Python module (multiple Import Numpy, hundreds of milliseconds each).
                // warm=true - Export training data, manual check coverage when a complete directory is required
                // This kind of scene is not on the heat path.
                bool warm = cmd.params.value("warm", false);
                if (warm) {
                    size_t n = catalog_.warm_all();
                    spdlog::info("[DaemonServer] 目录预热完成，{} 个原语有声明", n);
                }

                json arr = json::array();
                for (const auto& e : catalog_.list()) {
                    json item = e.spec.to_json();
                    if (!e.reference.empty()) item["reference"] = e.reference;
                    if (!e.script_path.empty()) item["script_path"] = e.script_path;
                    item["resolved"] = e.resolved;
                    if (!e.resolve_error.empty()) item["resolve_error"] = e.resolve_error;
                    arr.push_back(item);
                }

                json data;
                data["primitives"] = arr;
                data["coverage"] = catalog_.coverage();
                if (cmd.params.value("include_types", false)) {
                    auto& registry = MsgTypeRegistry::global();
                    std::set<std::string> pending, visited;
                    for (const auto& entry : catalog_.list()) {
                        for (const auto* ports : {&entry.spec.inputs, &entry.spec.outputs})
                            for (const auto& port : *ports) pending.insert(normalize_type_name(port.type).full);
                    }
                    data["message_types"] = json::array();
                    while (!pending.empty()) {
                        auto name = *pending.begin();
                        pending.erase(pending.begin());
                        if (!visited.insert(name).second) continue;
                        const auto definition = registry.get(name);
                        if (!definition) return DaemonResponse::error("Unknown contract message type: " + name);
                        std::string text;
                        for (const auto& constant : definition->constants) text += constant + "\n";
                        for (const auto& field : definition->fields) {
                            text += field.type.to_string() + " " + field.name + "\n";
                            if (!field.type.is_primitive()) pending.insert(field.type.base);
                        }
                        data["message_types"].push_back({{"type", name}, {"hash", registry.type_hash(name)}, {"definition", text}});
                    }
                }
                return DaemonResponse::ok("Primitives listed", data);
            }

            case CommandType::DESCRIBE_PRIMITIVE: {
                if (!cmd.params.contains("primitive_id")) {
                    return DaemonResponse::error("Missing 'primitive_id' parameter");
                }
                std::string pid = cmd.params["primitive_id"].get<std::string>();
                std::string resolution_error;
                auto spec = catalog_.describe(pid, &resolution_error);
                if (!resolution_error.empty()) {
                    return DaemonResponse::error(resolution_error, {{"primitive_id", pid}}, "INVALID_PRIMITIVE_SPEC");
                }
                if (!spec) {
                    return DaemonResponse::error("原语不存在: " + pid,json::object(),"PRIMITIVE_NOT_FOUND");
                }
                return DaemonResponse::ok("OK", spec->to_json());
            }

            case CommandType::SHUTDOWN: {
                spdlog::info("[DaemonServer] Shutdown requested");
                // Stop in another thread to avoid a dead lock: This function is in the thread to process the command
                // Execute, stop() will wait for yourself. Delay 100 ms to get answers.
                // Write back to the client first -- otherwise the client reads that the connection is closed instead of a successful answer.
                bool can_exit = static_cast<bool>(shutdown_callback_);
                std::thread([this, can_exit]() {
                    // Delayed 100ms to write the answer back to the client, otherwise the client reads:
                    // Connections are closed instead of a successful response.
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    if (can_exit) {
                        // Just exit signs, ** isn't here to transfer stop()**.
                        //
                        // In both places, stop() competes: This thread is in stop(), join.
                        // unix_socket_thread_ while the main route may have been withdrawn
                        // Main and concocted DaemonServer -- unique_ptr<thread>
                        // When still joinable, the process is abort.
                        // "terminate called without an active exception"
                        // Follow the core dump, after "Shutdown complete".
                        // The normal end path given to daemon_main is the same stop().
                        shutdown_callback_();
                    } else {
                        // When no host calls back to old behavior: only the service port is closed.
                        stop();
                    }
                }).detach();
                // The response is a true reflection of whether or not the exit can really be effected: when the call back is not registered, it is just a closed port.
                // "shutdown" claims that it will mislead the caller (it will think the process is over).
                return can_exit
                    ? DaemonResponse::ok("Shutdown initiated")
                    : DaemonResponse::ok("Services stopped, but process will keep running "
                                         "(no shutdown callback registered)");
            }

            case CommandType::SIGNAL: {
                if (!transport_mgr_) {
                    return DaemonResponse::error("Transport manager not initialized");
                }

                if (!cmd.params.contains("uuid")) {
                    return DaemonResponse::error("Missing 'uuid' parameter");
                }

                std::string uuid = cmd.params["uuid"];
                bool status = cmd.params.value("status", true);

                transport_mgr_->broadcast_signal(uuid, status);
                spdlog::info("[DaemonServer] Broadcasted signal: {} ({})", uuid, status);

                return DaemonResponse::ok("Signal broadcasted");
            }

            case CommandType::TRIGGER: {
                if (!transport_mgr_ || !context_) {
                    return DaemonResponse::error("Transport manager or context not initialized");
                }

                if (!cmd.params.contains("name")) {
                    return DaemonResponse::error("Missing 'name' parameter");
                }

                std::string signal_name = cmd.params["name"];
                int delay_ms = cmd.params.value("delay_ms", 500);

                int64_t target_us = context_->time().get_time_us() + (int64_t)delay_ms * 1000;
                std::string payload = signal_name + "@" + std::to_string(target_us);
                transport_mgr_->broadcast_signal(payload, true);

                spdlog::info("[DaemonServer] Triggered signal {} at {} us", signal_name, target_us);

                json data;
                data["signal_name"] = signal_name;
                data["target_us"] = target_us;
                return DaemonResponse::ok("Signal triggered", data);
            }

            case CommandType::CANCEL: {
                if (!task_scheduler_) {
                    return DaemonResponse::error("Task scheduler not initialized");
                }

                // The cancellation is collaborative: the primitive is self-cleaning out after is_cancelled().
                // cancel again, Worker is still in the process of being cleaned; --force is killed immediately;
                // This is a new one. You have to upgrade before cancel_all, or this one's new.
                // Worker will also be considered to be "already in the clean-up".
                const bool force = cmd.params.value("force", false);
                const std::string want_sid = cmd.params.value("session_id", std::string(""));
                const std::string want_task = cmd.params.value("task_name", std::string(""));
                auto& pool = r2r::core::PythonProcessPool::instance();

                // Orientation Cancel: Only the running session that specifies the session / specifies is suspended.
                if (!want_sid.empty() || !want_task.empty()) {
                    if (!want_sid.empty() && !want_task.empty())
                        return DaemonResponse::error("session_id 与 task_name 只能给一个");
                    const auto active = task_scheduler_->active_session_ids();
                    std::vector<std::string> targets;
                    if (!want_sid.empty()) {
                        if (std::find(active.begin(), active.end(), want_sid) == active.end())
                            return DaemonResponse::error("会话 " + want_sid + " 不在运行（已结束、不存在，或不是本节点发起的）");
                        targets.push_back(want_sid);
                    } else {
                        for (const auto& s : active) {
                            auto sum = task_scheduler_->journal().get_session(s);
                            if (sum && sum->task_name == want_task) targets.push_back(s);
                        }
                        if (targets.empty())
                            return DaemonResponse::error("任务 " + want_task + " 没有运行中的会话");
                    }
                    // Job initiated the session to job stop: If you cancel it, the restart strategy will pull it up immediately.
                    json skipped = json::array();
                    std::vector<std::string> real;
                    for (const auto& s : targets) {
                        const std::string jid = job_manager_ ? job_manager_->job_for_session(s) : std::string();
                        if (jid.empty()) real.push_back(s);
                        else skipped.push_back({{"session_id", s}, {"job_id", jid}});
                    }
                    if (real.empty()) {
                        const std::string jid = skipped[0]["job_id"].get<std::string>();
                        return DaemonResponse::error("会话由 Job '" + jid + "' 发起，请用 job stop " + jid +
                                                         "（直接取消会被重启策略重新拉起）",
                                                     {{"job_sessions", skipped}});
                    }
                    int escalated = 0;
                    for (const auto& s : real) {
                        if (pool.is_initialized()) escalated += pool.escalate_cancels(force, s);
                        task_scheduler_->cancel_session(s);
                    }
                    spdlog::info("[DaemonServer] Cancelled {} session(s) (force={}, escalated={})",
                                 real.size(), force, escalated);
                    json data;
                    data["cancelled"] = real;
                    data["force"] = force;
                    data["escalated_workers"] = escalated;
                    if (!skipped.empty()) data["skipped_job_sessions"] = skipped;
                    return DaemonResponse::ok("已取消 " + std::to_string(real.size()) + " 个会话", data);
                }

                int escalated = 0;
                if (pool.is_initialized())
                    escalated = pool.escalate_cancels(force);
                task_scheduler_->cancel_all();
                spdlog::info("[DaemonServer] Cancelled all tasks (force={}, escalated={})", force, escalated);

                json data;
                data["force"] = force;
                data["escalated_workers"] = escalated;
                return DaemonResponse::ok("All tasks cancelled", data);
            }

            case CommandType::ISSUE_KEY: {
                // CA only: Generates/rotates session keys. romate is the same operation as the initial release (both generate new key_id).
                if (context_->config().role != "ca") {
                    return DaemonResponse::error("This node is not a CA (security.role != ca)");
                }
                uint32_t kid = context_->keys().issue_new_key();
                json d; d["key_id"] = kid;
                return DaemonResponse::ok("Key issued (id=" + std::to_string(kid) + ")", d);
            }

            case CommandType::VERIFY_NODE: {
                if (!transport_mgr_) return DaemonResponse::error("Transport not initialized");
                std::string uuid = cmd.params.value("uuid", std::string(""));
                if (uuid.empty()) return DaemonResponse::error("verify_node requires params.uuid");
                auto r = transport_mgr_->verify_node_key(uuid);
                json d;
                d["uuid"] = uuid;
                d["ok"] = r.ok;
                d["key_id"] = r.key_id;
                if (!r.error.empty()) d["error"] = r.error;
                return DaemonResponse::ok(r.ok ? "Node holds valid key" : "Verify failed", d);
            }

            case CommandType::VERIFY_CLUSTER: {
                if (!transport_mgr_) return DaemonResponse::error("Transport not initialized");
                json nodes = json::array();
                int ok_count = 0, fail_count = 0;
                for (const auto& p : transport_mgr_->get_peers()) {
                    auto r = transport_mgr_->verify_node_key(p.uuid);
                    json n;
                    n["uuid"] = p.uuid;
                    n["ok"] = r.ok;
                    n["key_id"] = r.key_id;
                    if (!r.error.empty()) n["error"] = r.error;
                    nodes.push_back(n);
                    if (r.ok) ok_count++; else fail_count++;
                }
                json d;
                d["nodes"] = nodes;
                d["ok"] = ok_count;
                d["failed"] = fail_count;
                return DaemonResponse::ok("Cluster key verification done", d);
            }

            case CommandType::KEY_STATUS: {
                json d;
                d["role"] = context_->config().role;
                d["ca_uuid"] = context_->config().ca_uuid;
                d["encrypt"] = context_->config().encrypt;
                d["require_auth"] = context_->config().require_auth;
                d["current_key_id"] = context_->keys().current_key_id();
                d["has_valid_key"] = context_->keys().has_valid_key();
                d["keys"] = context_->keys().describe();
                return DaemonResponse::ok("Key status", d);
            }

            case CommandType::CALL_REMOTE_BLOB: {
                // Test support command: Call the primitive and carry the blob at the given node.
                //
                // Reason for existence: Trans-node blob transtask code was previously used by ** zero caller ** (four currently)
                // call_remote_primitive's call points are all built-in words, none with blob.
                // Without it, the path cannot be triggered from the outside, nor can it prove its work.
                //
                // blob content is generated locally in daemon by (i*31 + seed) & 0xFF.
                // ** transmits ** without CLI socket: That requires base64, volume increases 33%,
                // The 100 MB scale level is not acceptable. The receiving side is verified by the same formula by word.
                if (!transport_mgr_ || !context_) {
                    return DaemonResponse::error("Transport manager or context not initialized");
                }
                if (!cmd.params.contains("target_uuid") || !cmd.params.contains("primitive")) {
                    return DaemonResponse::error("Missing 'target_uuid' or 'primitive'");
                }

                std::string target = cmd.params["target_uuid"];
                std::string prim = cmd.params["primitive"];
                json prim_params = cmd.params.contains("params") ? cmd.params["params"]
                                                                 : json::object();
                int blob_count = cmd.params.value("blob_count", 1);
                size_t blob_size = cmd.params.value("blob_size", static_cast<size_t>(1024));
                int seed = cmd.params.value("seed", 0);

                std::vector<r2r::Blob> blobs;
                for (int i = 0; i < blob_count; ++i) {
                    r2r::Blob b;
                    b.name = "test_blob_" + std::to_string(i);
                    b.mime_type = "application/octet-stream";
                    b.shape = {static_cast<int64_t>(blob_size)};
                    b.timestamp_us = context_->time().get_time_us();
                    b.data.resize(blob_size);
                    // i, blob, use seed+i, so two blob pieces can be caught after a string.
                    uint8_t s = static_cast<uint8_t>(seed + i);
                    for (size_t k = 0; k < blob_size; ++k) {
                        b.data[k] = static_cast<uint8_t>((k * 31 + s) & 0xFF);
                    }
                    blobs.push_back(std::move(b));
                }

                spdlog::info("[DaemonServer] 向 {} 调用 {}，携带 {} 个 blob（每个 {} 字节）",
                             target, prim, blob_count, blob_size);

                auto res = transport_mgr_->call_remote_primitive(
                    target, prim, prim_params.dump(), context_->manifest().uuid, blobs);

                json data;
                data["remote_success"] = res.success;
                data["remote_message"] = res.message;
                data["remote_data"] = res.data;
                data["blob_count"] = blob_count;
                data["blob_size"] = blob_size;

                // Returns direction: Checks blob by bytes.
                // The formula (k*17 + 5) differs from the (k*31 + seed) entered - if two directions
                // The mistake of sharing a formula that "repeats blob as it is" can also be achieved.
                data["ret_blob_count"] = res.blobs.size();
                json ret_j = json::array();
                for (const auto& rb : res.blobs) {
                    long long first_bad = -1;
                    for (size_t k = 0; k < rb.data.size(); ++k) {
                        if (rb.data[k] != static_cast<uint8_t>((k * 17 + 5) & 0xFF)) {
                            first_bad = static_cast<long long>(k);
                            break;
                        }
                    }
                    json bj;
                    bj["name"] = rb.name;
                    bj["size"] = rb.data.size();
                    bj["timestamp_us"] = rb.timestamp_us;
                    bj["first_mismatch"] = first_bad;
                    bj["content_ok"] = (first_bad < 0);
                    ret_j.push_back(bj);
                }
                data["ret_blobs"] = ret_j;

                // ok package and remote_success=false into data:
                // DaemonResponse::error() will lose data and the script will depend on the data.
                // Remote_message judged failure in that ring.
                return DaemonResponse::ok(
                    res.success ? "Remote call with blobs succeeded"
                                : "Remote call failed: " + res.message,
                    data);
            }

            case CommandType::NTP_SYNC:
            case CommandType::NTP_SYNC_ONLINE: {
                if (!transport_mgr_ || !context_) {
                    return DaemonResponse::error("Transport manager or context not initialized");
                }

                const bool online = (cmd.type() == CommandType::NTP_SYNC_ONLINE);
                std::vector<transport::TransportManager::TimeSyncPeerResult> peer_results;

                json data;
                data["mode"] = online ? "online" : "lan";
                // "Only change the time view within the r2r process without touching the clock":
                // Otherwise the user may think this command will be settimeofday.
                data["scope"] = "r2r-process-only";

                std::optional<int64_t> offset_ms;
                if (online) {
                    std::string server = cmd.params.value("server", "pool.ntp.org");
                    int timeout_ms = cmd.params.value("timeout_ms", 1000);
                    data["server"] = server;
                    offset_ms = transport_mgr_->sync_cluster_time_online(server, timeout_ms,
                                                                        &peer_results);
                    if (!offset_ms) {
                        // The local NTP failed when a peer didn't move. This must be seen by the caller.
                        // If you don't, you'll think "at least you've synchronized yourself."
                        data["local_synced"] = false;
                        data["peers_total"] = 0;
                        data["peers_synced"] = 0;
                        return DaemonResponse::ok(
                            "NTP sync failed against " + server +
                                "; no corrections were sent (use ntp_sync for LAN-only sync)",
                            data);
                    }
                    data["local_synced"] = true;
                    data["local_offset_ms"] = *offset_ms;
                } else {
                    // Local area network (LAN) model: This node is the benchmark, and there is no "local sync failure".
                    transport_mgr_->sync_cluster_time_local(&peer_results);
                    data["local_synced"] = true;
                    data["reference"] = context_->manifest().uuid;
                }

                data["local_offset_us"] = context_->time().get_offset_us();

                int synced = 0;
                json peers_j = json::array();
                for (const auto& r : peer_results) {
                    if (r.success) synced++;
                    json pj;
                    pj["uuid"] = r.uuid;
                    pj["success"] = r.success;
                    pj["rtt_us"] = r.rtt_us;
                    pj["correction_us"] = r.correction_us;
                    // The time difference before the sync: it depends on whether the sync really works.
                    // success can't distinguish between "corrective effect" and "pre-existing."
                    pj["before_diff_us"] = r.before_diff_us;
                    if (!r.success) pj["error"] = r.error;
                    peers_j.push_back(pj);
                }
                data["peers"] = peers_j;
                data["peers_total"] = peer_results.size();
                data["peers_synced"] = synced;

                std::string msg = online
                    ? "Cluster time synced to NTP: local offset " +
                          std::to_string(*offset_ms) + " ms, "
                    : "Cluster time aligned to this node's clock: ";
                msg += std::to_string(synced) + "/" + std::to_string(peer_results.size()) +
                       " peers updated";

                return DaemonResponse::ok(msg, data);
            }

            case CommandType::WAIT_UNTIL: {
                if (!time_barrier_ || !context_) {
                    return DaemonResponse::error("Time barrier or context not initialized");
                }

                // The three formulations of the target time take the first existence in order of priority:
                //   At_us: Absolute Cluster Time (Procedure)
                //   in: relative to the present, "5s" / "500ms" / "2.5s"
                //   at:, "HH:MM[:SS]" at today's hang-up hour.
                // Only at_us can barely knock -- no one can count epoch microseconds.
                int64_t now = context_->time().get_time_us();
                int64_t target_us = 0;
                std::string how;

                if (cmd.params.contains("at_us")) {
                    target_us = cmd.params["at_us"].get<int64_t>();
                    how = "at_us";
                } else if (cmd.params.contains("in")) {
                    auto d = parse_duration_us(cmd.params["in"]);
                    if (!d) return DaemonResponse::error(
                        "Bad 'in' value; use e.g. 5s / 500ms / 2.5s / 1m");
                    target_us = now + *d;
                    how = "in";
                } else if (cmd.params.contains("at")) {
                    auto t = parse_wallclock_us(cmd.params["at"].get<std::string>(), now);
                    if (!t) return DaemonResponse::error(
                        "Bad 'at' value; use HH:MM or HH:MM:SS");
                    target_us = *t;
                    how = "at";
                } else {
                    return DaemonResponse::error(
                        "wait_until needs one of: at_us / in / at");
                }

                auto r = time_barrier_->wait_until(target_us, cmd.cancelled);
                json data = barrier_result_json(r);
                data["spec"] = how;
                return r.reached ? DaemonResponse::ok(r.reason, data)
                                 : DaemonResponse::ok("wait_until 未达成: " + r.reason, data);
            }

            case CommandType::WAIT_FOR: {
                if (!time_barrier_) {
                    return DaemonResponse::error("Time barrier not initialized");
                }
                // Both name and signal received: signal commands for uuid, trigger, and name.
                // It's hard to remember when you come here and ask for a third name.
                std::string name = cmd.params.value("name", cmd.params.value("signal", ""));
                if (name.empty()) {
                    return DaemonResponse::error("wait_for needs 'name' (the signal name)");
                }

                // Overtime, not microseconds. The command is for people to knock on.
                // And 30 million of these numbers are hard to write and easy to hit one more zero.
                int64_t timeout_us = 30LL * 1000 * 1000;
                if (cmd.params.contains("timeout_s")) {
                    timeout_us = static_cast<int64_t>(
                        cmd.params["timeout_s"].get<double>() * 1e6);
                } else if (cmd.params.contains("timeout_us")) {
                    timeout_us = cmd.params["timeout_us"].get<int64_t>();
                }

                auto r = time_barrier_->wait_for_signal(name, timeout_us, cmd.cancelled);
                json data = barrier_result_json(r);
                data["signal"] = name;
                return r.reached ? DaemonResponse::ok(r.reason, data)
                                 : DaemonResponse::ok("wait_for 未达成: " + r.reason, data);
            }

            case CommandType::DISTRIBUTED_BARRIER: {
                if (!time_barrier_) {
                    return DaemonResponse::error("Time barrier not initialized");
                }
                std::string name = cmd.params.value("name", "default");

                // expected omits the number of = currently known nodes. The facilitate default, the formal usage should be given to --
                // peers is a heartbeat view that may have been confiscated at the time of start-up.
                size_t expected = 0;
                if (cmd.params.contains("expected")) {
                    expected = cmd.params["expected"].get<size_t>();
                } else if (cmd.params.contains("nodes")) {
                    expected = cmd.params["nodes"].get<size_t>();
                }

                int64_t timeout_us = 30LL * 1000 * 1000;
                if (cmd.params.contains("timeout_s")) {
                    timeout_us = static_cast<int64_t>(
                        cmd.params["timeout_s"].get<double>() * 1e6);
                } else if (cmd.params.contains("timeout_us")) {
                    timeout_us = cmd.params["timeout_us"].get<int64_t>();
                }

                auto r = time_barrier_->barrier(name, expected, timeout_us, cmd.cancelled);
                json data = barrier_result_json(r);
                data["name"] = name;
                return r.reached ? DaemonResponse::ok(r.reason, data)
                                 : DaemonResponse::ok("barrier 未达成: " + r.reason, data);
            }

            case CommandType::LOAD_PROJECT:
                return cmd_load_project(cmd.params);

            case CommandType::RELOAD_PROJECT:
                return cmd_reload_project(cmd.params);

            case CommandType::CURRENT_PROJECT:
                return cmd_current_project();

            case CommandType::TRANSFER_FILE:
                // push: Fluid (no caps, no memory), supports -r recursive directories.
                return cmd_stream_transfer(cmd.params, /*pull=*/false);

            case CommandType::PULL_FILE:
                // pull: Fluid, supports the -r recursive directory.
                return cmd_stream_transfer(cmd.params, /*pull=*/true);

            case CommandType::LIST_REMOTE_DIR: {
                if (!transport_mgr_) return DaemonResponse::error("Transport manager not initialized");
                std::string uuid = cmd.params.value("remote_uuid", "");
                std::string path = cmd.params.value("path", "");
                if (uuid.empty()) return DaemonResponse::error("list_remote_dir 需要 remote_uuid");
                nlohmann::json r = transport_mgr_->list_remote_dir(uuid, path);
                return DaemonResponse::ok("listed", r);
            }

            case CommandType::LIST_REMOTE_TREE: {
                if (!transport_mgr_) return DaemonResponse::error("Transport manager not initialized");
                std::string uuid = cmd.params.value("remote_uuid", "");
                std::string path = cmd.params.value("path", "");
                if (uuid.empty()) return DaemonResponse::error("list_remote_tree 需要 remote_uuid");
                nlohmann::json r = transport_mgr_->list_remote_tree(uuid, path);
                return r.value("success", false) ? DaemonResponse::ok("listed", r)
                                                 : DaemonResponse::error(r.value("message", "列举失败"), r);
            }

            case CommandType::JOB: {
                if (!job_manager_) return DaemonResponse::error("Job 层未初始化");
                bool ok = false;
                std::string msg;
                json d = job_manager_->handle(cmd.command, cmd.params, ok, msg);
                return ok ? DaemonResponse::ok(msg, d) : DaemonResponse::error(msg, d);
            }

            default:
                return DaemonResponse::error("Unknown command: " + cmd.command,json::object(),"UNKNOWN_COMMAND");
        }
    } catch (const std::exception& e) {
        spdlog::error("[DaemonServer] Error handling command: {}", e.what());
        return DaemonResponse::error(std::string("Error: ") + e.what());
    }
}

// ─ Load/to switch/reload (without restarting daemon) -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
//
// Active session guards are here to work together (three commands shared); heavy work (pool restarted /catalog/manifest) is handed over
// daemon_main registered project_load_fn_ (it include has config/pool, which captures components).
DaemonResponse DaemonServer::cmd_load_project(const nlohmann::json& params) {
    std::lock_guard<std::mutex> guard(reload_mutex_);
    if (!params.contains("config_path") || !params["config_path"].is_string())
        return DaemonResponse::error("load_project 需要 config_path");
    std::string config_path = params["config_path"];
    bool force = params.value("force", false);

    if (!project_load_fn_)
        return DaemonResponse::error("daemon 未注册工程加载处理器（内部错误）");

    // Active Session Guard: A running session is refused, except for --force (first cancel_all).
    if (task_scheduler_) {
        // Job tier-sponsored sessions do not count as "user sessions": stop by JobManager in reverse order, reload and press the new jobs.yaml
        // Reboot. Otherwise, a permanent Job on-board will make it impossible to reload.
        std::vector<std::string> others;
        for (const auto& sid : task_scheduler_->active_session_ids())
            if (!job_manager_ || !job_manager_->owns_session(sid)) others.push_back(sid);
        size_t n = others.size();
        if (n > 0 && !force) {
            json d; d["active_sessions"] = others;
            return DaemonResponse::error(
                "有 " + std::to_string(n) + " 个会话正在运行，拒绝加载工程；先 cancel 或加 --force", d);
        }
        if (n > 0 && force) {
            spdlog::warn("[DaemonServer] load_project --force：先取消 {} 个活跃会话", n);
            task_scheduler_->cancel_all();
        }
        if (job_manager_) {
            const int left = job_manager_->quiesce();
            if (left > 0) spdlog::warn("[DaemonServer] {} 个 Job 会话未在宽限期内结束，随重载一并取消", left);
        }
        // Denys a new task / remote dispatch in the reload window, avoiding entering the re-starting worker pool.
        task_scheduler_->set_accepting(false);
    }

    nlohmann::json result = project_load_fn_(config_path, force);
    if (task_scheduler_) task_scheduler_->set_accepting(result.value("success", false));

    bool ok = result.value("success", false);
    if (ok) current_config_path_ = config_path;
    return ok ? DaemonResponse::ok(result.value("message", "工程已加载"), result)
              : DaemonResponse::error(result.value("message", "工程加载失败"), result);
}

DaemonResponse DaemonServer::cmd_reload_project(const nlohmann::json& params) {
    // reload = takes the current project path again to load.
    if (current_config_path_.empty())
        return DaemonResponse::error("当前无已加载工程，无法 reload（先 project load <目录>）");
    nlohmann::json p = params;
    p["config_path"] = current_config_path_;
    return cmd_load_project(p);
}

DaemonResponse DaemonServer::cmd_current_project() {
    json d;
    d["project_loaded"] = !current_config_path_.empty();
    d["config_path"] = current_config_path_;
    if (context_) d["node_uuid"] = context_->manifest().uuid;
    if (task_registry_) d["tasks"] = task_registry_->list_tasks();
    d["capabilities"] = catalog_.coverage();
    return DaemonResponse::ok(
        current_config_path_.empty() ? "当前为空态（未加载工程）" : ("当前工程: " + current_config_path_), d);
}

// The current file / directory transfer (the push and pull share a section, differentiated by the pull/recursive parameter).
// Progress returns CLI (is_final:false) in multiple frames. This function returns the final frame.
DaemonResponse DaemonServer::cmd_stream_transfer(const nlohmann::json& params, bool pull) {
    namespace fs = std::filesystem;
    if (!transport_mgr_) return DaemonResponse::error("Transport manager not initialized");

    std::string uuid = params.value("remote_uuid", "");
    std::string rpath = params.value("remote_path", "");
    std::string local = params.value("local_file", "");
    bool force = params.value("force", false);
    bool recursive = params.value("recursive", false);
    if (uuid.empty() || rpath.empty() || local.empty())
        return DaemonResponse::error("transfer 需要 remote_uuid / remote_path / local_file");

    // The target path ends with the '/' = directory, where the source file is named at the end (consistent with the cp/scp syntax).
    // push: The target is rpath (remote) and basename of the source name local.
    // pull: The target is local, a basename with a remote name from rpath.
    // The target at the time of re-entry is the base of the directory, and the rel will be spelled out one by one, not here.
    if (!recursive) {
        auto basename_of = [](const std::string& p) {
            return fs::path(p).filename().string();  // '/', take the last part.
        };
        if (!pull && !rpath.empty() && rpath.back() == '/') {
            std::string b = basename_of(local);
            if (!b.empty()) rpath += b;
        } else if (pull && !local.empty() && local.back() == '/') {
            std::string b = basename_of(rpath);
            if (!b.empty()) local += b;
        }
    }

    // Single file progress echoes: render (bytes,total,filename) a frame of progress. emit_progress writing failed
    // (Customs disconnected /Ctrl+C) return to false → transfer layer to suspend this document and clear the temporary file.
    auto make_progress = [this](const std::string& fname, uint64_t base_done,
                                uint64_t grand_total) {
        return [this, fname, base_done, grand_total](uint64_t done, uint64_t total) -> bool {
            nlohmann::json d;
            d["filename"] = fname;
            d["file_bytes"] = done;
            d["file_total"] = total;
            d["done"] = base_done + done;
            d["total"] = grand_total ? grand_total : total;
            if ((grand_total ? grand_total : total) > 0)
                d["pct"] = static_cast<int>((100.0 * (base_done + done)) /
                                            (grand_total ? grand_total : total));
            DaemonResponse pr = DaemonResponse::ok("progress", d);
            // Writing failed (customer disconnected /Ctrl+C) returns to false, and the transfer layer suspends the + cleanup temporary file accordingly.
            return emit_progress(pr);
        };
    };

    // Individual documents (non-recipient) -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
    if (!recursive) {
        if (!pull) {
            std::error_code ec;
            if (!fs::exists(local, ec)) return DaemonResponse::error("本地文件不存在: " + local);
            if (fs::is_directory(local, ec))
                return DaemonResponse::error("是目录，请加 -r 递归传输: " + local);
            uint64_t total = static_cast<uint64_t>(fs::file_size(local, ec));
            spdlog::info("[Transfer] 流式推送 {} → {}:{}", local, uuid, rpath);
            nlohmann::json r = transport_mgr_->stream_file_to(uuid, rpath, force, local,
                                                              make_progress(local, 0, total));
            return r.value("success", false) ? DaemonResponse::ok(r.value("message", "已传输"), r)
                                             : DaemonResponse::error(r.value("message", "传输失败"), r);
        } else {
            spdlog::info("[Transfer] 流式拉取 {}:{} → {}", uuid, rpath, local);
            nlohmann::json r = transport_mgr_->fetch_file_streaming(uuid, rpath, local, force,
                                                                    make_progress(local, 0, 0));
            return r.value("success", false) ? DaemonResponse::ok(r.value("message", "已拉取"), r)
                                             : DaemonResponse::error(r.value("message", "拉取失败"), r);
        }
    }

    // I'm going back to the cataloguing table of contents -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
    nlohmann::json out;
    int ok_files = 0, fail_files = 0;
    uint64_t total_bytes = 0;
    nlohmann::json skipped = nlohmann::json::array();
    nlohmann::json failures = nlohmann::json::array();

    if (!pull) {
        // push: Local travel (not following symlink) is distributed to remote_root/rel by document.
        std::error_code ec;
        if (!fs::is_directory(local, ec)) return DaemonResponse::error("本地不是目录: " + local);
        fs::path root(local);
        for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::none, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            const auto& de = *it;
            std::error_code sec;
            if (fs::is_symlink(de.symlink_status(sec))) {
                skipped.push_back(de.path().string());
                spdlog::warn("[Transfer] 跳过符号链接: {}", de.path().string());
                if (de.is_directory(sec)) it.disable_recursion_pending();
                continue;
            }
            if (de.is_directory(sec)) continue;  // Empty directory is hidden over the recipient-end builder directory
            std::string rel = fs::relative(de.path(), root, sec).generic_string();
            std::string remote_file = rpath + "/" + rel;
            uint64_t fsz = static_cast<uint64_t>(de.file_size(sec));
            nlohmann::json r = transport_mgr_->stream_file_to(
                uuid, remote_file, force, de.path().string(),
                make_progress(rel, total_bytes, 0));
            if (r.value("success", false)) { ++ok_files; total_bytes += fsz; }
            else { ++fail_files; nlohmann::json f; f["file"] = rel; f["message"] = r.value("message", ""); failures.push_back(f); }
        }
    } else {
        // pull: First take the complete list of the remote end (which has jumped symlink) and pull back the local_root/rel one by one.
        nlohmann::json tree = transport_mgr_->list_remote_tree(uuid, rpath);
        if (!tree.value("success", false))
            return DaemonResponse::error(tree.value("message", "无法列举远端目录"), tree);
        fs::path root(local);
        for (const auto& e : tree.value("entries", nlohmann::json::array())) {
            std::string rel = e.value("rel_path", "");
            if (rel.empty()) continue;
            if (e.value("is_dir", false)) {
                std::error_code ec; fs::create_directories(root / rel, ec);
                continue;
            }
            std::string remote_file = rpath + "/" + rel;
            fs::path dst = root / rel;
            nlohmann::json r = transport_mgr_->fetch_file_streaming(
                uuid, remote_file, dst.string(), force, make_progress(rel, total_bytes, 0));
            if (r.value("success", false)) { ++ok_files; total_bytes += r.value("bytes", static_cast<uint64_t>(0)); }
            else { ++fail_files; nlohmann::json f; f["file"] = rel; f["message"] = r.value("message", ""); failures.push_back(f); }
        }
    }

    out["ok_files"] = ok_files;
    out["fail_files"] = fail_files;
    out["total_bytes"] = total_bytes;
    out["skipped_symlinks"] = skipped;
    out["failures"] = failures;
    std::string msg = "目录传输完成：成功 " + std::to_string(ok_files) + " 文件，失败 " +
                      std::to_string(fail_files) + "，跳过符号链接 " + std::to_string(skipped.size());
    return fail_files == 0 ? DaemonResponse::ok(msg, out) : DaemonResponse::error(msg, out);
}

void DaemonServer::unix_socket_thread() {
    spdlog::info("[DaemonServer] Unix socket thread started");

    while (running_.load()) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(unix_socket_fd_, &read_fds);

        struct timeval timeout;
        timeout.tv_sec = 1;
        timeout.tv_usec = 0;

        int ret = select(unix_socket_fd_ + 1, &read_fds, nullptr, nullptr, &timeout);
        if (ret < 0) {
            if (errno != EINTR) {
                spdlog::error("[DaemonServer] select() error: {}", strerror(errno));
                break;
            }
            continue;
        }

        if (ret == 0) {
            continue; // Timeout, continue to circulate.
        }

        // Accept New Connection
        int client_fd = accept(unix_socket_fd_, nullptr, nullptr);
        if (client_fd < 0) {
            // Turn off the competition: stop() will shut down the unix_socket_fd_ and block the select/accept line at this time.
            // EBADF - It's normal to shut down. It's not a mistake. It's only error when it's still running.
            if (!running_.load() || errno == EBADF) break;
            spdlog::error("[DaemonServer] accept() error: {}", strerror(errno));
            continue;
        }

        // Handle client in new threads
        std::thread([this, client_fd]() {
            // Read message length (4 byte , network bytes)
            uint32_t msg_len_net;
            if (read(client_fd, &msg_len_net, sizeof(msg_len_net)) != sizeof(msg_len_net)) {
                spdlog::error("[DaemonServer] Failed to read message length");
                close(client_fd);
                return;
            }

            uint32_t msg_len = ntohl(msg_len_net);
            if (msg_len == 0 || msg_len > 10 * 1024 * 1024) {
                spdlog::error("[DaemonServer] Invalid message length: {}", msg_len);
                close(client_fd);
                return;
            }

            // Read Message Contents
            std::vector<char> buffer(msg_len);
            size_t total_read = 0;
            while (total_read < msg_len) {
                ssize_t n = read(client_fd, buffer.data() + total_read, msg_len - total_read);
                if (n <= 0) {
                    spdlog::error("[DaemonServer] Failed to read message body");
                    close(client_fd);
                    return;
                }
                total_read += n;
            }

            std::string message(buffer.begin(), buffer.end());

            // Parsing and processing commands
            std::string correlation;
            try {
            const auto envelope=json::parse(message);
            if(envelope.is_object() && envelope.contains("request_id") && envelope["request_id"].is_string() && envelope["request_id"].get_ref<const std::string&>().size()<=128)
                correlation=envelope["request_id"].get<std::string>();
            DaemonCommand cmd = DaemonCommand::deserialize(message);
            spdlog::debug("[DaemonServer] Processing command: {}", cmd.command);

            // One frame [u32be len][JSON] writes about client_fd; MSG_NOSIGNAL protection from client breakup
            // SIGPIPE kills daemon. Returning to false indicates failure (client is gone).
            auto write_frame = [client_fd](const std::string& body) -> bool {
                uint32_t n = htonl(static_cast<uint32_t>(body.size()));
                if (send(client_fd, &n, sizeof(n), MSG_NOSIGNAL) != (ssize_t)sizeof(n)) return false;
                size_t off = 0;
                while (off < body.size()) {
                    ssize_t w = send(client_fd, body.data() + off, body.size() - off, MSG_NOSIGNAL);
                    if (w <= 0) return false;
                    off += static_cast<size_t>(w);
                }
                return true;
            };

            // Fluid command: Install a progress writer and en route send the is_final:false intermediate frame.
            // Returns write success: Failed (customer-disconnected /Ctrl+C) transmits to the transfer layer to trigger abort.
            tl_progress_writer_ = [&write_frame,&cmd](const DaemonResponse& pr) -> bool {
                DaemonResponse p = pr;
                p.request_id=cmd.request_id;
                p.data["is_final"] = false;
                return write_frame(p.serialize());
            };

            DaemonResponse response = handle_command(cmd);
            response.request_id=cmd.request_id;
            tl_progress_writer_ = nullptr;  // Clear it, and avoid suspense.

            // Final frame: Mark is_final:true, let CLI read multiple loops know the end.
            // Non-stream commands may return arrays (list_tasks), null, scalars.
            // Preserve their wire shape; is_final belongs to stream object data.
            if (response.data.is_object()) response.data["is_final"] = true;
            if (!write_frame(response.serialize()))
                spdlog::error("[DaemonServer] Failed to write final response");

            } catch (const std::exception& e) {
                tl_progress_writer_ = nullptr;
                spdlog::warn("[DaemonServer] Rejected client frame: {}", e.what());
                auto failure=DaemonResponse::error(e.what(),json::object(),"INVALID_REQUEST");
                failure.request_id=correlation;
                const auto body=failure.serialize();
                const auto size=htonl(static_cast<uint32_t>(body.size()));
                send(client_fd,&size,sizeof(size),MSG_NOSIGNAL);
                send(client_fd,body.data(),body.size(),MSG_NOSIGNAL);
            }
            close(client_fd);
        }).detach();
    }

    spdlog::info("[DaemonServer] Unix socket thread stopped");
}

} // namespace core
} // namespace r2r
