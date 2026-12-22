#pragma once
/**
 * @file job_manager.hpp
 * @brief process management (Job layer): up-to-date self-start, permanent guardian, timed / cycle trigger.
 *
 * Every trigger hooks.submit submits a regular session, TaskJournal passes on_session_end
 * Callback session terminal.
 *
 * Thread model: all states protected by mu_; hooks (submit / cancel), which may be time-consuming or synchronized
 * on_session_end is always performed outside the lock. on_session_end changes its status and does not submit tasks.
 * The action to be submitted is left to the next tick. tick() by the internal thread press the real clock
 * Drive, test can inject the clock directly to call.
 */

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace r2r::core {

/// 5 field cron (hours and months) supports *, numbers, a-b, lists, / steps; Week 0 and 7 are Sundays.
/// The time zone only supports local and UTC.
class CronExpr {
public:
    static bool parse(const std::string& expr, bool utc, CronExpr& out, std::string* err);
    /// Strictly later than the next trigger time for after_s (epoch seconds); return -1 could not be found.
    int64_t next_after(int64_t after_s) const;

private:
    std::vector<bool> min_, hour_, dom_, mon_, dow_;
    bool dom_star_ = true, dow_star_ = true, utc_ = false;
};

struct JobSpec {
    std::string id;
    std::string task;
    std::string trigger;           // boot | cron | interval | manual
    std::string cron_expr;
    std::string tz;                // "" / "local" / "UTC"
    int64_t every_s = 0;
    int64_t jitter_s = 0;
    std::string scope = "node";    // node | cluster
    bool enabled = true;
    std::vector<std::string> after;
    double ready_delay_s = 2.0;    // The session is considered ready after this long period of time.
    std::string restart_on = "never";  // never | failure | always
    int64_t backoff_init_ms = 1000;
    int64_t backoff_max_ms = 30000;
    int restart_max = 10;
    int64_t restart_window_s = 600;
    double stop_grace_s = 5;
    std::string overlap = "skip";  // skip | queue | replace
    std::string catchup = "none";  // none | once
    double timeout_s = 0;          // 0 = is open-ended
    nlohmann::json args = nlohmann::json::object();
};

struct JobHooks {
    /// Commit task; *sid writing session id (which may have been written when failed), *err writing cause of failure.
    std::function<bool(const std::string& task, const nlohmann::json& args,
                       std::string* sid, std::string* err)> submit;
    /// Collaboration cancels a session (achievement of synchronized return to on_session_end).
    std::function<void(const std::string& sid)> cancel;
    /// Whether the task is included in the task registry; empty = does not verify.
    std::function<bool(const std::string& task)> has_task;
    /// Do you still have a Worker step to perform the session? The session "Final" is synchronised at the time of cancellation.
    /// Still closes collaboratively; the reverse sequence stops until it really exits. Empty = only words end.
    std::function<bool(const std::string& sid)> session_running;
    /// Whether or not this node is CA (scope:cluster 's Job) only triggered by CA timing; empty = considered true.
    std::function<bool()> is_ca;
    /// Job event (fired / started / ready / ended / skipped / queued / restarting / crashloop ...).
    std::function<void(const nlohmann::json& event)> on_event;
};

struct JobClock {
    int64_t wall_s = 0;     // Wall clock (epoch seconds), cron
    int64_t steady_ms = 0;  // Single-modular clock (ms), interval / retreat from / timeout
};

class JobManager {
public:
    explicit JobManager(JobHooks hooks);
    ~JobManager();

    static JobClock real_clock();
    /// Project configuration jobs.config_path (relative configuration directory), default < configuration directory>/jobs.yaml.
    static std::string jobs_path_for(const std::string& node_config_path);
    /// Parsing jobs.yaml. The file does not exist = does not have Job (not an error). Parsing error written to errors.
    static std::vector<JobSpec> parse_yaml(const std::string& path, std::vector<std::string>& errors);

    /// Loads a set of Job (replaces old, old Job are still running sessions cancelled). state_path empty = do not last.
    /// Returns error check; the wrong Job was discarded and the rest entered as usual.
    std::vector<std::string> load(std::vector<JobSpec> specs, const std::string& state_path,
                                  const JobClock& now);
    void set_event_handler(std::function<void(const nlohmann::json&)> fn);

    void start_thread();
    /// Stop the clock, cancel the Job session (maximum stop_grace_s each) that is still in operation in the reverse scaling order of after.
    void shutdown();

    /// Project prior to reloading: Pause schedule (no trigger, no restart) and cancel the Job session in reverse scale and wait until it is over.
    /// After that load() resumes scheduling. Returns the number of Job sessions that remain open.
    int quiesce();
    /// Whether a session is initiated by Job (which is still running).
    bool owns_session(const std::string& sid) const;
    /// Job id to initiate the session; not Job to return empty.
    std::string job_for_session(const std::string& sid) const;

    void tick(const JobClock& now);
    void on_session_end(const std::string& sid, const std::string& status, const std::string& detail);

    /// RPC：job_list / job_status / job_run / job_stop / job_enable / job_disable / job_reset / job_history
    nlohmann::json handle(const std::string& cmd, const nlohmann::json& params, bool& ok, std::string& msg);

private:
    struct Job;
    struct Action {
        enum Kind { Submit, Cancel } kind;
        std::string job_id, run_id, task, sid;
        nlohmann::json args;
    };

    Job* find_locked(const std::string& id);
    static bool is_active(const Job& j);
    bool deps_ready_locked(Job& j);
    void compute_locked(const JobClock& now, std::vector<Action>& acts);
    void check_running_locked(Job& j, const JobClock& now, std::vector<Action>& acts);
    void request_fire_locked(Job& j, const JobClock& now, const std::string& reason,
                             const nlohmann::json& args, std::vector<Action>& acts,
                             const std::string& run_id = "");
    void fire_locked(Job& j, const JobClock& now, const std::string& reason,
                     const nlohmann::json& args, std::vector<Action>& acts,
                     const std::string& run_id = "");
    void finish_run_locked(Job& j, const std::string& status, const std::string& detail);
    void stop_locked(Job& j, std::vector<Action>& acts);
    void run_actions(std::vector<Action>& acts);
    void emit_locked(const Job& j, const std::string& event, nlohmann::json extra = nlohmann::json::object());
    void flush_events();
    void persist_locked();
    void wake();
    int stop_all_reverse(const char* why);
    std::string make_run_id_locked(const Job& j);
    int64_t jitter_ms_locked(const Job& j);
    nlohmann::json job_json_locked(const Job& j) const;

    JobHooks hooks_;
    mutable std::mutex mu_;
    std::condition_variable end_cv_;  // End of session notification (shutdown waiting) with mu_
    std::vector<Job> jobs_;           // Retrieve (after depends on the front)
    std::vector<std::string> load_errors_;
    std::string state_path_;
    int submitting_count_ = 0;
    // The session (execute_task start failure will synchronize SESSION_FAILED): Sid Zi (state, details)
    std::map<std::string, std::pair<std::string, std::string>> early_ends_;
    std::vector<nlohmann::json> pending_events_;
    JobClock last_now_{}, prev_clock_{};
    bool have_prev_ = false;
    bool jump_ = false;               // This time, tick detected a clock jump on the wall.
    bool shutting_down_ = false;
    bool paused_ = false;            // After quiesce, before the next load
    bool shut_ = false;
    uint64_t run_counter_ = 0;
    uint64_t rng_state_ = 0x9E3779B97F4A7C15ULL;

    std::thread thread_;
    std::mutex cv_mu_;
    std::condition_variable cv_;
    std::atomic<bool> stop_thread_{false};
    std::atomic<bool> wake_{false};
};

}  // namespace r2r::core
