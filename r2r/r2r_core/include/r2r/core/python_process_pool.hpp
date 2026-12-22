#pragma once

#include <string>
#include <vector>
#include <queue>
#include <set>
#include <memory>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <map>
#include <functional>
#include <shared_mutex>
#include <nlohmann/json.hpp>
#include "r2r/core/worker_cancel.hpp"
// r2r::Blob - PythonTaskRequest/Result holds blob in value.
// When it's not included, std::vector<r2r::Blob> will be degraded into int, reporting a bunch of strange things.
// "request for member 'size' in ... non-class type 'int'"。
#include "r2r/types.hpp"

namespace r2r::core {

/**
 * Worker command loop: receive a command, execute, and return the result.
 *
 * The launcher calls this after exec. It initializes CPython, registers the
 * native stream module, and runs until pipe EOF or an error.
 * pipe_in_fd carries Daemon commands; pipe_out_fd carries Worker results.
 * script_dir joins sys.path; worker_id identifies logging and cancellation slots.
 */
void worker_main_loop(int pipe_in_fd, int pipe_out_fd,
                      const std::string& script_dir, int worker_id);

/**
 * @briefPythonWorker Process Packing
 */
struct PythonWorkerProcess {
    int pid = -1;                // Subprocess PID
    int pipe_to_worker[2];       // Father ' s Tune [0]=readend (son), [1]=writeend (father)
    int pipe_from_worker[2];     // [0]=read (, ), [1]=write, (, )
    std::atomic<bool> busy{false};
    std::atomic<bool> alive{true};
    // The current task has been requested to be cancelled (cancer_step/cancer_session or review_result observation).
    // Once again, cancel has been convicted of "surged" and forced to kill.
    std::atomic<bool> cancel_requested{false};
    // Upgrade cancelled: receive_result sees SIGKILL, no longer waiting for collaboration to exit.
    std::atomic<bool> force_kill{false};

    // waitpid has been recycled. alive=false only means "no more living."
    // It's not like it's recovered -- the collapse of the worker will be a zombie process until it's waitpid.
    // Access is limited to pool_mutex_'s path or configuration, so it is common bool.
    bool reaped = false;

    int worker_id = -1;          // Also used as a downscript for shared memory cancellation tables

    // belong to a named environment. Empty string = default environment. acquire/release press this sub-barrel.
    std::string environment;

    // (session_id/step_id), currently in operation, for step-by-step cancellation.
    // Be protected by the pool_mutex_ of the process pool.
    std::string current_session_id;
    std::string current_step_id;

    // Protected by pool_mutex_; idle eviction never selects a busy worker.
    std::chrono::steady_clock::time_point idle_since = std::chrono::steady_clock::now();

    PythonWorkerProcess() {
        pipe_to_worker[0] = pipe_to_worker[1] = -1;
        pipe_from_worker[0] = pipe_from_worker[1] = -1;
    }

    ~PythonWorkerProcess();

    // fork+exec is an independent r2r_worker process. Cancel the / time deviation passed by the known shm segment (nature pointer undisclosed).
    // Exec Survives), so pass the name of the section + the bottom of the slot + the total number of slots, by name attach on the side of the worker.
    //
    // Named Environment: worker_bin_override is not empty and is used as a worker implementer (e.g.
    // bin/r2r_worker_py311, otherwise default resolution_worker_bin;venv_site/python_home
    // before exec. Setenv PYTHONPATH/ PYTHONHOME, to use the venv for the environment.
    bool start(const std::string& script_dir, int worker_id, const std::string& zenoh_config_json,
               const std::string& cancel_shm, size_t cancel_slot, size_t cancel_count,
               const std::string& time_shm,
               const std::string& worker_bin_override = "",
               const std::string& venv_site = "",
               const std::string& python_home = "",
               const std::vector<int>& cpu_cores = {});

    /**
     * Close the command pipe to request graceful child exit without waiting.
     *
     * Reaping is separate so the pool can notify every Worker before waiting, rather
     * than paying each Worker's shutdown timeout in sequence.
     */
    void request_stop();

    /**
     * @brief unobstructed recovery subprocess
     * @return true indicates recovered (or not required); false indicates that the subprocess is still in operation
     */
    bool try_reap();

    /** @brief SIGKILL and block recovery for graceful exit time after hours. */
    void force_kill_and_reap();

    /** @brief request_stop + waits for 2 seconds + to kill, if necessary, for analysis and individual discontinuation */
    void stop();

    bool is_alive() const { return alive.load(); }
};

/**
 * @brief Python Task request
 */
struct PythonTaskRequest {
    int acquisition_timeout_ms = 0; // Zero preserves ordinary invocation admission.
    int keep_idle_workers = 0; // Additional residents leave room for finite work.
    // parent-only, not serialized. The two qualifiers are different and must be separated:
    //   cancelled  = session / step cancelled: collaboration, self-returns after shm cancels slots, etc.
    //                More than cancel_kill_timeout was forced to kill (final KILLED).
    //   hard_stop  = RPC cut-off: The caller has given up and after the slot 100ms is forced to kill for recycling.
    std::function<bool()> cancelled;
    std::function<bool()> hard_stop;
    std::string primitive_id;
    std::string params_json;
    nlohmann::json stream_context;  // Context of Stream (optional)

    // For orientation cancellation: Scheduler therefore finds Worker to carry this step
    std::string session_id;
    std::string step_id;

    // Participation in blob, sent to Worker under a pipe frame (see worker_pipe_codec.hpp).
    // The previous multi-process path was dropped directly into the blob, and the Python primitive did not capture any binary data.
    std::vector<r2r::Blob> input_blobs;

    // Initialisation Configuration of primitive implementation (optional)
    // init() method to be passed to the primitive for initialization of model loading, device opening, etc.
    nlohmann::json init_config;

    // CPU homogeneity (optional)
    // cpu_cores: specifies which core the task is running, and empty arrays are unlimited
    // cpu_exclude: Specify which core the task cannot run on
    // When both exist, the cpu_cores priority (cpu_exclude ignored)
    std::vector<int> cpu_cores;
    std::vector<int> cpu_exclude;

    // Name environment. Empty = default environment. Scheduler fills it in from the primitive spec.environment.
    // The process pool thus guides the task to the worker drums that correspond to the worker enforceable + venv.
    std::string environment;
};

/**
 * Lightweight named-environment definition for the process pool.
 *
 * daemon_main converts RuntimeConfig::EnvironmentDef into this structure.
 * Keeping config_loader.hpp out of this header avoids linking yaml-cpp into
 * ABI-specific Worker launchers.
 */
struct PoolEnvironment {
    std::string name;               // Environment name (primitive spec.environment quote; empty = default)
    std::string python_worker_bin;  // worker Executable Path; empty = default resolve_worker_bin
    std::string venv_site;          // venv site-packages-worker prefix to PYTHONPATH
    std::string python_home;        // PYTHONHOME for optional worker
    std::string primitive_dir;      // --script-dir for Worker; global for empty =
    int pool_size = 0;              // 0 = Follow the global pool_size
    bool on_demand = false;        // Native backend: no baseline reservation.
};

/**
 * @brief Python Task results
 */
struct PythonTaskResult {
    bool success = false;
    std::string message;
    int exit_code = 0;
    nlohmann::json data;
    nlohmann::json checkpoint;
    double execution_ms = 0; // Worker-side invocation duration; excludes pool acquisition.

    // blob output in primitive, returned with result frame
    std::vector<r2r::Blob> blobs;

    // After the cancellation, the primitive was not returned on its own within the deadline and was sent back by SIGKILL.
    bool killed = false;
    bool not_started = false;
    // killed is passed via ExecutionResult.error_code to the scheduler (consumable negative value for SIGKILL)
    static constexpr int kKilledExitCode = -9;
};

/**
 * Singleton pool of Python Worker subprocesses grouped by environment.
 *
 * Daemon keeps Python initialization inside fork/exec Workers. execute() dispatches
 * through pipes and waits for a result. Dynamic growth obeys environment and
 * node-wide limits; idle processes can shrink back to the environment baseline.
 */
class PythonProcessPool {
public:
    static PythonProcessPool& instance() {
        static PythonProcessPool inst;
        return inst;
    }

    PythonProcessPool(const PythonProcessPool&) = delete;
    PythonProcessPool& operator=(const PythonProcessPool&) = delete;

    /**
     * @brief Initialization Process Pool
     * @param script_dir Python script directory (to worker for sys.path)
     * @parampol_sizeworker number, default 4
     * @param zenoh_config_json Zenoh Configure JSON String
     */
    //
    // Named Environment: environments is empty single-barrel, equal to the value of old behavior by byte;
    // Non-empty poach each environment with a set of worker of its worker_bin + venv, supplemented by a default barrel load
    // No primitive for environment declared.
    // Pol_size = baseline ** fork at start-up** worker numbers (baseline).
    // max_size  = operates at the maximum limit that needs to be expanded (0 = fixed pool, or max=baseline, which is not extended,
    //             ** Dynamic amplification enabled when max_size > baseline **:
    //             acquire does not have free worker and does not meet the ceiling for a temporary fork new worker.
    // idle_timeout_ms: surplus idle workers retire after this delay; 0 disables retirement.
    // total_max_size: node-wide cap across all buckets (0 uses max_size).
    // Baselines must fit this cap; per-environment fixed sizes remain reservations.
    // Empty worker_cpu_cores captures the calling thread allocation once for the pool.
    void add_native_environment(const std::string& name, const std::string& directory);
    void remove_native_environment(const std::string& name);

    bool init(const std::string& script_dir, int pool_size = 4, const std::string& zenoh_config_json = "",
              const std::vector<PoolEnvironment>& environments = {}, int max_size = 0,
              int idle_timeout_ms = 60000, int total_max_size = 0,
              const std::vector<int>& worker_cpu_cores = {});

    /**
     * @brief closes process pool , waiting for all worker exits
     */
    void shutdown();

    /**
     * @brief execute Python primitive ( blocking until ) is completed
     * @param req Task request
     * @return Implementation Results
     */
    PythonTaskResult execute(const PythonTaskRequest& req);

    /**
     * Read Python primitive metadata through one blocking Worker round trip.
     *
     * Daemon does not initialize Python. On success, result.data contains spec JSON;
     * on failure, success=false and message explains the import or declaration issue.
     * Callers can retain a stub so one broken module does not hide the whole catalog.
     * Cache results to avoid repeated imports. environment routes the request to its
     * Worker pool and sys.path; an empty name selects the default environment.
     */
    PythonTaskResult describe(const std::string& primitive_id, const std::string& environment = "");

    /**
     * @brief Checking Process Pool Initialized
     */
    bool is_initialized() const { return initialized_.load(); }

    /**
     * @brief acquisition of survival worker number
     */
    int alive_worker_count() const;
    nlohmann::json resource_workers() const;

    /**
     * Request cooperative cancellation for a step through shared memory.
     *
     * Primitive loops poll r2r.is_cancelled(), then return normally to release stream
     * resources and finalize results. Return whether the executing Worker was found.
     */
    bool cancel_step(const std::string& session_id, const std::string& step_id);

    /**
     * @brief Cancels all steps under way under a session
     * Number of steps @return has been requested to cancel
     */
    int cancel_session(const std::string& session_id);
    /// The number of Worker (busy and current_session_id matches) that are performing the session step.
    int running_count(const std::string& session_id) const;

    /**
     * @briefChooseCut-up limit (ms). Primitive does not respond to cancellation until SIGKILL.
     * 100ms is the lower limit. RPC 's cut-off and stoppage are not affected by this value.
     */
    void set_cancel_kill_timeout_ms(int ms);
    int cancel_kill_timeout_ms() const { return cancel_kill_timeout_ms_.load(); }

    /**
     * Escalate cancellation by terminating Workers already asked to stop.
     *
     * include_fresh also kills Workers that observe cancellation during this call.
     * Return the number of Workers already in the cancellation-requested state.
     */
    /// session_id upgrades only the Worker of the session when it is not available.
    int escalate_cancels(bool include_fresh = false, const std::string& session_id = "");

    /**
     * Initialize and cache a primitive without executing it.
     *
     * Preloading moves model/device initialization ahead of dispatch. Worker affinity
     * routes later calls to a process that already holds the instance.
     * init_config supplies init() parameters; environment selects its Worker pool.
     */
    PythonTaskResult preload_primitive(const std::string& primitive_id,
                                       const nlohmann::json& init_config = nlohmann::json::object(),
                                       const std::string& environment = "",
                                       const std::vector<int>& cpu_cores = {},
                                       const std::vector<int>& cpu_exclude = {});

    /**
     * Clear cached instances in every Worker before a fresh warmup.
     *
     * Requires an idle pool. Return the number of cleared Workers, or -1 when the
     * pool is busy or cleanup fails.
     */
    int clear_all_instances();

    /**
     * Deliver a named signal, payload, and SignalMessage metadata to a Worker.
     */
    void deliver_signal_to_worker(int worker_id,
                                  const std::string& signal_name,
                                  const nlohmann::json& data,
                                  const nlohmann::json& metadata);

private:
    PythonProcessPool() = default;
    ~PythonProcessPool();

    /**
     * @brief get a free worker ( block until there are available worker)
     */
    PythonWorkerProcess* acquire_worker();

    /**
     * Acquire an idle Worker, preferring one with the primitive already initialized.
     *
     * Successful execution or preload records affinity. Return nullptr when no Worker
     * can be acquired.
     */
    PythonWorkerProcess* acquire_worker(const std::string& primitive_id);

    /**
     * Acquire within one named environment, including affinity and liveness checks.
     *
     * Unknown or unavailable environments fail explicitly. An empty name selects the
     * default pool. Workers from other environments cannot satisfy this request.
     */
    PythonWorkerProcess* acquire_worker(const std::string& primitive_id,
                                        const std::string& environment,
                                        const std::function<bool()>& cancelled = {}, int keep_idle_workers = 0);

    /**
     * @brief releases worker back to the empty queue of its environmental drums.
     */
    void release_worker(PythonWorkerProcess* worker);

    /**
     * @brief sends jobs to worker
     */
    bool send_task(PythonWorkerProcess* worker, const PythonTaskRequest& req);

    /**
     * @brief receives results from worker
     */
    PythonTaskResult receive_result(PythonWorkerProcess* worker, const std::function<bool()>& cancelled = {},
                                    const std::function<bool()>& hard_stop = {});

    /**
     * @brief tag worker Death (pipe Call ) when reading and writing fail
     */
    void mark_worker_dead(PythonWorkerProcess* worker);

    /**
     * Count live Workers while the caller holds pool_mutex_.
     *
     * Internal wait predicates and release paths use this helper to avoid recursively
     * locking the nonrecursive mutex through the public accessor.
     */
    int alive_worker_count_locked() const;

    /**
     * Count live Workers in one environment while holding pool_mutex_.
     *
     * An acquisition waiter must wake when its own environment has no live Workers,
     * even if Workers in other environments remain alive.
     */
    int alive_worker_count_in_env_locked(const std::string& environment) const;

    /**
     * @brief takes a usable worker_id from free_worker_ids_ (the caller must already have a pool_mutex_)
     * @return worker_id; pool returns -1 (not supposed to happen — alive+pending<max was sentenced before the build-up)
     */
    int allocate_worker_id_locked();

    /** @brief returns a worker_id to free_worker_ids_ (the caller must have pool_mutex_) */
    void free_worker_id_locked(int id);
    /// Free worker pre-detection (WNOHANG recovery); quit returning to false. You must hold pool_mutex_.
    bool probe_alive_locked(PythonWorkerProcess* worker);
    /// Moves the dead worker: clear the cancel slot, return the id, removes the relative, removes it from the workers_. Must hold the pol_mutex_.
    void discard_dead_worker_locked(PythonWorkerProcess* worker, const char* why);
    /// For the maintenance of the thread main cycle, seemaintain_thread_.
    void maintain_loop();
    bool can_spawn_worker_locked(const std::string& environment) const;

    /**
     * Grow an environment by one Worker while respecting pool limits.
     *
     * The caller holds pool_mutex_ and checks idle and alive+pending counts first.
     * Prepare identifiers under the lock, unlock before fork, then relock to register
     * the process and notify waiters. Forking while holding the mutex would leave it
     * locked in the child. Return whether growth succeeded.
     */
    bool try_spawn_worker_unlocked(std::unique_lock<std::mutex>& lock,
                                   const std::string& environment);

private:
    std::vector<int> worker_cpu_cores_;
    std::string script_dir_;
    std::string zenoh_config_json_;
    std::vector<std::unique_ptr<PythonWorkerProcess>> workers_;

    // Name the environment running time parameters. Key = environment name ("" = default). Init is configured.
    // start corresponds to worker_bin/venv/home according to the environment to which worker belongs.
    // The environment is also registered (0 worker drums) for acquire to clearly report errors rather than demoralize silently.
    struct EnvRuntime {
        std::string python_worker_bin;
        std::string venv_site;
        std::string python_home;
        std::string script_dir;  // Catalogue of primitives of the environment; global script_dir_ for empty =
    };
    std::map<std::string, EnvRuntime> env_runtimes_;

    // ---- Run-time Dynamic Expansion ----
    // Acquire is free and free + pending < maximum fork, as required.
    // The upper limit in fixed pool mode = baseline (non-extension). Key = environment name ("" = default).
    std::map<std::string, int> env_max_;
    int total_max_size_ = 0;
    int idle_timeout_ms_ = 60000;
    // The baseline number of worker per drum (number of fork at start-up) is maintained. Maintenance threads bring back dead worker to this number.
    // The dynamically expanded worker is dead and dead (as needed). It's protected by pool_mutex_.
    std::map<std::string, int> env_baseline_;
    // Pool maintenance thread: Free worker, dead man, fork-up to baseline per second. Butdown first works it stops worker.
    std::thread maintain_thread_;
    std::mutex maintain_mu_;
    std::condition_variable maintain_cv_;
    // Each barrel is in the worker number of fork (triggered, not yet in the pool) to prevent the co-production of acquire excess fork.
    // Protected by pool_mutex_, in the same space as idle_by_env_.
    std::map<std::string, int> pending_spawn_;
    // Available for worker_id pool (= cancel table slot bottom). init presses into [0, total_max), initial
    // fork takes pre-baseline and leaves the rest for expansion; worker returns its id. It is protected by pool_mutex_.
    std::queue<int> free_worker_ids_;

    // Cross-process cancels the marker, which must be distributed before fork
    WorkerCancelTable cancel_table_;

    // Tape map in primitive to Worker (achievement of case pool reuse)
    // key: primitive_id, value: set of worker_ids
    // When a Worker first executes an primitive, records the binding relationship.
    // Subsequent primitive priority assigned to idle Worker that was successfully loaded by /; initialization configuration verified by the instance pool
    std::map<std::string, std::set<int>> primitive_to_workers_;

    // mutable: an alive_worker_count() is the method of const but needs to be locked through the workers_
    std::shared_mutex lifecycle_mutex_;
    mutable std::mutex pool_mutex_;
    std::condition_variable idle_cv_;
    // Free worker by name environment subbarrel. key = environment name (""= default barrel).
    // acquire only picks the drums in which the environment is declared in the primitive, and release returns the drums in worker's own environment.
    // workers_ flats remain the same, and cross-corporate operations (cancel/signal/clear/shutdown) are still going through it.
    std::map<std::string, std::queue<PythonWorkerProcess*>> idle_by_env_;

    std::atomic<bool> initialized_{false};
    std::atomic<bool> shutdown_flag_{false};

    std::atomic<int> cancel_kill_timeout_ms_{5000};
};

} // namespace r2r::core
