#pragma once

#include <r2r/core/primitives.hpp>
#include <r2r/scheduling/replica_runtime.hpp>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <deque>
#include <mutex>
#include <optional>
#include <set>

namespace r2r::collab {
// Shared by validation and execution. These nodes execute in the scheduler, not
// in a Python process. User code remains an ordinary resident primitive.
bool is_task_control(const std::string& action);
// One three-valued evaluator is used by state gates and event dependencies.
int task_truth(const nlohmann::json& rule, const std::function<int(const std::string&)>& value);
nlohmann::json expand_dynamic_task(const nlohmann::json& plan);
nlohmann::json normalize_task_bindings(nlohmann::json value);
nlohmann::json bind_task_value(const nlohmann::json& value, const nlohmann::json& roots);
std::set<std::string> task_result_dependencies(const nlohmann::json& params);
std::string selected_task_branch(const nlohmann::json& contract, const nlohmann::json& result);
nlohmann::json task_service_owner(const std::string& id, const nlohmann::json& binding);
nlohmann::json expand_task_control(const nlohmann::json& plan);
void prepare_replica_services(nlohmann::json&,const std::function<nlohmann::json(const std::string&)>&);
void validate_task_services(const nlohmann::json& expanded,
    const std::function<nlohmann::json(const std::string&)>& lookup);
std::string task_signal_key(const std::string& session, const std::string& ref);

class TaskControl {
public:
    using Json = nlohmann::json;
    using Publish = std::function<void(const std::string&, const Json&)>;
    using Notify = std::function<void(const std::string&)>;
    using Observation = std::function<void(const std::string&, const std::string&, const Json&)>;
    using Interrupt = std::function<void(const std::string&, const std::vector<std::string>&)>;
    // A late terminal updates device ownership only; it never resumes a Task.
    using DeviceTerminal = std::function<void(const std::string&, const std::string&, const Json&, const Json&)>;
    TaskControl(Publish publish, Notify notify, Observation observation = {}, Interrupt interrupt = {},
                DeviceTerminal device_terminal = {});
    using Composite = std::function<r2r::core::ExecutionResult(const std::string&,const std::string&,const Json&,const std::shared_ptr<std::atomic<bool>>&)>;
    void set_composite_executor(Composite executor) { composite_=std::move(executor); }
    // Execution admission and completion are scheduler-owned, never wire facts.
    void register_execution(const std::string&, const std::string&, const std::shared_ptr<std::atomic<bool>>&);
    void composition_stop(const std::string&,const std::string&,bool);
    bool begin_execution(const std::string&, const std::string&);
    bool complete_execution(const std::string&, const std::string&, const Json&, bool killed = false, bool not_started = false, bool succeeded = true);
    void publish_execution(const std::string&, const std::string&);
    void interrupt_executions(const std::string&, const std::vector<std::string>&);
    Json execution_state(const std::string&, const std::string&);
    bool scope_cancelled(const std::string&, const std::string&);
    Json service_availability(const std::string&, const std::set<std::string>&);
    bool service_pending(const std::string&,const std::string&);
    // Transfer an unresolved service call to late receipt handling. A returned
    // terminal is consumed by the scheduler's ordinary device settlement path.
    Json finish_device_service(const std::string&, const std::string&);
    bool query_device_service(const std::string&, const std::string&);
    static bool confirmed_stop(const Json&, const std::string& activation_id);
    void register_step(const std::string& session, const std::string& step, const Json& params);
    void signal(const std::string& session, const std::string& step,
                const std::string& name, const Json& data, const std::string& event_id = "");
    Json bind(const std::string& session, const std::string& step, const Json& params,
              const Json& committed_results = Json::object());
    void record_result(const std::string& session, const std::string& step, const Json& result);
    std::optional<Json> step_result(const std::string& session, const std::string& step);
    void service_event(const Json& event);
    r2r::scheduling::ReplicaRuntime& replicas() { return replicas_; }
    void close_session(const std::string& session);
    void shutdown();
    r2r::core::ExecutionResult run(const std::string& action, const std::string& session,
        const std::string& step, const Json& params, const std::shared_ptr<std::atomic<bool>>& cancelled);
    void emit(const std::string& session, const std::string& step,
              const std::string& name, const Json& data);
private:
    r2r::scheduling::ReplicaRuntime replicas_;
    r2r::core::ExecutionResult call_single(const std::string&,const std::string&,const Json&,const std::shared_ptr<std::atomic<bool>>&);
    using Clock = std::chrono::steady_clock;
    struct Fact { Json data; Clock::time_point time; uint64_t sequence; };
    struct Service {
        Json ready;
        Clock::time_point seen;
        bool busy = false;
        std::deque<std::string> waiting;
        std::string request;
        Json result;
        Clock::time_point result_seen;
    };
    struct Session {
        struct Execution {
            std::shared_ptr<std::atomic<bool>> cancelled;
            bool started = false, terminal = false, published = false;
            bool interrupted = false, confirmed = false, effect_started = true, failed = false;
            bool composition_confirmed = false;
            Clock::time_point published_at;
        };
        struct Scope {
            std::string when;
            std::vector<std::string> members;
            int timeout_ms = 5000;
            bool armed = false, interrupted = false, closed = false;
            Clock::time_point deadline;
        };
        std::map<std::string, Execution> executions;
        std::map<std::string, Scope> scopes;
        bool closed = false;
        uint64_t sequence = 0;
        std::map<std::string, Json> steps;
        std::map<std::string, Json> results;
        std::set<std::string> invoked;
        std::map<std::string, Fact> facts;
        struct Change { std::vector<std::string> refs; Fact fact; };
        std::deque<Change> history;
        std::set<std::string> seen_events;
        std::deque<std::string> seen_order;
        std::map<std::string, Service> services;
    };
    r2r::core::ExecutionResult call(const std::string&, const std::string&, const Json&,
                                  const std::shared_ptr<std::atomic<bool>>&);
    r2r::core::ExecutionResult gate(const std::string&, const std::string&, const Json&,
                                  const std::shared_ptr<std::atomic<bool>>&);
    r2r::core::ExecutionResult watch(const std::string&, const std::string&, const Json&,
                                   const std::shared_ptr<std::atomic<bool>>&);
    r2r::core::ExecutionResult scope_exit(const std::string&, const std::string&, const Json&,
                                        const std::shared_ptr<std::atomic<bool>>&);
    struct DeviceRequest {
        std::string owner, instance;
        Json grants, terminal;
        bool detached = false, processing = false;
    };
    // Independent of Session lifetime, bounded to 256 unresolved requests.
    std::map<std::pair<std::string, std::string>, DeviceRequest> device_requests_;
    Composite composite_;
    DeviceTerminal device_terminal_;
    Publish publish_;
    Notify notify_;
    Observation observation_;
    Interrupt interrupt_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::string, std::shared_ptr<Session>> sessions_;
};
} // namespace r2r::collab
