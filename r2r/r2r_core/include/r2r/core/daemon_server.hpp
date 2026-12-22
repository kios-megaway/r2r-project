/**
 * @file daemon_server.hpp
 * @brief R2R Damon Server
 */

#pragma once

#include <string>
#include <memory>
#include <atomic>
#include <functional>
#include <mutex>
#include "r2r/core/task_launch_ledger.hpp"
#include "r2r/core/memory_store.hpp"

#include <r2r/core/daemon_protocol.hpp>
#include <r2r/core/websocket_server.hpp>
#include <r2r/core/primitive_catalog.hpp>
#include <r2r/core/job_manager.hpp>

// Forward Declaration
namespace r2r {
namespace core {
    class R2RContext;
    class TimeBarrier;
}
namespace transport {
    class TransportManager;
}
namespace collab {
    class CollaborationManager;
    class TaskScheduler;
    class TaskRegistry;
}
}

namespace r2r {
namespace core {

/**
 * @brief Daemon Server Configuration
 */
struct DaemonConfig {
    std::string memory_path;
    std::string unix_socket_path = "/tmp/r2r_daemon.sock";
    WebSocketServerConfig websocket_config;
    bool enable_websocket = true;
    bool enable_unix_socket = true;
};

/**
 * @brief R2R Damon Server
 *
 * Provide a unified command interface to support Unix Socket and WebSocket ways
 */
struct StepManagementReplies;

class DaemonServer {
public:
    /**
     * @brief construction function
     */
    explicit DaemonServer(const DaemonConfig& config);

    /**
     * @brief Parsing Function
     */
    ~DaemonServer();

    /**
     * @brief Initialisation Service
     */
    void initialize_services(
        std::shared_ptr<R2RContext> context,
        std::shared_ptr<transport::TransportManager> transport_mgr,
        std::shared_ptr<collab::CollaborationManager> collab_mgr,
        std::shared_ptr<collab::TaskScheduler> task_scheduler,
        std::shared_ptr<collab::TaskRegistry> task_registry,
        std::shared_ptr<TimeBarrier> time_barrier
    );

    /**
     * @brief Launch Server
     */
    bool start();

    /**
     * @brief Stop Server
     */
    void stop();

    /**
     * Register the callback that terminates the Daemon main loop on shutdown.
     *
     * stop() closes server endpoints; the callback also stops daemon_main's loop.
     * The callback keeps ownership of that process-level state in daemon_main.
     */
    void set_shutdown_callback(std::function<void()> cb) { shutdown_callback_ = std::move(cb); }

    /**
     * @brief capability catalog. Available for list_primitives / describe_primitive and program validation.
     *
     * build() at startup by daemon_main. Returns references instead of copies: Cache inside the directory
     * (Python spec lazy load) The copy will render the cache ineffective and reset the import each time.
     */
    PrimitiveCatalog& catalog() { return catalog_; }

    /**
     * @brief Checking for running
     */
    bool is_running() const { return running_.load(); }
    nlohmann::json memory_command(nlohmann::json params);

    /**
     * @brief broadcasts the primitive log frame to all registered WebSocket clients (probe commands)
     *
     * worker was sent by Zenoh r2r/task/log/**, transport was analyzed and handed over here.
     * "type": "event", "event": "task_log", "data": "log_entry" to the CLI.
     * Unix socket is a request for - to be responsive and not able to push, so it only goes to WebSocket.
     */
    void broadcast_task_event(const nlohmann::json& event);
    void broadcast_log_event(const nlohmann::json& log_entry);

    /**
     * @brief Project Loading Processor (registered by daemon_main).
     *
     * Heavy project load logic (RuntimeConfig resolution, workingr pool shutdown+init, zenoh configuration,
     * reload_manifest, registry clear+load, catalog build, CONTINUE)
     * In the daemon_main closed bag - where include has config_loader/pool and can capture it.
     * context/scheduler/registry/catalog. DaemonServer is only responsible for three commands for + active.
     * The session guards, maintain zero dependence on config_loader/pool (with the idea of set_shutdown_callback).
     *
     * Participates in (config_path, force); returns to {success, message, name, uuid, tasks, coverage}.
     */
    using ProjectLoadFn = std::function<nlohmann::json(const std::string&, bool)>;
    void set_project_load_handler(ProjectLoadFn fn) { project_load_fn_ = std::move(fn); }

    /// Allows daemon_main to register the project path initially loaded on start-up (conforming reload/current).
    using WorkflowFn = std::function<nlohmann::json(const std::string&, const nlohmann::json&)>;
    void set_workflow_handler(WorkflowFn fn) { workflow_fn_ = std::move(fn); }

    void set_current_project(const std::string& config_path) { current_config_path_ = config_path; }
    /// Process Management (Job Layer): job_* command route to it; before reloading the project, make it stop the Job session in reverse order.
    void set_job_manager(std::shared_ptr<JobManager> jm) { job_manager_ = std::move(jm); }
    // The current project config path (empty = empty state). The root of the project (his father's father's directory) is @ marked for transfer.
    std::string current_project_config() const { return current_config_path_; }

private:
    DaemonResponse handle_task_management(const DaemonCommand& cmd);
    DaemonResponse handle_step_management(const DaemonCommand& cmd);
    void close_step_management();
    std::shared_ptr<StepManagementReplies> step_management_replies_;
    std::mutex step_management_mutex_;
    /**
     * @brief processing command
     */
    DaemonResponse handle_command(const DaemonCommand& cmd);

    // --- current transtask real-time progress: per-connection multi-frame response ---
    // One connection per thread (detached lambda / ws in unix_socket_thread)
    // thread_local save progress writer, natural, unlocked, non-strength. Fluid command handler is in transit
    // Call it to write the is_final:false middle frame; when all is finished, the handle_command returns the final frame.
    // Returns the value = wrote successfully. false indicates that the client has been disconnected (socket writing failed), according to which the current command is broken
    // Abort the transtask -- this is what happens when Ctrl+C / kills CLI or cancels it: CLI is over, daemon is next.
    // Writing progress frames fails, transtask cycles stop and temporary files are cleaned up.
    using ProgressWriter = std::function<bool(const DaemonResponse&)>;
    static thread_local ProgressWriter tl_progress_writer_;
    // Call for handler: Write a frame of progress (non-final frame). Returns the false = client that has been disconnected and should abort the transtask.
    // true (no progress, no disconnection from judgement) is always returned without a writer (non-flow connection).
    static bool emit_progress(const DaemonResponse& pr);
    // The flow file transfer command is fulfilled (the TransportManager flow path).
    DaemonResponse cmd_stream_transfer(const nlohmann::json& params, bool pull);

    // The implementation of three project orders (distributed here in handle_command).
    DaemonResponse cmd_load_project(const nlohmann::json& params);
    DaemonResponse cmd_reload_project(const nlohmann::json& params);
    DaemonResponse cmd_current_project();

    /**
     * @briefUnix Socket server thread
     */
    void unix_socket_thread();

private:
    WorkflowFn workflow_fn_;
    DaemonConfig config_;
    std::atomic<bool> running_{false};

    // WebSocket Server
    std::unique_ptr<WebSocketServer> websocket_server_;
    std::shared_ptr<TaskLaunchLedger> task_launch_ledger_;
    std::mutex task_launch_mutex_;
    std::shared_ptr<MemoryStore> memory_store_;
    std::mutex memory_mutex_;

    // Unix Socket
    int unix_socket_fd_ = -1;
    std::unique_ptr<std::thread> unix_socket_thread_;

    // Service Reference
    std::shared_ptr<R2RContext> context_;
    std::shared_ptr<transport::TransportManager> transport_mgr_;
    std::shared_ptr<collab::CollaborationManager> collab_mgr_;
    std::shared_ptr<collab::TaskScheduler> task_scheduler_;
    std::shared_ptr<collab::TaskRegistry> task_registry_;
    std::shared_ptr<TimeBarrier> time_barrier_;

    // shutdown command exits the callback. daemon_main is registered as "places g_running=false".
    // shutdown only closes the port without backing back the process (old behaviour) and must therefore register.
    std::function<void()> shutdown_callback_;

    // A directory of abilities. Holds in value: it carries its own mutex with the cache, and its life cycle should be consistent with that of the server.
    PrimitiveCatalog catalog_;

    // Project loading: The processor is registered by daemon_main (see set_project_load_handler).
    ProjectLoadFn project_load_fn_;
    std::string current_config_path_;    // Current loaded project config path (empty = space)
    std::mutex reload_mutex_;
    std::shared_ptr<JobManager> job_manager_;            // Serialized load/reload

    // Local access rights: When local_auth opens, sensitive commands must be matched with __token.
    // token was generated by daemon and written to the 0600 file, CLI was read and injected from the same file.
    // An empty token = is not open (all commands are released in handle_command).
    std::string local_token_;
public:
    void set_local_token(const std::string& tok) { local_token_ = tok; }
};

} // namespace core
} // namespace r2r
