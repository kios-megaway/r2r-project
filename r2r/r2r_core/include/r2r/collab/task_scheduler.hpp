#pragma once

#include "r2r/collab/collaboration_manager.hpp"
#include "r2r/collab/task_registry.hpp"
#include "r2r/collab/task_journal.hpp"
#include "r2r/collab/stream_capture.hpp"
#include "r2r/core/primitives.hpp"
#include "r2r/core/stream_manager.hpp"
#include "r2r.pb.h"

#include <vector>
#include <string>
#include <memory>
#include <future>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <deque>
#include <thread>
#include <functional>
#include <nlohmann/json.hpp>

namespace r2r::transport { class TransportManager; }
namespace r2r::core { class PrimitiveCatalog; }  // scheduler Check directory environment (for forward statements to avoid back-to-back dependence)
namespace r2r::core { class BoundedExecutor; }

#include "r2r/collab/session_debugger.hpp"
namespace r2r::collab {

using MonitorCallback = std::function<void(const nlohmann::json&)>;

struct ExecutionContext {
    std::string requester_uid;
    std::string task_id;
    // Step ID: Stream resources are located in the (task_id, step_id, stream_id) triad.
    // It is needed to match the context of the Worker Stream with the concrete steps.
    // RPC et al. call empty.
    std::string step_id;
    // CPU homogeneity: specify which core the step is to run, and empty arrays indicate unlimited
    std::vector<int> cpu_cores;
    // CPU exclusion: specify the core on which the step cannot run
    // cpu_cores priority when cpu_cores and cpu_exclude exist simultaneously
    std::vector<int> cpu_exclude;
    ExecutionContext(std::string uid = "", std::string tid = "", std::string sid = "")
        : requester_uid(std::move(uid)), task_id(std::move(tid)), step_id(std::move(sid)) {}
};

struct RuntimeTask {
    r2r::proto::DistributedTaskUnit unit;
    std::set<std::string> remaining_dependencies;
    std::set<std::string> stop_conditions;
    std::set<std::string> watchdog_nodes;

    nlohmann::json dependency_logic;
    std::set<std::string> satisfied_signals;

    std::shared_ptr<std::atomic<bool>> cancel_flag = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<SessionDebugger> debugger;
    bool debug_admitted = false;
    bool capture_inputs = false;
    bool capture_blobs = false;
    bool debug_trace = false;
    bool is_running = false;

    bool require_re_auction = false;
    std::string remote_executor;
    bool awaiting_launch = false;

    int timeout_ms = 0;
    int max_retries = 0;
    int retry_interval_ms = 1000;
    int current_retry_count = 0;
};

struct ActiveSession {
    std::string session_id;
    std::string task_name;
    std::string coordinator_uid;
    bool reinject = false;
    bool foreach_managed = false;
    bool arbitration_managed = false;
    bool distributed_results = false;
    bool coordinated_graph = false;
    uint64_t composition_activations = 0;
    // Distinguishes an all-background session (no natural terminal condition)
    // from a finite session whose terminal signals have all settled/skipped.
    bool has_terminal_conditions = false;
    std::set<std::string> pending_terminal_signals;
    std::set<std::string> impossible_signals;

    struct StepInfo {
        r2r::collab::TaskRequest original_req;
        std::string current_node_uid;
        std::vector<std::string> downstream_step_ids;
        r2r::proto::DistributedTaskUnit last_unit;
        // Permanent step: failure to terminate the signal as a session does not trigger global suspension
        bool is_background = false;
        bool dynamic_remote = false;
        nlohmann::json telemetry;
        std::shared_ptr<std::set<uint64_t>> trace_cursors;
        std::string terminal_digest;
        std::string terminal_executor;
        bool terminal_published = false;
        bool result_committed = false;
        bool result_failed = false;
        bool skipped = false;
        bool launched = false;
        bool interrupt_requested = false;
        bool admission_revoked = false;
        bool dispatch_attempted = false;
        // blobs output of step for downstream steps
        std::vector<r2r::Blob> output_blobs;
    };
    std::map<std::string, StepInfo> steps;
    struct Race {
        std::set<std::string> members;
        std::string winner;
        std::map<std::string, TaskEvent> terminals;
        std::chrono::steady_clock::time_point deadline;
        bool closing = false, finalized = false;
    };
    std::map<std::string, Race> races;

    // Compiled result: Record which node each step is assigned for use in COMPILATION_COMPLETED events
    nlohmann::json compilation_result;
    nlohmann::json flow_ref;
};

struct ArbitrationSession;
struct TaskIOState;
class TaskControl;
class DeviceAuthority;

class TaskScheduler {
public:
    TaskScheduler(r2r::core::R2RContext& context,
                  CollaborationManager& collab_manager,
                  std::shared_ptr<r2r::transport::TransportManager> transport,
                  std::shared_ptr<TaskRegistry> registry);
    ~TaskScheduler();

    void set_monitor_callback(MonitorCallback cb) { monitor_callback_ = cb; }

    /**
     * Inject the capability catalog after catalog.build().
     *
     * The catalog is owned by DaemonServer and constructed after the scheduler.
     * Environment lookup uses it only during task execution; nullptr selects the
     * default Worker environment.
     */
    void set_catalog(r2r::core::PrimitiveCatalog* catalog) { catalog_ = catalog; }

    /**
     * @brief session log. For task_status / session_report queries, it is the only permanentization.
     *
     * Returns references: There are internal mutex and caches, and the copy will invalidate the cache.
     */
    TaskJournal& journal() { return journal_; }
    void enable_replica_recovery(const std::string& directory);
    void checkpoint_replica_context(const std::string& session,const std::string& service);
    nlohmann::json capability_catalog(const nlohmann::json&);
    nlohmann::json session_trace(const nlohmann::json&);
    nlohmann::json channel_capture(const nlohmann::json&);
    nlohmann::json task_io(const nlohmann::json&);
    nlohmann::json capture_stream(const std::string&,const std::string&,const std::string&,int,size_t);
    nlohmann::json execution_readiness(const std::string&);
    nlohmann::json step_inventory(const std::string& session_id);
    nlohmann::json resource_snapshot(const nlohmann::json& filters = nlohmann::json::object());
    nlohmann::json flow_step_state(const std::string& session_id, const std::string& step_id);
    nlohmann::json conversation_query(const std::string& command, const nlohmann::json& params);
    nlohmann::json describe_arbitration(const std::string& session_id, const std::string& scope_path = "/task", const std::string& after = "", size_t limit = 64, bool details = true);
    nlohmann::json inspect_session(const std::string& session_id, bool include_data = false);
    nlohmann::json submit_task_event(const std::string&, const std::string&, const nlohmann::json&, bool internal_monitor = false);
    void configure_devices(const std::string& path);
    nlohmann::json device_actions(const std::string& activation = "");
    nlohmann::json query_device(const std::string& activation);
    nlohmann::json reconcile_device(const std::string& activation,const nlohmann::json& receipt);

    // Supports running-time parameter injection
    // Started_session: Write to this session on non-empty time id (to be written immediately after generation, then even if start failed, the session
    // SESSION_FAILED has also entered journal to call for reconciliation on this basis.
    bool execute_task(const std::string& task_name, const nlohmann::json& runtime_params = {},
                      std::string* started_session = nullptr);

    // Execute a captured registered definition so hot edits cannot change a pending run.
    bool execute_named_plan(const nlohmann::json& plan, const std::string& task_name,
                            const nlohmann::json& runtime_params = {}, std::string* started_session = nullptr,
                            const nlohmann::json& debug = nullptr, const nlohmann::json& launch = nullptr);
    nlohmann::json debug_control(const std::string&, const std::string&, const nlohmann::json&);
    void observe_debug_log(const nlohmann::json&);
    bool debug_enabled(const std::string&);
    nlohmann::json debug_state(const std::string&);

    // Implementation of dynamic / temporary tasks
    bool execute_dynamic_task(const nlohmann::json& plan_json, const nlohmann::json& runtime_params = {}, std::string* started_session = nullptr);

    /**
     * @brief preheating task: compile DAG, allocate nodes, preload all primitives
     *
     * Preheating before actual implementation takes place:
     * 1. Clean up all worker case pool caches (ensure clean environment)
     * 2. Compiled tasks DAG and bid allocation
     * 3. preloads all primitives assigned to this node
     * 4. does not actually carry out its task, only prepares for the environment.
     *
     * @param task_name Task Name
     * @param runtime_params running time parameters (optional)
     * @return preheating results { "success": bool, "message": str, "primitives_loaded": [...] }
     *
     * Typical use of scene:
     * ```
     * warmup_task vla_grasp_scene  # preheat VLA capture task
     * execute_task vla_grasp_scene # Actual execution (no need to wait for the model to be loaded)
     * ```
     */
    nlohmann::json warmup_task(const std::string& task_name, const nlohmann::json& runtime_params = {});

    void cancel_all();
    /// Cancel single session (collaboration, single session version with cancel_all): clear local status, set Worker to remove slots,
    /// Sends SESSION_CANCELLED and broadcasts <sid>_CANCEL. The session is empty when it is closed or it does not exist.
    void cancel_session(const std::string& session_id);

    // Project heavy load support: active session number /ids (for active guard before reloading) and acceptance of a switch for a new task
    // (Reload windows with false, rejecting new execute/dispatch, avoiding entering the re-starting worker pool).
    size_t active_session_count();
    std::vector<std::string> active_session_ids();
    void set_accepting(bool v) { accepting_.store(v); }
    bool is_accepting() const { return accepting_.load(); }

    bool handle_dispatch(const std::string& session_id,
                         const std::string& scheduler_uid,
                         const std::vector<r2r::proto::DistributedTaskUnit>& units,
                         const nlohmann::json& step_map = nlohmann::json::object(), bool foreach_stage = false,
                         bool subgraph_stage = false, const std::string& remote_executor = {});

    /// Plan registration must precede this acknowledged, idempotent start.
    bool start_registered_session(const std::string& session_id, const std::string& coordinator);

    void handle_signal(const std::string& signal_uuid, bool success, const std::string& source_uid);

    bool update_dependency_node(const std::string& step_uuid, const std::string& old_node, const std::string& new_node);

    std::future<r2r::core::ExecutionResult> execute_local(const std::string& primitive_id,
                                                          const std::string& params_json,
                                                          const ExecutionContext& ctx,
                                                          const std::vector<r2r::Blob>& input_blobs = {},
                                                          std::shared_ptr<std::atomic<bool>> task_cancel_flag = nullptr);

    /**
     * Execute synchronously on the current thread.
     *
     * Dispatch supervisors already run in the thread pool. Enqueuing again and then
     * waiting would consume two threads per step and can starve the inner work.
     * External RPC callers use execute_local() when they need a future.
     */
    r2r::core::ExecutionResult execute_local_blocking(const std::string& primitive_id,
                                                      const std::string& params_json,
                                                      const ExecutionContext& ctx,
                                                      const std::vector<r2r::Blob>& input_blobs = {},
                                                      std::shared_ptr<std::atomic<bool>> task_cancel_flag = nullptr);

    nlohmann::json replica_status() const;
    nlohmann::json migrate_replica(const nlohmann::json&);

    // Acquisition of step blob data (for RPC requests)
    std::vector<r2r::Blob> get_step_blobs(const std::string& session_id, const std::string& step_id);

    /**
     * Return and cache the primitive's declared environment.
     *
     * Python declarations require a Worker describe round trip; native declarations
     * come from the registry. An empty environment selects the default Worker pool.
     */
    std::string primitive_environment(const std::string& primitive_id);

    // Clear blob data for sessions
    void cleanup_session_blobs(const std::string& session_id);

private:
    r2r::core::ExecutionResult run_composition(const std::string&,const std::string&,const nlohmann::json&,const std::shared_ptr<std::atomic<bool>>&);
    std::recursive_mutex compilation_mutex_;
    std::atomic<uint64_t> composition_sequence_{0};
    bool start_arbitration(const nlohmann::json&,const std::string&,const std::string&,const nlohmann::json&);
    void run_arbitration(std::shared_ptr<ArbitrationSession>);
    void arbitration_terminal(const TaskEvent&);
    void close_arbitration_session(const std::string&);
    void arbitration_signal(const std::string&,const std::string&,const std::string&,const nlohmann::json&,const std::string&);
    std::mutex arbitration_mutex_;
    std::map<std::string,std::shared_ptr<ArbitrationSession>> arbitration_sessions_;
    std::vector<std::future<void>> arbitration_jobs_;
    std::atomic<bool> arbitration_stopping_{false};
    std::shared_ptr<TaskControl> task_control_;
    std::shared_ptr<DeviceAuthority> device_authority_;
    std::mutex control_jobs_mutex_;
    std::vector<std::future<void>> control_jobs_;
    std::map<std::string, std::vector<r2r::proto::DistributedTaskUnit>> compile_dag(
        const nlohmann::json& plan,
        const std::string& task_name,
        const std::string& session_id,
        const nlohmann::json& runtime_params,
        bool foreach_stage = false,
        std::string* failure_reason = nullptr, bool subgraph_stage = false
    );

    bool start_foreach(const nlohmann::json& plan, const std::string& name, const std::string& sid,
                       const nlohmann::json& params);
    void run_foreach(nlohmann::json plan, std::string name, std::string sid);
    std::mutex foreach_mutex_;
    std::vector<std::future<void>> foreach_jobs_;
    std::atomic<bool> foreach_stopping_{false};

    void interrupt_scope(const std::string&, const std::vector<std::string>&);
    void skip_scope_step(const std::shared_ptr<RuntimeTask>&);
    void run_unit(std::shared_ptr<RuntimeTask> task);
    void satisfy_dependency(std::shared_ptr<RuntimeTask> task, const std::string& uuid);
    void handle_re_auction(std::shared_ptr<RuntimeTask> task);
    void watchdog_loop();
    r2r::core::ExecutionResult handle_task_result(const nlohmann::json& request, const std::string& caller);
    r2r::core::ExecutionResult stop_remote_session(const std::string& sid, const std::string& caller);
    void confirm_session_stop(TaskEvent event, std::set<std::string> participants);
    std::future<r2r::core::ExecutionResult> execute_local_tracked(const std::string&, const std::string&,
        const ExecutionContext&, const std::vector<r2r::Blob>&, std::shared_ptr<std::atomic<bool>>, std::shared_ptr<void>);
    r2r::core::ExecutionResult launch_remote_step(const std::string& sid, const std::string& step,
                                                  const std::string& caller);
    void emit_step_result_facts(const std::string& sid, const std::string& step,
                                const nlohmann::json& params, const nlohmann::json& result);
    void recover_step(const std::string& session_id, const std::string& step_id);
    /**
     * @brief force termination of a local session
     *
     * @param due_to_failure true says that "the steps failed and could not be resumed" and that it is not possible to restore them.
     *        Mark as SESSION_FAILED; false for "enlightened cancellation"
     *        SESSION_CANCELLED。
     *
     * This parameter is necessary: it's a completely different action to the model -- and it's canceled means someone's doing it.
     * If you stop it, you lose. You need to make a decision.
     * As a result, the "navigation timeout caused the abortion of the task" was shown in list_sessions as "cancelled".
     */
    bool abort_session_internal(const std::string& session_id, bool due_to_failure = false,
                                const std::string& detail = {}, ErrorClass failure = ErrorClass::PrimitiveError,
                                const std::string& missing_executor = {}, const std::string& unresolved_step = {});

    /**
     * @brief sends out a structured event: + returns + Zenoh
     *
     * Three go-and-go configurations to avoid "real-time-flowing fields" and "fields in logs"
     * Inconsistencies -- that kind of inconsistency invalidates ex post facto decisions.
     *
     * tasks_mutex_: This function writes a file (JSONL drops) and sends a Zenoh.
     * Doing these within the lock will place the dispatch main path card on IO. The caller must call ** after ** releases the lock.
     */
    void emit_event(const TaskEvent& e);

    nlohmann::json checkpoint_execution_contract(const std::string& action);
    void observe_stream_aggregator(const nlohmann::json&);
    void discover_stream_replicas();
    r2r::core::ExecutionResult accept_replica_discovery(const nlohmann::json&,const std::string&);
    std::mutex replica_discovery_mutex_;
    struct ReplicaDiscoveryObservation {
        nlohmann::json event;
        std::chrono::steady_clock::time_point seen;
        std::map<std::string,std::chrono::steady_clock::time_point> scanned;
    };
    std::map<std::pair<std::string,std::string>,ReplicaDiscoveryObservation> replica_discovery_;
    std::future<void> replica_discovery_job_;
    bool launch_replica(const std::string&,const std::string&,const std::string&,const nlohmann::json&);
    bool dispatch_dynamic_unit(const std::string& session_id, r2r::proto::DistributedTaskUnit unit,
                               bool subgraph_stage = false);
    r2r::core::ExecutionResult handle_dynamic_terminal(const nlohmann::json&, const std::string&, bool coordinator_not_started = false);
    void send_dynamic_terminal(const r2r::proto::DistributedTaskUnit&, TaskEvent&,
                               bool killed = false, bool not_started = false);

    void publish_dynamic_terminal(TaskEvent event, const nlohmann::json& params, const std::string& signal);
    void settle_races(const std::string& session_id);
    r2r::core::ExecutionResult control_remote_activation(const nlohmann::json&, const std::string&);
    std::string execution_incarnation_;

    bool start_distributed_session(const std::string& session_id,
        const std::map<std::string, std::vector<r2r::proto::DistributedTaskUnit>>& participants);

    /**
     * @brief session failed at start-up (can't compile DAG, or send rejected)
     *
     * inject_plan has returned to ‘sentenced’ and has not been able to do so before it was completely invisible.
     * There's nothing going on, there's only one line of spdlog::error. The model will always wait for a result that won't come.
     */
    void emit_session_failure(const std::string& session_id,
                              const std::string& task_name,
                              const std::string& detail);

private:
    r2r::core::R2RContext& context_;
    CollaborationManager& collab_manager_;
    std::shared_ptr<r2r::transport::TransportManager> transport_;
    std::shared_ptr<TaskRegistry> registry_;

    // Capability directory: Runs by naming the environment according to the directory in which the primitive is located. setter is injected.
    // It is possible to be nulrptr (degraded behaviour if not injected).
    r2r::core::PrimitiveCatalog* catalog_ = nullptr;

    MonitorCallback monitor_callback_;
    std::mutex task_io_mutex_;
    std::atomic<size_t> task_io_count_{0};
    std::map<std::string,std::shared_ptr<TaskIOState>> task_io_;
    void prepare_task_io(const std::string&,const nlohmann::json&);
    void record_task_io(const std::string&,const std::string&,const nlohmann::json&);
    void close_task_io(const std::string&);
    void archive_task_io(const std::string&);
    nlohmann::json task_io_snapshot(const std::string&,const nlohmann::json&);

    void remember_closed_session(const std::string& sid);
    void finish_session(const std::string& sid, const std::string& status);
    std::atomic<bool> cancel_token_{false};
    std::atomic<uint64_t> cancel_epoch_{0}; // new task must not resurrect an older readiness wait

    // Whether or not to accept a new task (the project reload window contains false). Default true does not affect existing behaviour.
    std::atomic<bool> accepting_{true};

    std::mutex tasks_mutex_;
    std::vector<std::shared_ptr<RuntimeTask>> pending_tasks_;
    std::map<std::string, std::shared_ptr<RuntimeTask>> running_tasks_;
    // Bounded early-arrival ledger: UUIDs are unique per compilation/session.
    std::set<std::string> processed_signals_;
    std::deque<std::string> processed_signal_order_;
    std::set<std::string> closed_sessions_;
    std::deque<std::string> closed_session_order_;
    std::map<std::string, std::string> closed_coordinators_;
    // Count executions until both supervision and any timed-out inner invocation exit.
    std::map<std::string, std::shared_ptr<std::atomic<size_t>>> in_flight_executions_;
    bool session_execution_stopped(const std::string& sid); // tasks_mutex_ held
    std::unique_ptr<r2r::core::BoundedExecutor> stop_confirmation_executor_;

    struct TerminalReceipt {
        std::string executor, completion, digest;
        bool published = true;
    };
    using ReceiptKey = std::pair<std::string, std::string>;
    std::map<ReceiptKey, TerminalReceipt> terminal_receipts_;
    std::deque<ReceiptKey> terminal_receipt_order_;

    std::map<std::string, ActiveSession> active_sessions_;

    std::thread watchdog_thread_;
    std::atomic<bool> watchdog_running_{true};

    // Stream Manager
    std::unique_ptr<r2r::core::StreamManager> stream_manager_;

    // Session log: The memory snapshot of the structured event and the JSONL dropboard.
    // Hold by value, life cycle consistent with scheduler.
    TaskJournal journal_;
    StreamCapture stream_captures_;
    // Accessed under tasks_mutex_; absent for ordinary sessions.
    std::atomic<size_t> debug_session_count_{0};
    std::map<std::string, std::shared_ptr<SessionDebugger>> debug_sessions_;
    std::set<std::string> debug_capture_inputs_;
    std::set<std::string> debug_capture_blobs_;
    std::shared_ptr<SessionDebugger> debug_controller(const std::string&);
    void debug_report(const std::string&, const std::shared_ptr<SessionDebugger>&);
    r2r::core::ExecutionResult debug_service_call(const std::string&, const std::string&,
        const nlohmann::json&, const std::shared_ptr<std::atomic<bool>>&);

    // Global blob storage: for cross-node blob transtask
    // Key: session_id + "_" + step_id
    // Value: blobs for the output of this step
    std::map<std::string, std::vector<r2r::Blob>> global_blob_store_;
    std::mutex blob_store_mutex_;

    // Original named environment cache. primitive_environment's describe travel costs a lot.
    // Press the primitive_id cache result (a blank string also caches to avoid repeating describe in the undeclared environment).
    std::map<std::string, std::string> primitive_env_cache_;
    std::mutex primitive_env_cache_mutex_;
};

} // namespace r2r::collab
