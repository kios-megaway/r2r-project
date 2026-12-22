#include "r2r/core/runtime_resources.hpp"
#include "r2r/collab/task_arbitration.hpp"
#include "r2r/collab/task_data.hpp"
#include "r2r/collab/task_goal.hpp"
#include "r2r/collab/flow_asset.hpp"
#include "r2r/collab/operation_observation.hpp"
#include "r2r/collab/foreach_plan.hpp"
#include "r2r/collab/milestone_plan.hpp"
#include "r2r/collab/plan_validator.hpp"
/**
 * @file task_scheduler.cpp
 * @brief R2R Core Task Scheduler Achieved
 * :: Core functions:
 * The 1. task compiles (Compile DAG): converts the abstract JSON task plan into a distributed execution module (DistributedTaskUnit).
 * 2. task distribution (Dispatch): distributes compiled implementation modules to selected implementation nodes (including local ones).
 * The 3. task carries out (Execution): local execution of specific (Primitive).
 * 4. relies on the management of : to process the dependencies between tasks based on signals and logical expressions.
 * 5. failure restores the state of the : surveillance node and triggers the rebidding and migration of the task when the node fails.
 * The 6. status monitors :, through WebSocket's return, to report on the progress of the task.
 */

#include "r2r/collab/task_scheduler.hpp"
#include "r2r/collab/task_control.hpp"
#include "r2r/collab/task_composition.hpp"
#include "r2r/collab/device_authority.hpp"
#include "r2r/collab/task_config_enhancer.hpp"
#include "r2r/core/primitive_catalog.hpp"
#include "r2r/core/msg_types.hpp"
#include "r2r/core/primitive_factory.hpp"
#include "r2r/core/bounded_executor.hpp"
#include "r2r/core/python_process_pool.hpp"
#include "r2r/core/scheduling_contract.hpp"
#include "r2r/core/cpu_affinity_policy.hpp"
#include "r2r/core/rpc_execution.hpp"
#include "r2r/core/signal_compiler.hpp"
#include "r2r/transport/transport_manager.hpp"
#include "r2r/transport/stream_sha256.hpp"
#include "r2r/core/thread_pool.hpp"
#include "r2r/core/time_manager.hpp"
#include "r2r.pb.h"
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>
#include <sstream>
#include <random>
#include <algorithm>
#include <set>
#include <filesystem>

namespace r2r::collab {

using namespace r2r::core;

namespace {
constexpr size_t max_task_result_bytes = 64 * 1024;
constexpr auto distributed_results_key = "__result_binding_v1";
constexpr auto coordinated_graph_key = "__coordinated_graph_v2";
constexpr size_t max_terminal_receipts = 8192;


ExecutionResult task_rpc(r2r::transport::TransportManager& transport, const std::string& local,
                         const std::string& target, const nlohmann::json& request,
                         const std::function<bool()>& still_needed = {}) {
    const auto payload = request.dump();
    for (int attempt = 0; ; ++attempt) {
        if (still_needed && !still_needed()) return ExecutionResult::error("Task RPC no longer needed");
        auto reply = transport.call_remote_primitive(target, "__task_result_v1__", payload, local);
        if (reply.success || attempt == 2 || !reply.data.is_object() || !reply.data.contains("rpc_status"))
            return reply;
        std::this_thread::sleep_for(std::chrono::milliseconds(50 * (attempt + 1)));
    }
}

std::string dispatch_error_detail(const std::string& node, const r2r::proto::DistributedTaskUnit& unit) {
    auto detail = "节点 " + node + " 拒绝了计划派发";
    const auto params = nlohmann::json::parse(unit.params_json());
    if (params.value(coordinated_graph_key, false)) detail += "；请检查该节点是否支持跨节点任务图协议 v2";
    else if (params.value(distributed_results_key, false)) detail += "；请检查该节点是否支持跨节点结果引用协议 v1";
    return detail;
}
}

void exclude_cancelled_outputs(ActiveSession&,const r2r::proto::DistributedTaskUnit&);

nlohmann::json TaskScheduler::flow_step_state(const std::string& sid,const std::string& step) {
    bool flow=false,known=false;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);
        if(session!=active_sessions_.end()) {
            auto found=session->second.steps.find(step);
            if(found!=session->second.steps.end()) {
                known=true;const auto params=nlohmann::json::parse(found->second.last_unit.params_json(),nullptr,false);
                flow=params.is_object() && params.contains("__flow_interface");
            }
        }
    }
    // Live primitive polling retains its constant-time owner path.
    if(known && !flow)return nullptr;
    if(!known)for(const auto& event:journal_.state_events(sid)) {
        if(event.step_id==step && event.status.rfind("ACTIVITY_",0)==0 && event.result.is_object())flow=true;
        if((event.status=="COMPILATION_COMPLETED" || event.status=="FLOW_COMPILED") && event.result.is_array())
            for(const auto& item:event.result)if(item.value("step_id",std::string())==step && item.contains("__flow_interface"))flow=true;
    }
    if(flow)for(const auto& row:step_inventory(sid))if(row.value("step_id",std::string())==step)return row;
    return nullptr;
}

nlohmann::json TaskScheduler::step_inventory(const std::string& sid) {
    using Json=nlohmann::json;
    std::map<std::string,Json> rows;
    const auto summary=journal_.get_session(sid);
    const bool active=summary && summary->status=="RUNNING";
    auto metadata=[&](Json& row,const Json& params) {
        row["kind"]=params.contains("__flow_interface")?params["__flow_interface"].value("kind",std::string("group")):std::string("primitive");
        if(params.contains("__flow_interface"))row["interface"]=params["__flow_interface"];
        for(const auto* key:{"__flow_members","__parent_step_id","__flow_hidden"})if(params.contains(key))row[key]=params[key];
        if(params.contains("service"))row["service_id"]=params["service"];
    };
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);
        if(session!=active_sessions_.end())for(const auto& [id,info]:session->second.steps) {
            auto& row=rows[id];
            row={{"step_id",id},{"action",info.last_unit.primitive_name()},
                 {"node_uid",info.current_node_uid},{"background",info.is_background},{"state",active?"PENDING":"UNKNOWN"}};
            auto params=Json::parse(info.last_unit.params_json(),nullptr,false);
            if(params.is_object())metadata(row,params);
        }
    }
    static const std::set<std::string> states={"PENDING","RUNNING","COMPLETED","FAILED","CANCELLED","TIMEOUT","RETRYING","SKIPPED"};
    for(const auto& event:journal_.state_events(sid)) {
        if((event.status=="COMPILATION_COMPLETED" || event.status=="FLOW_COMPILED") && event.result.is_array())for(const auto& item:event.result) {
            const auto id=item.value("step_id",std::string());if(id.empty())continue;
            auto& row=rows[id];if(row.is_null())row={{"step_id",id},{"action",item.value("action",std::string())},{"node_uid",item.value("assigned_node",std::string())},{"state","PENDING"}};
            metadata(row,item);
        }
        if(!event.step_id.empty() && states.count(event.status)) {
            auto& row=rows[event.step_id];
            if(row.is_null())row={{"step_id",event.step_id},{"action",event.action},{"node_uid",event.node_uid}};
            row["state"]=event.status;row["updated_at_us"]=event.timestamp_us;
            if(!event.error_detail.empty())row["error_detail"]=event.error_detail;
        }
        if(event.status.rfind("ACTIVITY_",0)==0 && event.result.is_object()) {
            const auto item=event.result.value("activity",event.result);
            if(!item.contains("instance_id") || !item.contains("interface"))continue;
            const auto id=item.at("instance_id").get<std::string>();auto& row=rows[id];
            if(row.is_null())row={{"step_id",id},{"action","R2R.Control.Activity"},{"node_uid",event.node_uid}};
            row["kind"]="activity";row["state"]=item.value("status",std::string("UNKNOWN"));row["interface"]=item["interface"];
            if(event.result.contains("detail"))row["error_detail"]=event.result["detail"];
            row["definition_id"]=item.value("definition_id",std::string());row["parent_step_id"]=item.value("parent_step_id",std::string());row["updated_at_us"]=event.timestamp_us;
        }
    }
    // Containment is metadata; it never adds execution dependencies.
    for(auto& [id,row]:rows) {
        row["parent_step_id"]=row.value("__parent_step_id",row.value("parent_step_id",std::string()));
        row["children"]=Json::array();
    }
    for(const auto& [id,row]:rows)if(row.contains("__flow_members"))for(const auto& child:row["__flow_members"]) {
        auto it=rows.find(child.get<std::string>());if(it!=rows.end())it->second["parent_step_id"]=id;
    }
    for(const auto& [id,row]:rows) {
        const auto parent=row.value("parent_step_id",std::string());
        if(rows.count(parent))rows[parent]["children"].push_back(id);
    }
    std::set<std::string> visiting,done;
    std::function<void(const std::string&)> aggregate=[&](const std::string& id) {
        if(done.count(id) || !visiting.insert(id).second)return;
        auto& row=rows.at(id);bool failed=false,running=false,cancelled=false;
        for(const auto& child:row["children"]) {
            auto key=child.get<std::string>();aggregate(key);auto state=rows.at(key).value("state",std::string("UNKNOWN"));
            failed|=state=="FAILED" || state=="TIMEOUT";running|=state=="RUNNING" || state=="RETRYING";cancelled|=state=="CANCELLED";
        }
        const auto kind=row.value("kind",std::string("primitive"));
        if(kind=="group" && row["children"].size()==1) {
            const auto& child=rows.at(row["children"][0].get<std::string>());
            if(child.value("kind",std::string())=="activity")row["state"]=child["state"];
        }
        if(kind=="group" && row.value("state",std::string())!="COMPLETED" && row.value("state",std::string())!="SKIPPED") {
            if(failed) {
                row["state"]="FAILED";
                if(!row.contains("error_detail"))for(const auto& child:row["children"]) {
                    const auto& entry=rows.at(child.get<std::string>());
                    if(entry.contains("error_detail")) {row["error_detail"]=entry["error_detail"];break;}
                }
            } else if(!active && summary && summary->status=="CANCELLED")row["state"]="CANCELLED";
            else if(cancelled)row["state"]="CANCELLED";
            else if(running && active)row["state"]="RUNNING";
        }
        row["kind"]=kind;
        if(kind=="primitive" && catalog_) {
            auto action=row.value("action",std::string());
            const auto service=row.value("service_id",std::string());
            if(rows.count(service))action=rows.at(service).value("action",action);
            auto spec=catalog_->describe(action);
            if(spec) {const auto value=spec->to_json();row["interface"]={{"request_schema",value.value("request_schema",Json())},{"result_channels",value.value("result_channels",Json())}};}
        }
        row["capabilities"]={{"query",true},{"children",kind!="primitive"}};
        // Instance mutation capabilities are authoritative only in live step_get.
        if(kind!="primitive" || !active)row["capabilities"].update(Json{{"configure",false},{"restart",false},{"bind_resource",false}});
        row["status_source"]="journal";
        row.erase("__flow_members");row.erase("__parent_step_id");
        visiting.erase(id);done.insert(id);
    };
    for(const auto& [id,row]:rows)aggregate(id);
    Json result=Json::array();
    for(auto& [id,row]:rows)if(!row.value("__flow_hidden",false)) {
        Json children=Json::array();for(const auto& child:row["children"])if(!rows.at(child.get<std::string>()).value("__flow_hidden",false))children.push_back(child);
        auto entry=row;entry["children"]=children;entry.erase("__flow_hidden");result.push_back(std::move(entry));
    }
    return result;
}


// =============================================================================
// [ Part I ] support tool function
// =============================================================================

/**
 * @brief Generates simple UUID (32-bit hexadecimal string with separator )
 * is used to generate the only identifier for each task step, signal.
 */
static std::string generate_uuid() {
    thread_local std::mt19937 gen(std::random_device{}());
    std::uniform_int_distribution<> dis(0, 15);
    std::stringstream ss;
    for (int i = 0; i < 32; ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) ss << "-";
        ss << std::hex << dis(gen);
    }
    return ss.str();
}

/**
 * @brief prints log banners in format to highlight important phases of the task (e.g. start, end).
 */
static void log_banner(const std::string& msg, char border_char = '=', bool is_error = false) {
    std::string border(70, border_char);
    if (is_error) spdlog::error("\n{}\n  {}\n{}", border, msg, border);
    else spdlog::info("\n{}\n  {}\n{}", border, msg, border);
}

/**
 * @brief [ core algorithm ] Retrogressive value logic depends on tree
 * * Resolved like JSON's logical expression.
 * @param expr logical expression JSON
 * @param satisfied currently meets the currently satisfied signal set.
 * @return true if the logical expression is established
 */
static bool evaluate_logic(const nlohmann::json& expr, const std::set<std::string>& satisfied,
                           const std::set<std::string>& impossible) {
    return task_truth(expr,[&](const auto& ref) {
        return satisfied.count(ref)?1:impossible.count(ref)?0:-1;
    })==1;
}

/**
 * @brief [ Auxiliary algorithm ] extracts all the associated signals from the logical expression tree ID
 * To determine which signals need to be monitored at the start of the task.
 */
static void extract_signals(const nlohmann::json& expr, std::set<std::string>& out) {
    if (expr.is_string()) {
        out.insert(expr.get<std::string>());
    } else if (expr.is_object()) {
        for (auto& [key, val] : expr.items()) {
            if (key == "and" || key == "or") {
                for (const auto& child : val) extract_signals(child, out);
            } else if (key == "not") {
                extract_signals(val, out);
            }
        }
    } else if (expr.is_array()) {
        for (const auto& item : expr) extract_signals(item, out);
    }
}

// Whether an event dependency can still become satisfied after branch selection.
// Unknown future events remain possible; an explicitly unselected branch does not.
static bool dependency_possible(const nlohmann::json& expr, const std::set<std::string>& impossible) {
    if (expr.is_string()) return !impossible.count(expr.get<std::string>());
    if (expr.is_boolean()) return expr.get<bool>();
    if (expr.is_object()) {
        if (expr.contains("and")) {
            for (const auto& child : expr["and"]) if (!dependency_possible(child, impossible)) return false;
        } else if (expr.contains("or")) {
            for (const auto& child : expr["or"]) if (dependency_possible(child, impossible)) return true;
            return false;
        }
    }
    return true;
}

void exclude_cancelled_outputs(ActiveSession& session, const r2r::proto::DistributedTaskUnit& unit);

// =============================================================================
// [Part II] Task Scheduler Life Cycle Management
// =============================================================================

TaskScheduler::TaskScheduler(r2r::core::R2RContext& context,
                             CollaborationManager& collab_manager,
                             std::shared_ptr<r2r::transport::TransportManager> transport,
                             std::shared_ptr<TaskRegistry> registry)
    : context_(context), collab_manager_(collab_manager), transport_(transport), registry_(registry) {
    execution_incarnation_ = generate_uuid();

    // Initialization of StreamManager
    stream_manager_ = std::make_unique<r2r::core::StreamManager>();
    spdlog::info("[TaskScheduler] StreamManager initialized");

    // Set up TransportManager for SignalRouter
    if (context_.signal_router() && transport_) {
        context_.signal_router()->set_transport_manager(transport_);
        spdlog::info("[TaskScheduler] SignalRouter linked with TransportManager");
    }

    // Registered signal echo so that the transport signal triggers the handle_signal.
    if (transport_) {
        transport_->set_signal_handler(
            [this](const std::string& uuid, bool success, const std::string& src) {
                this->handle_signal(uuid, success, src);
            }
        );
        spdlog::info("[TaskScheduler] Signal handler registered");
    }

    if (transport_) transport_->set_session_start_handler(
        [this](const std::string& sid, const std::string& coordinator) {
            return start_registered_session(sid, coordinator);
        });

    if (transport_) transport_->set_resource_snapshot_handler([this](const nlohmann::json& filters) {
        auto local_filters = filters; local_filters.erase("node_uid"); return resource_snapshot(local_filters);
    });
    if (transport_) transport_->set_task_result_handler(
        [this](const nlohmann::json& request, const std::string& caller) {
            return handle_task_result(request, caller);
        });

    if (transport_) {
        task_control_ = std::make_shared<TaskControl>(
            [transport = transport_](const std::string& topic, const nlohmann::json& data) {
                transport->publish_task_control(topic, data);
            }, [this](const std::string& key) { handle_signal(key, true, context_.manifest().uuid); },
            [this](const std::string& sid,const std::string& step,const nlohmann::json& state) {
                TaskEvent event;event.session_id=sid;event.step_id=step;
                event.node_uid=context_.manifest().uuid;event.action="R2R.Control.SignalWatch";
                event.status=state.value("debug_service_admission",false)?"SERVICE_ADMITTED":"OBSERVATION";event.result=state;
                event.timestamp_us=context_.time().get_time_us();
                event.execution_binding={{"activation",state.value("activation",nlohmann::json::object())}};
                {
                    std::lock_guard<std::mutex> lock(tasks_mutex_);
                    auto it=active_sessions_.find(sid);
                    if(it==active_sessions_.end())return;
                    event.task_name=it->second.task_name;
                }
                emit_event(event);
            }, [this](const std::string& sid,const std::vector<std::string>& members) {
                interrupt_scope(sid,members);
            }, [this](const std::string& sid,const std::string& step,const nlohmann::json& grants,const nlohmann::json& terminal) {
                if(!device_authority_)throw std::runtime_error("device authority unavailable for late terminal");
                const bool released=device_authority_->settle(sid+"/"+step,grants,
                    terminal.value("data",nlohmann::json::object()));
                TaskEvent event;event.session_id=sid;event.step_id=step;
                event.node_uid=context_.manifest().uuid;event.action="R2R.Control.ServiceCall";
                event.status=released?"DEVICE_RELEASED":"DEVICE_UNKNOWN";
                event.result=device_authority_->action(sid+"/"+step);
                event.result["late_terminal"]=true;
                event.timestamp_us=context_.time().get_time_us();emit_event(event);
            });
        std::weak_ptr<TaskControl> weak = task_control_;
        transport_->subscribe_task_control("r2r/signal/*/*/*", [weak,this](const std::string& topic, std::string_view raw) {
            if (raw.size() > 65536) return;
            try {
                auto control = weak.lock(); if (!control) return;
                const auto begin = std::string("r2r/signal/").size();
                auto a = topic.find('/', begin), b = topic.find('/', a + 1);
                if (a == std::string::npos || b == std::string::npos) return;
                const auto sid = topic.substr(begin, a-begin), step = topic.substr(a+1, b-a-1), name = topic.substr(b+1);
                if (name == "__success__" || name == "__settled__" || name == "__selection__") {
                    std::lock_guard<std::mutex> lock(tasks_mutex_);
                    const auto session = active_sessions_.find(sid);
                    if (session != active_sessions_.end()) {
                        auto info=session->second.steps.find(step);
                        if(session->second.coordinated_graph || (info!=session->second.steps.end() && info->second.dynamic_remote))return;
                    }
                }
                const auto wire = nlohmann::json::parse(raw);
                if (wire.is_object() && wire.value("schema_version", "") == "r2r.signal.v2") {
                    if (wire.value("session_id", "") != sid || wire.value("step_id", "") != step || wire.value("signal_name", "") != name) return;
                    control->signal(sid,step,name,wire.at("data"),wire.at("event_id").get<std::string>());
                    arbitration_signal(sid,step,name,wire.at("data"),wire.at("event_id").get<std::string>());
                } else control->signal(sid,step,name,wire);
            } catch (const std::exception& e) { spdlog::warn("Invalid task signal: {}", e.what()); }
        });
        transport_->subscribe_task_control("r2r/pubsub/operations/*/task_services/events", [this,weak](const std::string&, std::string_view raw) {
            if (raw.size() > 65536) return;
            try {
                const auto event=nlohmann::json::parse(raw);
                if (auto control = weak.lock()) control->service_event(event);
                observe_stream_aggregator(event);
            }
            catch (const std::exception& e) { spdlog::warn("Invalid service receipt: {}", e.what()); }
        });
        transport_->subscribe_task_control("r2r/pubsub/operations/*/task_services/state/events", [weak](const std::string&,std::string_view raw) {
            if(raw.size()>65536)return;
            try {if(auto control=weak.lock())control->replicas().state_event(nlohmann::json::parse(raw));}
            catch(const std::exception& e) {spdlog::warn("Invalid replica state receipt: {}",e.what());}
        });
    }

    if(task_control_)task_control_->replicas().set_lifecycle(
        [this](const auto& sid,const auto& owner,const auto& replica,const auto& policy) { return launch_replica(sid,owner,replica,policy); },
        [this](const auto& sid,const auto& replica) { interrupt_scope(sid,{replica}); },
        [this](const auto& topic,const auto& message) { transport_->publish_task_control(topic,message); });
    if(task_control_)task_control_->set_composite_executor([this](const auto& sid,const auto& step,const auto& p,const auto& flag) { return run_composition(sid,step,p,flag); });

    stop_confirmation_executor_ = std::make_unique<BoundedExecutor>(2, 16);
    // Activate door-dog threads to monitor node survival and trigger recovery
    watchdog_thread_ = std::thread(&TaskScheduler::watchdog_loop, this);
}

TaskScheduler::~TaskScheduler() {
    stream_captures_.shutdown();
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        for(auto& [_,debugger]:debug_sessions_)debugger->close();
        debug_sessions_.clear();debug_capture_inputs_.clear();debug_capture_blobs_.clear();debug_session_count_=0;
    }
    stop_confirmation_executor_->stop();
    arbitration_stopping_=true;
    if (task_control_) task_control_->shutdown();
    for(auto& job:arbitration_jobs_)if(job.valid())job.wait();
    if (task_control_) task_control_->shutdown();
    {
        std::lock_guard<std::mutex> lock(control_jobs_mutex_);
        for (auto& job : control_jobs_) if (job.valid()) job.wait();
    }
    foreach_stopping_=true;
    { std::lock_guard<std::mutex> lock(foreach_mutex_);
      for(auto& job:foreach_jobs_) if(job.valid()) job.wait(); }

    watchdog_running_ = false;
    if (watchdog_thread_.joinable()) watchdog_thread_.join();
    if (transport_) transport_->unsubscribe_control_snapshot("r2r/pubsub/operations/*/task_services/events");
    if(replica_discovery_job_.valid())replica_discovery_job_.wait();
    if (transport_) {
        transport_->set_session_start_handler({});
        transport_->set_resource_snapshot_handler({});
        transport_->set_task_result_handler({});
        transport_->unsubscribe_control_snapshot("r2r/signal/*/*/*");
        transport_->unsubscribe_control_snapshot("r2r/pubsub/operations/*/task_services/events");
        transport_->unsubscribe_control_snapshot("r2r/pubsub/operations/*/task_services/state/events");
    }
}

/**
 * @brief [ internal support ] Force the termination of all locally designated Session tasks
 * Clears the pending queue and the running queue for the task of the session.
 */
bool TaskScheduler::abort_session_internal(const std::string& session_id, bool due_to_failure,
                                            const std::string& detail, ErrorClass failure,
                                            const std::string& missing_executor, const std::string& unresolved_step) {
    if (missing_executor.empty()) close_arbitration_session(session_id);
    // The event must be locked out (emit_event writes + for Zenoh), so save the results.
    bool aborted = false;
    bool replica_reentry = false;
    std::string aborted_task_name;
    std::set<std::string> stop_participants;
    {
    std::lock_guard<std::mutex> lock(tasks_mutex_);

    if (!missing_executor.empty()) {
        const auto session = active_sessions_.find(session_id);
        if (session == active_sessions_.end()) return false;
        const auto& steps = session->second.steps;
        if (std::none_of(steps.begin(), steps.end(), [&](const auto& entry) {
            const auto& info = entry.second;
            return (unresolved_step.empty() || entry.first == unresolved_step) &&
                   info.current_node_uid == missing_executor && !info.result_committed && !info.result_failed &&
                   !info.skipped && (!session->second.coordinated_graph || info.launched);
        })) return false;
    }
    bool found = false;
    if (auto active = active_sessions_.find(session_id); active != active_sessions_.end()) {
        const auto& session = active->second;
        aborted_task_name = session.task_name;
        if (!due_to_failure && session.distributed_results && session.coordinator_uid == context_.manifest().uuid) {
            for (const auto& [id, info] : session.steps) stop_participants.insert(info.current_node_uid);
            stop_participants.insert(session.coordinator_uid);
        }
        // Compute-only stage replicas can be admitted again by their coordinator
        // after a partition. Their attempt identities fence late work; ordinary
        // task sessions retain the terminal tombstone.
        replica_reentry = due_to_failure && failure == ErrorClass::NodeLost &&
            session.coordinator_uid != context_.manifest().uuid && !session.steps.empty() &&
            std::all_of(session.steps.begin(), session.steps.end(), [](const auto& entry) {
                const auto params = nlohmann::json::parse(
                    entry.second.last_unit.params_json(), nullptr, false);
                if (!params.is_object() || !params.value("__replica_stage_only", false)) {
                    return false;
                }

                const auto policy = params.value("__replica_policy", nlohmann::json::object());
                const auto scheduling = policy.value("scheduling", nlohmann::json::object());
                return scheduling.is_object() && scheduling.value("replica_safe", false);
            });
        if(!replica_reentry)remember_closed_session(session_id);
        active_sessions_.erase(active);
        found = true;
    }

    // Clean up waiting queues
    for (auto it = pending_tasks_.begin(); it != pending_tasks_.end(); ) {
        if ((*it)->unit.task_session_id() == session_id) {
            it = pending_tasks_.erase(it);
        } else {
            ++it;
        }
    }

    // Clearing running tasks (by setting up cancel_flag)
    std::vector<std::string> to_remove_running;
    for (auto& [step_uuid, task] : running_tasks_) {
        if (task->unit.task_session_id() == session_id) {
            spdlog::critical("[Abort] Killing RUNNING task: {} [{}]", task->unit.primitive_name(), step_uuid);
            if (task->cancel_flag) task->cancel_flag->store(true);
            to_remove_running.push_back(step_uuid);
        }
    }
    for (const auto& uid : to_remove_running) running_tasks_.erase(uid);

    if (found || !to_remove_running.empty()) {
        if (replica_reentry)
            spdlog::warn("[Scheduler] Replica session {} suspended locally for coordinator re-admission.", session_id);
        else
            spdlog::error("[Scheduler] Session {} has been GLOBALLY ABORTED locally.", session_id);
        aborted = true;
    }
    }  // Release tasks_mutex_

    // cancel_flag is valid only on the side of C++ and cannot reach the Worker process that is being implemented by Python
    // (The conduit is synchronized, Worker does not read the conduit during execution).
    if (r2r::core::PythonProcessPool::instance().is_initialized()) {
        int n = r2r::core::PythonProcessPool::instance().cancel_session(session_id);
        if (n > 0) spdlog::warn("[Abort] 已请求取消 {} 个 Worker 中的步骤", n);
    }

    // Event(s) where the session has been suspended. Separated from "steps canceled": the model has to distinguish
    // "A step has been canceled but the task is still running" and "the whole task has been suspended."
    //
    // The failure must be separated from the apparent cancellation.
    // The "navigation timeout" could not be restored and the "global suspension" was shown in list_sessions as "cancelled".
    // And step-level error_class is clearly a TIMEOUT -- two contradictions.
    // It's two moves to the model: someone who's been canceled stopped it, and failure is a problem for decision-making.
    //
    // Note here that ** does not cover ** first_error_detail (the side of the log is filled out only when it is empty).
    // So the real reason for the step level ( "Timeout"/ "Failed:...") will be preserved.
    // It will not be covered by this general session-level description.
    if (aborted && !replica_reentry) {
        TaskEvent e;
        e.session_id = session_id;
        e.task_name = aborted_task_name;
        e.node_uid = context_.manifest().uuid;
        e.status = due_to_failure ? "SESSION_FAILED" : "SESSION_CANCELLED";
        e.error_class = due_to_failure ? failure : ErrorClass::Cancelled;
        e.error_detail = !detail.empty() ? detail : (due_to_failure
                             ? "会话因步骤失败且无法恢复而中止"
                             : "会话被全局中止（cancel 命令或上游 _ABORT 信号）");
        e.timestamp_us = context_.time().get_time_us();
        if (!stop_participants.empty()) e.result = {{"stop_confirmation", "PENDING"}};
        emit_event(e);
        if (!stop_participants.empty()) confirm_session_stop(e, std::move(stop_participants));

        // Clean Session blob Data
        cleanup_session_blobs(session_id);
    } else if (aborted) {
        spdlog::warn("[Scheduler] Replica session {} suspended after coordinator loss; awaiting re-admission.", session_id);
    }
    return aborted;
}

/**
 * @brief sends out a structured event: + returns + Zenoh
 *
 * Three go-and-share structures. tasks_mutex_ is deliberately not used (see the head file statement):
 * This function writes files and sends Zenoh, and doing it inside the lock will place the movement main path on IO.
 */
void TaskScheduler::emit_event(const TaskEvent& incoming) {
    std::optional<TaskEvent> sanitized;
    const bool debug_payload=incoming.status=="SESSION_CREATED" || incoming.status=="INPUT_RESOLVED" || incoming.status=="TASK_INPUT" || incoming.status=="SERVICE_ADMITTED";
    if(debug_payload) {sanitized=incoming;redact_debug_value(sanitized->result);}
    const auto& e=sanitized?*sanitized:incoming;
    if(e.status=="SESSION_COMPLETED" || e.status=="SESSION_FAILED" || e.status=="SESSION_CANCELLED")close_task_io(e.session_id);
    if (debug_session_count_.load(std::memory_order_relaxed) && (e.status == "SESSION_COMPLETED" || e.status == "SESSION_FAILED" || e.status == "SESSION_CANCELLED")) {
        std::shared_ptr<SessionDebugger> controller;
        { std::lock_guard<std::mutex> lock(tasks_mutex_);
          auto it=debug_sessions_.find(e.session_id);
          if(it!=debug_sessions_.end()) { controller=it->second; debug_sessions_.erase(it); --debug_session_count_; debug_capture_inputs_.erase(e.session_id);debug_capture_blobs_.erase(e.session_id); } }
        if(controller) controller->close();
    }
    if(device_authority_ && e.status.rfind("SESSION_",0)==0 &&
       (e.status=="SESSION_COMPLETED" || e.status=="SESSION_FAILED" || e.status=="SESSION_CANCELLED"))
        device_authority_->abandon_session(e.session_id);
    // Logs and memory snapshots are written first to ensure that incidents are still searchable in the event of anomalous subsequent calls.
    const auto cursor = journal_.append(e);
    arbitration_terminal(e);

    nlohmann::json payload_json = e.to_json();
    payload_json["journal_cursor"] = cursor;
    if(e.execution_binding.is_object() && e.execution_binding.contains("__trace_coordinator") && (e.status=="RUNNING" || e.status=="RETRYING" || e.status=="INPUT_RESOLVED" || e.status=="ARTIFACTS" || e.status=="LOG")) {
        auto observation=payload_json;observation["executor_cursor"]=cursor;
        if(observation.dump().size()>60000) {
            observation.erase("result");observation["payload_omitted"]=true;
            observation["result"]={{"payload_ref",{{"node_uid",e.node_uid},{"session_id",e.session_id},{"cursor",cursor}}}};
        }
        const auto receipt=task_rpc(*transport_,context_.manifest().uuid,e.execution_binding.at("__trace_coordinator").get<std::string>(),
            {{"op","observe"},{"session_id",e.session_id},{"step_id",e.step_id},{"event",observation}});
        if(!receipt.success)spdlog::warn("Debug telemetry delivery unconfirmed for {}/{}: {}",e.session_id,e.step_id,receipt.message);
    }

    const bool private_trace=debug_payload || e.status=="ARTIFACTS" || e.status=="STREAM_SAMPLE";
    if(private_trace) {
        payload_json.erase("result");payload_json["payload_omitted"]=true;
        payload_json["payload_ref"]={{"session_id",e.session_id},{"cursor",cursor}};
    }

    // 2. WebSocket Reconvert
    if (monitor_callback_) {
        try {
            monitor_callback_(payload_json);
        } catch (const std::exception& ex) {
            spdlog::warn("[Monitor] 回调抛出异常: {}", ex.what());
        }
    }

    // 3. Zenoh. static follows the original approach - connect_stream is currently
    //    Return constant 1 empty realization (transport_manager.cpp:436), real release in
    //    send_stream_data, so it's not a problem here.
    static size_t monitor_stream_id = 0;
    if (monitor_stream_id == 0) {
        monitor_stream_id = transport_->connect_stream("r2r/task/status");
    }
    std::string payload = payload_json.dump();
    std::vector<uint8_t> data(payload.begin(), payload.end());
    transport_->send_stream_data(monitor_stream_id, "r2r/task/status", data);
}

/**
 * @brief session failed at start-up**: unable to compile DAG or sent rejected
 *
 * This kind of failure was completely invisible to the outside world - inject_plan has returned to "sented for execution" and has been the first to be able to do so.
 * There's only one line of spdlog::error in the log. The model is always waiting for one.
 * Never come to the end.
 *
 * The term is Precondition: "The task does not meet the pre-conditions before it begins."
 * Different action from PrimitiveError:
 * The former is to be rescheduled or placed on line, while the latter can be retried.
 */
void TaskScheduler::emit_session_failure(const std::string& session_id,
                                         const std::string& task_name,
                                         const std::string& detail) {
    // A partial dispatch can leave workers waiting at the START gate. Close
    // the coordinator's local session and tell all accepted remote peers to
    // cancel, but do not log SESSION_CANCELLED before this real failure.
    bool registered = false;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        registered = active_sessions_.count(session_id) != 0;
        if (registered) {
            remember_closed_session(session_id);
            active_sessions_.erase(session_id);
        }
        pending_tasks_.erase(std::remove_if(pending_tasks_.begin(), pending_tasks_.end(),
            [&](const auto& task) { return task->unit.task_session_id() == session_id; }),
            pending_tasks_.end());
        for (auto it = running_tasks_.begin(); it != running_tasks_.end();) {
            if (it->second->unit.task_session_id() != session_id) { ++it; continue; }
            if (it->second->cancel_flag) it->second->cancel_flag->store(true);
            it = running_tasks_.erase(it);
        }
    }
    if (registered) {
        if (r2r::core::PythonProcessPool::instance().is_initialized())
            r2r::core::PythonProcessPool::instance().cancel_session(session_id);
        transport_->broadcast_signal(session_id + "_CANCEL", true);
    }
    TaskEvent e;
    e.session_id = session_id;
    e.task_name = task_name;
    e.node_uid = context_.manifest().uuid;
    e.status = "SESSION_FAILED";
    e.error_class = ErrorClass::Precondition;
    e.error_detail = detail;
    e.timestamp_us = context_.time().get_time_us();
    emit_event(e);

    cleanup_session_blobs(session_id);
}

/**
 * @brief Global Cancel Operation (Emergency Stop)
 * Radio failure signal, clean up all local conditions.
 */
void TaskScheduler::cancel_session(const std::string& session_id) {
    if (session_id.empty()) return;
    // abort_session_internal only clears the state of this node +, this machine Worker cancels the slot; steps across the node are dependent on
    // <sid>_CANCEL broadcasts (in line with cancel_all), otherwise the permanent steps assigned to another node would run.
    abort_session_internal(session_id, /*due_to_failure=*/false);
    transport_->broadcast_signal(session_id + "_CANCEL", true);
}

void TaskScheduler::cancel_all() {
    cancel_epoch_.fetch_add(1);
    cancel_token_.store(true);

    // Session cancellations. cancel_all clears active_sessions_ before, but does not cause an event.
    // The log side did not know the session had been terminated and the list_sessions also showed the RUNNING.
    // This is a real flaw: the user press cancel to check the status and see an out-of-date snapshot.
    std::vector<TaskEvent> cancel_events;
    std::map<std::string, std::set<std::string>> stop_participants;
    std::vector<std::string> sessions_to_cancel;  // Collect Session id, Lock External shm Cancel Slot
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        for (const auto& [sess_id, sess_info] : active_sessions_) {
            TaskEvent e;
            e.session_id = sess_id;
            e.task_name = sess_info.task_name;
            e.node_uid = context_.manifest().uuid;
            e.status = "SESSION_CANCELLED";
            e.error_class = ErrorClass::Cancelled;
            e.error_detail = "会话被全局取消（cancel_all 命令）";
            e.timestamp_us = context_.time().get_time_us();
            if (sess_info.distributed_results && sess_info.coordinator_uid == context_.manifest().uuid) {
                auto& participants = stop_participants[sess_id];
                for (const auto& [id, info] : sess_info.steps) participants.insert(info.current_node_uid);
                participants.insert(sess_info.coordinator_uid);
                e.result = {{"stop_confirmation", "PENDING"}};
            }
            cancel_events.push_back(e);
            sessions_to_cancel.push_back(sess_id);
            remember_closed_session(sess_id);
        }
        pending_tasks_.clear();
        for (auto& [uid, task] : running_tasks_) {
            if (task->cancel_flag) task->cancel_flag->store(true);
        }
        running_tasks_.clear();
        active_sessions_.clear();
    }

    // Writes that worker is known as shm to remove the slot (lock to do and avoid holding the tasks_mutex_ transfer process pool).
    // Key: cancel_token_ and task->cancel_flag are both atomic within the daemon process.
    // r2r.is_cancelled() in the worker process read the shm slot - only set
    // In process flag, a permanent cross-process task will never be seen to be cancelled and will always be empty.
    // That's the right path, cancel_all. It's missing before.
    if (r2r::core::PythonProcessPool::instance().is_initialized()) {
        for (const auto& sid : sessions_to_cancel) {
            int n = r2r::core::PythonProcessPool::instance().cancel_session(sid);
            if (n > 0) {
                spdlog::info("[Scheduler] cancel_all: 已向 {} 个 worker 置位取消（session {}）",
                             n, sid);
            }
        }
    }

    // Session control, not failure signals: explicit cancellation must not
    // provoke recovery and re-dispatch on the coordinator.
    for (const auto& e : cancel_events) {
        emit_event(e);
        transport_->broadcast_signal(e.session_id + "_CANCEL", true);
        if (auto it = stop_participants.find(e.session_id); it != stop_participants.end())
            confirm_session_stop(e, std::move(it->second));
    }

    spdlog::warn("[Scheduler] Local state cleared.");
}

// Caller holds tasks_mutex_. Prevent late/recovery dispatch resurrecting a
// completed/cancelled session; bounded independently of active sessions.
void TaskScheduler::remember_closed_session(const std::string& sid) {
    if (!closed_sessions_.insert(sid).second) return;
    if (auto session = active_sessions_.find(sid); session != active_sessions_.end() && session->second.distributed_results)
        closed_coordinators_[sid] = session->second.coordinator_uid;
    closed_session_order_.push_back(sid);
    while (closed_session_order_.size() > 4096) {
        closed_sessions_.erase(closed_session_order_.front());
        closed_coordinators_.erase(closed_session_order_.front());
        in_flight_executions_.erase(closed_session_order_.front());
        closed_session_order_.pop_front();
    }
}

void TaskScheduler::finish_session(const std::string& sid, const std::string& status) {
    close_arbitration_session(sid);
    std::string task_name;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto it = active_sessions_.find(sid);
        if (it == active_sessions_.end()) return;
        task_name = it->second.task_name;
        remember_closed_session(sid);
        active_sessions_.erase(it);
        pending_tasks_.erase(std::remove_if(pending_tasks_.begin(), pending_tasks_.end(),
            [&](const auto& t) { return t->unit.task_session_id() == sid; }), pending_tasks_.end());
        for (auto it = running_tasks_.begin(); it != running_tasks_.end();) {
            if (it->second->unit.task_session_id() == sid) {
                it->second->cancel_flag->store(true);
                it = running_tasks_.erase(it);
            } else ++it;
        }
    }
    // No pool / transport call while holding tasks_mutex_.
    if (r2r::core::PythonProcessPool::instance().is_initialized())
        r2r::core::PythonProcessPool::instance().cancel_session(sid);
    TaskEvent e;
    e.session_id = sid; e.task_name = task_name;
    e.node_uid = context_.manifest().uuid; e.status = status;
    e.error_class = status == "SESSION_CANCELLED" ? ErrorClass::Cancelled : ErrorClass::None;
    e.timestamp_us = context_.time().get_time_us();
    emit_event(e);
    cleanup_session_blobs(sid);
}

void TaskScheduler::configure_devices(const std::string& path) {
    if(device_authority_)throw std::logic_error("device authority is fixed for the daemon lifetime");
    device_authority_=std::make_shared<DeviceAuthority>(path);
}
nlohmann::json TaskScheduler::device_actions(const std::string& activation) {
    if(!device_authority_)throw std::runtime_error("device authority not configured");
    return activation.empty()?device_authority_->held():device_authority_->action(activation);
}
nlohmann::json TaskScheduler::query_device(const std::string& activation) {
    if(!device_authority_)throw std::runtime_error("device authority is not configured");
    auto action=device_authority_->action(activation);
    if(action.is_null())throw std::invalid_argument("unknown device activation");
    bool sent=false;
    if(action["state"]!="RELEASED" && task_control_)
        sent=task_control_->query_device_service(action.at("session_id"),action.at("step_id"));
    return {{"query_sent",sent},{"action",device_authority_->action(activation)}};
}
nlohmann::json TaskScheduler::reconcile_device(const std::string& activation,const nlohmann::json& receipt) {
    if(!device_authority_)throw std::runtime_error("device authority not configured");
    const auto result=device_authority_->reconcile(activation,receipt);
    TaskEvent event;event.session_id=result.at("session_id");event.step_id=result.at("step_id");
    event.node_uid=context_.manifest().uuid;event.action=result.at("primitive");
    event.status="DEVICE_RECONCILED";event.result=result;event.timestamp_us=context_.time().get_time_us();emit_event(event);
    return result;
}
size_t TaskScheduler::active_session_count() {
    std::lock_guard<std::mutex> lock(tasks_mutex_);
    return active_sessions_.size();
}

std::vector<std::string> TaskScheduler::active_session_ids() {
    std::lock_guard<std::mutex> lock(tasks_mutex_);
    std::vector<std::string> ids;
    ids.reserve(active_sessions_.size());
    for (const auto& [sid, _] : active_sessions_) ids.push_back(sid);
    return ids;
}

// =============================================================================
// [Part III] Core compiler (DAG Compiller)
// =============================================================================

/**
 * @brief compiles senior task names into distributed implementation module (DistributedTaskUnit)
 * Includes: step development, competitive allocation, tunnel establishment, parameter injection, signal reliance on resolution.
 * [Modified] adds runtime_params support for dynamically covering task parameters.
 */
std::map<std::string, std::vector<r2r::proto::DistributedTaskUnit>>
TaskScheduler::compile_dag(const nlohmann::json& original_plan,
                           const std::string& task_name,
                           const std::string& session_id,
                           const nlohmann::json& runtime_params, bool foreach_stage, std::string* failure_reason, bool subgraph_stage) {
    std::lock_guard<std::recursive_mutex> compile_lock(compilation_mutex_);
    if(!foreach_stage) {
        { std::lock_guard<std::mutex> lock(tasks_mutex_);
          for(const auto& [sid,s]:active_sessions_)if(s.foreach_managed)return {}; }
        try { reject_foreach_internal(original_plan); reject_foreach_internal(runtime_params); }
        catch(const std::exception& e) {spdlog::error("{}",e.what());return {};}
    }
    ActiveSession previous_session;
    if(foreach_stage) {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        if(!active_sessions_.count(session_id) || (!subgraph_stage && !active_sessions_[session_id].foreach_managed)) return {};
        previous_session=active_sessions_[session_id];
    }
    nlohmann::json locked_flow_ref;
    try {
        locked_flow_ref = verify_flow_plan(original_plan, [&](const std::string& action) {
            auto spec = catalog_ ? catalog_->describe(action) : std::nullopt;
            return spec ? spec->to_json() : nlohmann::json();
        }, runtime_params);
    } catch (const std::exception& e) {
        spdlog::error("Flow verification failed: {}", e.what()); return {};
    }
    nlohmann::json expanded;
    try {
        if(original_plan.contains("operations")) {
            if(!runtime_params.empty()) throw std::invalid_argument("automatic operations does not allow task-wide runtime overrides");
            if(!catalog_) throw std::invalid_argument("automatic operations requires capability catalog");
            auto validation=validate_plan(original_plan,*catalog_);
            if(!validation.valid) throw std::invalid_argument("automatic operations plan failed validation");
        }
        auto prepared=prepare_composition_instances(original_plan,[&](const std::string& action) {
            auto spec=catalog_?catalog_->describe(action):std::nullopt;
            return spec?spec->to_json():nlohmann::json();
        });
        expanded=expand_task_control(expand_task_operations(prepared));
        prepare_replica_services(expanded, [&](const std::string& action) {
            auto spec = catalog_ ? catalog_->describe(action) : std::nullopt;
            return spec ? spec->to_json() : nlohmann::json();
        });
        validate_task_services(expanded, [&](const std::string& action) {
            auto spec = catalog_ ? catalog_->describe(action) : std::nullopt;
            return spec ? spec->to_json() : nlohmann::json();
        });
        for(auto& step:expanded["steps"])if(step.value("params",nlohmann::json::object()).contains("__replica_policy")) {
            auto& policy=step["params"]["__replica_policy"];
            policy["token"]=generate_uuid();policy["owner"]=step.at("step_id");
        }

    } catch(const std::exception& e) { spdlog::error("{}",e.what());return {}; }
    nlohmann::json managed_sources;
    try {
        managed_sources = managed_operation_sources(expanded, [&](const std::string& action) {
            auto spec = catalog_ ? catalog_->describe(action) : std::nullopt;
            return spec ? spec->operation_protocol : std::string();
        }, runtime_params);
        if (!managed_sources.empty()) {
            if(original_plan.contains("operations")) (void)operation_audit_root();
            else {
                const char* root = std::getenv("R2R_OPERATION_AUDIT_DIR");
                if (!root || root[0] != '/') throw std::invalid_argument("managed observations require an absolute R2R_OPERATION_AUDIT_DIR");
            }
        }
    } catch (const std::exception& e) {
        spdlog::error("Operation pipeline validation: {}", e.what()); return {};
    }
    nlohmann::json plan = expanded;
    // Validate the original plan before lowering. Disabled milestones are erased;
    // no-milestone plans preserve the existing compilation path.
    bool has_milestone = false;
    if (plan.is_object() && plan.contains("steps") && plan["steps"].is_array())
        for (const auto& s : plan["steps"]) if (s.is_object() && s.contains("milestone")) has_milestone = true;
    if (has_milestone) {
        if (!catalog_) { spdlog::error("Milestone requires capability catalog"); return {}; }
        auto validation_plan=original_plan.contains("operations") ? original_plan : plan;
        if(foreach_stage) for(auto& step:validation_plan["steps"])
            if(step.contains("params")) { step["params"].erase("__foreach_goal"); step["params"].erase("__goal_kind"); }
        auto validation = r2r::collab::validate_plan(validation_plan, *catalog_);
        if (!validation.valid) { spdlog::error("Milestone validation failed: {}", validation.to_json().dump()); return {}; }
        try {
            plan = r2r::collab::expand_milestones(plan, [&](const std::string& a, const std::string& port, bool input) {
                auto spec = catalog_->describe(a);
                if (spec && spec->spec_declared) for (const auto& p : (input ? spec->inputs : spec->outputs))
                    if (p.name == port) return p.method;
                return std::string();
            });
        } catch (const std::exception& e) { spdlog::error("Milestone expansion: {}", e.what()); return {}; }
    }
    if(original_plan.contains("data_sources")) {
        auto normalized=normalize_task_data(original_plan);if(normalized.contains("__io"))plan["__io"]=normalized["__io"];
    }
    const auto compile_cancel_epoch = cancel_epoch_.load();
    std::map<std::string, std::vector<r2r::proto::DistributedTaskUnit>> distribution_map;

    ActiveSession session_info;
    session_info.session_id = session_id;
    session_info.task_name = task_name;
    session_info.coordinator_uid = context_.manifest().uuid;
    session_info.flow_ref = locked_flow_ref;
    session_info.reinject = plan.value("reinject", false);
    session_info.foreach_managed = subgraph_stage ? previous_session.foreach_managed : foreach_stage;
    session_info.arbitration_managed = previous_session.arbitration_managed;
    session_info.composition_activations = previous_session.composition_activations;
    session_info.races = previous_session.races;

    // Symbol Table: Record the UUID (Start, Success, Fail) generated by each logical step
    struct StepSymbols { std::string s_uid; std::string f_uid; std::string start_uid; };
    std::map<std::string, std::vector<StepSymbols>> symbol_table;

    // Declares the logical step of the background: true set of ID.
    // start_uid (" has initiated ") and not s_uid (" has completed ") have all been analysed in the downstream reliance on these steps.
    // Keeps the permanent step unblocked. Use logic_step_id as key: role to expand /loop to produce
    // Multiple physical step_id, but the user in depends_on always wrote the original logic ID.
    std::set<std::string> background_step_ids;

    // Structure of intermediate steps after compilation
    struct CompiledStep {
        std::string step_id;
        std::string logic_step_id;
        std::string role;
        std::string action;
        nlohmann::json params;
        nlohmann::json requirements_obj;
        nlohmann::json inputs;
        nlohmann::json outputs;
        nlohmann::json emits;      // Port map: port name -> signal name
        nlohmann::json signals;    // Port map: port name -> signal name

        nlohmann::json dependency_expr;
        std::vector<std::string> direct_wait_uuids;

        StepSymbols uuids;
        std::string assigned_uid; // Distribution Node UUID

        int timeout_ms = 0;
        int max_retries = 0;
        int retry_interval_ms = 1000;
        bool is_race_mode = false;
        std::string race_shared_success_uid;
        bool re_auction = false;
        bool is_background = false;  // Permanent steps: no obstruction, no termination signal, no failure
        std::vector<int> cpu_cores;  // CPU amity: specify which core to run
        std::vector<int> cpu_exclude;  // CPU exclusion: specify which cores cannot be run
    };
    std::vector<CompiledStep> steps;

    // --- Pass 0: Role Parsing (Role Parsing) ---
    struct RoleMemberDef { std::string id; nlohmann::json requirements; };
    struct RoleGroupDef { std::string id; std::vector<RoleMemberDef> members; };
    std::map<std::string, RoleGroupDef> role_groups;

    if (plan.contains("roles") && plan["roles"].is_array()) {
        for (const auto& r : plan["roles"]) {
            std::string g_id = r.value("id", "unknown");
            RoleGroupDef group; group.id = g_id;
            if (r.contains("members") && r["members"].is_array()) {
                for (const auto& m : r["members"]) {
                    RoleMemberDef member; member.id = m.value("id", "unknown");
                    member.requirements = m.value("requirements", nlohmann::json::object());
                    group.members.push_back(member);
                }
            } else {
                RoleMemberDef member; member.id = g_id;
                member.requirements = r.value("requirements", nlohmann::json::object());
                group.members.push_back(member);
            }
            role_groups[g_id] = group;
        }
    }

    // race:true steps in this plan share a winner token. Individual lifecycle
    // UUIDs stay distinct so losing steps cannot masquerade as completed ones.
    const std::string race_winner_uid = generate_uuid();

    // --- Pass 1: Step Forwards (Step Expansion) ---
    if (!plan.contains("steps") || !plan["steps"].is_array()) return {};

    for (const auto& step_json : plan["steps"]) {
        std::string raw_step_id = step_json.value("step_id", "unknown");
        if (raw_step_id == "unknown") raw_step_id = step_json.value("action", "Act") + "_" + generate_uuid().substr(0,4);

        int loop_count = step_json.value("loop", 1);
        if (loop_count < 1) loop_count = 1;

        bool re_auction = step_json.value("re_auction", false);
        bool is_race = step_json.value("race", false);
        if ((is_race || re_auction) && (step_json.contains("loop") || step_json.contains("retry"))) {
            if (failure_reason) *failure_reason = "race/re_auction requires one activation; loop/retry are not supported";
            return {};
        }

        // background: true - Permanent step. Semantic:
        //   1)'s downstream reliance on it is analyzed to start_uid.
        //   2), it doesn't act as an end signal to a session.
        //   3), it fails without triggering a global suspension.
        bool is_background = step_json.value("background", false);
        if (is_background) {
            background_step_ids.insert(raw_step_id);
            spdlog::info("[Compiler] Step '{}' 声明为 background（常驻，不阻塞下游）", raw_step_id);
        }
        std::string race_shared_uid = "";
        if (is_race) {
            race_shared_uid = race_winner_uid;
            spdlog::info("[Compiler] Step '{}' enabled RACE mode.", raw_step_id);
        }

        int s_timeout = step_json.value("timeout_ms", 0);
        int s_retries = 0;
        int s_retry_interval = 1000;
        if (step_json.contains("retry")) {
            if (step_json["retry"].is_object()) {
                s_retries = step_json["retry"].value("count", 0);
                s_retry_interval = step_json["retry"].value("interval_ms", 1000);
            }
            else if (step_json["retry"].is_number()) {
                s_retries = step_json["retry"].get<int>();
            }
        }

        std::string role_str = step_json.value("role", "ANY");
        std::string group_name = role_str;
        std::string member_name = "";
        size_t dot_pos = role_str.find('.');
        if (dot_pos != std::string::npos) {
            group_name = role_str.substr(0, dot_pos);
            member_name = role_str.substr(dot_pos + 1);
        }

        std::vector<RoleMemberDef> targets;
        bool is_expansion_mode = false;

        if (role_str == "ANY") {
            RoleMemberDef t; t.id="global_best"; targets.push_back(t);
        } else if (role_str == "ALL") {
            auto peers = transport_->get_peers();
            RoleMemberDef me; me.id = context_.manifest().uuid; me.requirements["uuid"]=me.id; targets.push_back(me);
            for(const auto& p : peers) { RoleMemberDef pm; pm.id=p.uuid; pm.requirements["uuid"]=p.uuid; targets.push_back(pm); }
            is_expansion_mode=true;
        } else if (role_groups.count(group_name)) {
            const auto& g = role_groups[group_name];
            if (member_name == "ANY") {
                RoleMemberDef t; t.id=group_name+"_best";
                std::vector<std::string> uuids;
                for(const auto& m : g.members) if(m.requirements.contains("uuid")) uuids.push_back(m.requirements["uuid"].get<std::string>());
                if(!uuids.empty()) {
                    std::string allowed;
                    for(size_t i=0;i<uuids.size();++i) { allowed+=uuids[i]; if(i<uuids.size()-1) allowed+=","; }
                    t.requirements["__candidate_uuids"] = allowed;
                }
                targets.push_back(t);
            } else {
                targets = g.members; is_expansion_mode = (member_name=="ALL" || member_name.empty());
                if (!is_expansion_mode) {
                    targets.clear();
                    for(const auto& m : g.members) if(m.id==member_name) { targets.push_back(m); break; }
                }
            }
        } else {
            RoleMemberDef t; t.id="default"; targets.push_back(t);
        }

        for (const auto& target : targets) {
            std::string prev_iteration_success_uuid = "";

            for (int i = 0; i < loop_count; ++i) {
                CompiledStep step;
                step.logic_step_id = raw_step_id;

                std::string suffix = "";
                if (is_expansion_mode || targets.size() > 1) suffix += "_" + target.id;
                if (loop_count > 1) suffix += "_" + std::to_string(i);
                step.step_id = raw_step_id + suffix;

                step.uuids.s_uid = generate_uuid();
                step.uuids.f_uid = generate_uuid();
                step.uuids.start_uid = generate_uuid();
                if(foreach_stage && is_background && previous_session.steps.count(step.step_id)) {
                    const auto& old=previous_session.steps.at(step.step_id).last_unit;
                    step.uuids={old.emit_success_uuid(),old.emit_fail_uuid(),old.emit_start_uuid()};
                }

                if (is_race) {
                    step.is_race_mode = true;
                    step.race_shared_success_uid = race_shared_uid;

                }

                step.timeout_ms = s_timeout;
                step.max_retries = s_retries;
                step.retry_interval_ms = s_retry_interval;
                step.re_auction = re_auction;
                step.is_background = is_background;

                if (i == loop_count - 1) {
                    auto dependency_symbols=step.uuids;
                    if(is_race)dependency_symbols.s_uid=race_shared_uid;
                    symbol_table[raw_step_id].push_back(dependency_symbols);
                }

                // Cycle dependency: If loop > 1, the current iterative generation depends on the previous success
                if (!prev_iteration_success_uuid.empty()) {
                    step.direct_wait_uuids.push_back(prev_iteration_success_uuid);
                }
                prev_iteration_success_uuid = step.uuids.s_uid;

                step.role = role_str;
                step.action = step_json.value("action", "Unknown");
                step.params = step_json.value("params", nlohmann::json::object());
                if(step_json.contains("requires")) {
                    step.params["__primitive_lock"]=step_json["requires"];
                    if(step.action!="R2R.Core.TaskService" && !is_task_control(step.action) && step.action.find('@')==std::string::npos && step_json["requires"].is_object() && step_json["requires"].contains("version") && step_json["requires"]["version"].is_string())
                        step.action=r2r::core::primitive_reference(step.action,step_json["requires"]["version"].get<std::string>());
                }

                const auto cpu_policy = CpuAffinityPolicy::parse(step_json);
                step.cpu_cores = cpu_policy.cores;
                step.cpu_exclude = cpu_policy.excluded;
                (void)CpuAffinityPolicy::parse(step.params, "__");

                // [New] Run-time parameters inject and merge
                if (!runtime_params.empty() && step.action != "R2R.VLM.Milestone" && !is_task_control(step.action)) {
                    // Simple argument merge policy: merge key values of runtime_params into task parameters
                    // runtime_params values overwrite default values in task definition if you have the same name key
                    step.params.merge_patch(runtime_params);
                }

                step.requirements_obj = step_json.value("requirements", nlohmann::json::object());
                if (step_json.contains("inputs")) step.inputs = step_json["inputs"];
                if (step_json.contains("outputs")) step.outputs = step_json["outputs"];
                if (step_json.contains("emits")) step.emits = step_json["emits"];
                if (step_json.contains("waits")) step.signals = step_json["waits"];

                // Signal injection (old, backward compatibility)
                if (step_json.contains("waits")) {
                    step.params["__signals"] = step_json["waits"];
                }

                // Cross-lock simplified writing
                if (step_json.contains("mutex")) {
                    if (step.action == "Unknown") step.action = "R2R.Coord.Mutex";
                    step.params["resource"] = step_json["mutex"].value("resource", "global");
                    step.params["mode"] = step_json["mutex"].value("mode", "ACQUIRE");
                }

                if (loop_count > 1) {
                    step.params["_loop_index"] = i;
                }

                for (auto& [k, v] : target.requirements.items()) step.requirements_obj[k] = v;

                // Reliance resolution: supports depends_on and signals fields
                bool has_dependency = false;

                if (step_json.contains("depends_on")) {
                    auto dep_node = step_json["depends_on"];
                    if (dep_node.is_array()) {
                        nlohmann::json logic_tree; logic_tree["and"] = dep_node;
                        step.dependency_expr = logic_tree;
                    } else {
                        step.dependency_expr = dep_node;
                    }
                    has_dependency = true;
                }

                // Process waits fields: Convert signal dependence to dependency_expr
                if (step_json.contains("waits")) {
                    nlohmann::json signals_expr;
                    auto signals = step_json["waits"];

                    if (signals.is_object()) {
                        // Collect all port signal dependency
                        std::vector<nlohmann::json> all_signal_deps;

                        for (auto& [port, signal_def] : signals.items()) {
                            // Other waits are primitive input slots, not start barriers.
                            if (port != "start") continue;
                            // Signal_def may be a string, array or object (and/or)
                            if (signal_def.is_string()) {
                                all_signal_deps.push_back(signal_def);
                            } else if (signal_def.is_array()) {
                                // Numerical form: hidden AND
                                for (auto& sig : signal_def) {
                                    if (sig.is_string()) {
                                        all_signal_deps.push_back(sig);
                                    }
                                }
                            } else if (signal_def.is_object()) {
                                // Object Form: Visible and/or
                                all_signal_deps.push_back(signal_def);
                            }
                        }

                        if (!all_signal_deps.empty()) {
                            if (all_signal_deps.size() == 1) {
                                signals_expr = all_signal_deps[0];
                            } else {
                                // Use AND by default for multiple ports
                                signals_expr["and"] = all_signal_deps;
                            }

                            // Merge to AND if depends_on already exists
                            if (has_dependency) {
                                nlohmann::json combined;
                                combined["and"] = nlohmann::json::array({step.dependency_expr, signals_expr});
                                step.dependency_expr = combined;
                            } else {
                                step.dependency_expr = signals_expr;
                                has_dependency = true;
                            }
                        }
                    }
                }

                if (!has_dependency) {
                    step.dependency_expr = true;
                }

                if (step_json.contains("target")) step.requirements_obj["uuid"] = step_json["target"].get<std::string>();

                // Collect preload configuration
                // Preload can be true (using default configuration) or object (specify init_config)
                if (step_json.contains("preload")) {
                    if (step_json["preload"].is_boolean() && step_json["preload"].get<bool>()) {
                        step.params["__preload"] = nlohmann::json::object();
                    } else if (step_json["preload"].is_object()) {
                        step.params["__preload"] = step_json["preload"];
                    }
                }

                steps.push_back(step);
            }
        }
    }

    // Authored result references use logical IDs; a single role member has one concrete result.
    std::map<std::string, std::vector<std::string>> result_targets;
    for (const auto& step : steps) result_targets[step.logic_step_id].push_back(step.step_id);
    std::function<void(nlohmann::json&, bool)> bind_result_ids = [&](nlohmann::json& value, bool path) {
        if (value.is_string()) {
            auto text = value.get<std::string>();
            const size_t offset = text.rfind("${steps.", 0) == 0 ? 8 : path && text.rfind("steps.", 0) == 0 ? 6 : 0;
            if (!offset) return;
            const auto end = text.find('.', offset);
            if (end == std::string::npos) return;
            const auto target = result_targets.find(text.substr(offset, end - offset));
            if (target != result_targets.end() && target->second.size() == 1) {
                text.replace(offset, end - offset, target->second.front());
                value = std::move(text);
            }
        } else if (value.is_object()) {
            for (auto& item : value.items()) bind_result_ids(item.value(), item.key() == "from" || item.key() == "$ref");
        } else if (value.is_array()) {
            for (auto& item : value) bind_result_ids(item, false);
        }
    };
    for (auto& step : steps) bind_result_ids(step.params, false);

    // ---Pass 2: Competing Distribution ---
    for (auto& step : steps) {
        TaskRequest req;
        req.task_id = session_id + "_" + step.step_id;
        req.model_selector = step.action;
        req.ttl = 1;
        req.original_requester_uid = context_.manifest().uuid;
        if(step.params.contains("__primitive_lock"))req.primitive_lock=step.params["__primitive_lock"];
        else if(catalog_) {
            auto spec=catalog_->describe(step.action);
            if(spec && spec->spec_declared)
                req.primitive_lock={{"version",spec->version},{"contract",spec->to_json()}};
        }

        if (step.requirements_obj.is_object())
            for (auto& [k, v] : step.requirements_obj.items())
                if (v.is_string()) req.requirements[k] = v.get<std::string>();
                else req.requirements[k] = v.dump();

        if (step.params.contains("profile") && !req.requirements.count("profile") &&
            step.params.value("__arbitration_protocol",std::string())!="r2r.arbitration.v2")
            req.requirements["profile"] = step.params["profile"].get<std::string>();

        // Special prefix __req_ parameter to Requirements
        for(auto& [k, v] : step.params.items()) {
            if (k.find("__req_") == 0) {
                std::string rk = k.substr(6);
                if(v.is_string()) req.requirements[rk] = v.get<std::string>();
                else req.requirements[rk] = v.dump();
            }
        }

        try {
            const auto spec = catalog_ ? catalog_->describe(step.action) : std::nullopt;
            const auto effective = r2r::core::intersect_robot_models(
                spec ? spec->compatible : std::vector<r2r::core::RobotModel>{},
                req.requirements.count("robot") ? r2r::core::robot_models_from_requirement(req.requirements.at("robot")) : std::vector<r2r::core::RobotModel>{});
            if (!effective.empty()) req.requirements["robot"] = r2r::core::robot_models_to_json(effective).dump();
            // Carry effective constraints through local, remote and framework-owned steps.
            step.params["__reqs"] = req.requirements;
        } catch (const std::exception& error) {
            if (failure_reason) *failure_reason = "step " + step.step_id + ": " + error.what();
            return {};
        }

        // Save emits and signals to requirements for infusion of original parameters during execution
        if (step.emits.is_object() && !step.emits.empty()) {
            req.requirements["__step_emits"] = step.emits.dump();
            spdlog::debug("[Scheduler] Step '{}' emits: {}", step.step_id, step.emits.dump());
        }
        if (step.signals.is_object() && !step.signals.empty()) {
            req.requirements["__step_signals"] = step.signals.dump();
            spdlog::debug("[Scheduler] Step '{}' signals: {}", step.step_id, step.signals.dump());
        }

        session_info.steps[step.step_id].original_req = req;

        if(foreach_stage && step.is_background && previous_session.steps.count(step.step_id)) {
            step.assigned_uid=previous_session.steps.at(step.step_id).current_node_uid;
            session_info.steps[step.step_id]=previous_session.steps.at(step.step_id);
            continue;
        }
        // Framework-owned ingress runs locally; it is not a robot capability auction.
        if(step.action=="R2R.Core.TaskService" || is_task_control(step.action) ||
           (foreach_stage && (subgraph_stage || previous_session.arbitration_managed) &&
            ((step.is_background && !step.requirements_obj.contains("uuid")) || step.params.contains("__devices")))) {
            if(step.requirements_obj.contains("uuid") && step.requirements_obj["uuid"]!=context_.manifest().uuid) {
                if(failure_reason)*failure_reason="control and device-authorized steps must target the coordinator";
                return {};
            }
            step.assigned_uid=context_.manifest().uuid;
            session_info.steps[step.step_id].current_node_uid=step.assigned_uid;
            continue;
        }
        req.cancelled = [this, session_id, compile_cancel_epoch] {
            if (cancel_epoch_.load() != compile_cancel_epoch || cancel_token_.load() || !accepting_.load()) return true;
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            return closed_sessions_.count(session_id) != 0;
        };
        // Let's start the bidding.
        auto res = collab_manager_.auction_task(req);
        if (res.successful) {
            step.assigned_uid = res.winner_uid;
            if(foreach_stage && !subgraph_stage && !previous_session.arbitration_managed && step.assigned_uid!=context_.manifest().uuid) {
                spdlog::error("foreach v1 requires all steps on coordinator node");return {};
            }
            session_info.steps[step.step_id].current_node_uid = res.winner_uid;

            // Injecting bid outcome information
            if (!res.winner_impl.empty()) step.params["__impl"] = res.winner_impl;
            if (!res.winner_profile.empty()) step.params["__profile"] = res.winner_profile;

            if (step.re_auction) step.params["__re_auction"] = true;

            // Injecting Policy Configuration
            if (step.timeout_ms > 0 || step.max_retries > 0) {
                nlohmann::json p;
                p["timeout"] = step.timeout_ms; p["retry"] = step.max_retries; p["interval"] = step.retry_interval_ms;
                step.params["__policy"] = p;
            }
            spdlog::info("[Scheduler] Assigned '{}' to {} (Score: {:.2f})", step.step_id, step.assigned_uid, res.winning_score);
        } else {
            if (failure_reason && !res.failure_reason.empty()) *failure_reason = res.failure_reason;
            spdlog::error("[Scheduler] Allocation failed for step '{}': {}", step.step_id, res.failure_reason);
            return {};
        }
    }

    const bool unified_control = std::any_of(steps.begin(), steps.end(), [](const auto& s) {
        return is_task_control(s.action) || s.params.value("__dynamic_task", false) || s.is_race_mode || s.re_auction;
    });
    const auto remote_step = std::find_if(steps.begin(), steps.end(), [&](const auto& s) {
        return s.assigned_uid != session_info.coordinator_uid;
    });
    const bool dynamic_stage = foreach_stage && (subgraph_stage || previous_session.arbitration_managed);
    const bool debug_session=debug_enabled(session_id);
    const auto remote_service=[](const auto& step) {
        return step.is_background && step.params.value("channel",std::string())=="task_services" &&
            !step.params.value("__arbitration_only",false) && step.params.value("__arbitration_protocol",std::string())!="r2r.arbitration.v2";
    };
    const bool only_remote_services=remote_step!=steps.end() && std::all_of(steps.begin(),steps.end(),[&](const auto& step){return step.assigned_uid==session_info.coordinator_uid || remote_service(step);});
    if(only_remote_services)session_info.distributed_results=true;
    else if(dynamic_stage && remote_step!=steps.end()) {
        for(const auto& step:steps)if(step.assigned_uid!=session_info.coordinator_uid &&
            (is_task_control(step.action) || (step.is_background && !remote_service(step)) ||
             step.params.contains("__devices") || step.params.contains("_loop_index"))) {
            if(failure_reason)*failure_reason="remote dynamic execution requires a finite, single-admission leaf";
            return {};
        }
        session_info.distributed_results=true;
    } else if ((unified_control || debug_session) && remote_step != steps.end()) {
        bool plain = !foreach_stage && !session_info.arbitration_managed && !has_milestone &&
            !session_info.reinject && locked_flow_ref.is_null() && managed_sources.empty() &&
            !original_plan.contains("services") && !original_plan.contains("operations");
        bool has_result_reference = false;
        bool needs_graph_coordinator = debug_session || std::any_of(steps.begin(),steps.end(),[](const auto& s){return s.is_race_mode || s.re_auction;});
        try {
            for (const auto& step : steps) {
                const auto& p = step.params;
                const bool barrier = step.action == "R2R.Control.Barrier";
                if ((is_task_control(step.action) && !barrier) || step.action == "R2R.Core.TaskService" ||
                    step.action == "R2R.Core.OperationPipeline" || step.is_background || p.contains("_loop_index") || p.contains("__scope") || p.contains("__devices")) {
                    plain = false;
                    break;
                }
                needs_graph_coordinator |= barrier || p.contains("__branches");
                has_result_reference |= !task_result_dependencies(p).empty();
            }
        } catch (const std::exception& e) {
            if (failure_reason) *failure_reason = std::string("Invalid task binding: ") + e.what();
            return {};
        }
        if (!plain || (!has_result_reference && !needs_graph_coordinator) ||
            (needs_graph_coordinator && original_plan.value("graph_version", 1) != 2 &&
             !std::any_of(steps.begin(),steps.end(),[](const auto& step){return step.is_race_mode || step.re_auction;}))) {
            const auto detail = "Task uses features that require participants on the coordinator node; step '" +
                remote_step->step_id + "' was assigned to '" + remote_step->assigned_uid + "'";
            if (failure_reason) *failure_reason = detail;
            spdlog::error("{}", detail);
            return {};
        }
        session_info.distributed_results = true;
        session_info.coordinated_graph = needs_graph_coordinator;
    }

    const bool advanced_execution=std::any_of(steps.begin(),steps.end(),[](const auto& step){return step.is_race_mode || step.re_auction;});
    if(advanced_execution) {
        session_info.distributed_results=true;
        if(!dynamic_stage)session_info.coordinated_graph=true;
    }

    // ---Pass 3: Stream Connection Processing (object format input output) ----
    // Parsing the stream connection in the task configuration, prioritizing the tunnel and tagging the processed connection
    // Key: Transmit original metadata query function, only stream port connections will be recognized if they are declared
    auto query_metadata = [this](const std::string& action) -> nlohmann::json {
        std::optional<r2r::core::PrimitiveSpec> spec;
        if (catalog_) spec=catalog_->describe(action);
        else if (auto primitive=context_.registry().get_primitive_silent(action)) spec=primitive->spec();
        else if (r2r::core::PythonProcessPool::instance().is_initialized()) {
            auto result=r2r::core::PythonProcessPool::instance().describe(action,primitive_environment(action));
            if(result.success) spec=r2r::core::PrimitiveSpec::from_json(result.data);
        }
        nlohmann::json meta=nlohmann::json::object();
        if(!spec) return meta;
        for(bool output : {false,true}) {
            auto ports=nlohmann::json::array(); auto methods=nlohmann::json::object();
            for(const auto& port : output?spec->outputs:spec->inputs) {
                methods[port.name]=port.method;
                if(port.method=="stream") ports.push_back(port.name);
            }
            meta[output?"stream_outputs":"stream_inputs"]=std::move(ports);
            meta[output?"port_methods_out":"port_methods_in"]=std::move(methods);
        }
        return meta;
    };

    // Catalog lookups can cross a Worker pipe. Share them across all DAG passes.
    std::map<std::string, nlohmann::json> meta_cache;
    auto primitive_metadata_query = [&](const std::string& action) -> const nlohmann::json& {
        auto it = meta_cache.find(action);
        if (it == meta_cache.end()) it = meta_cache.emplace(action, query_metadata(action)).first;
        return it->second;
    };
    auto port_method_of = [&primitive_metadata_query](const std::string& action, bool is_output,
                                                     const std::string& port) -> std::string {
        const auto& meta = primitive_metadata_query(action);
        const char* key = is_output ? "port_methods_out" : "port_methods_in";
        if (meta.contains(key) && meta[key].is_object() && meta[key].contains(port)) {
            return meta[key][port].get<std::string>();
        }
        return "stream";
    };

    auto has_dynamic_stream_replicas = [](const auto& step) {
        const auto policy = step.params.value("__replica_policy", nlohmann::json::object());
        const auto scheduling = policy.value("scheduling", nlohmann::json::object());
        return scheduling.contains("stream") && scheduling["stream"].is_object();
    };

    std::set<std::string> cycle_boundary_outputs;
    for(const auto& target:plan.value("cycle_targets",nlohmann::json::array()))
        for(const auto* direction:{"input","output"})if(target.contains(direction))cycle_boundary_outputs.insert(target[direction].get<std::string>());
    auto stream_connections = TaskConfigEnhancer::parse_stream_connections(plan, primitive_metadata_query);

    // Pass 3 may contain multiple explicit edges from one output port. One
    // Worker publisher owns that port, so all consumers must share its topic
    // and SHM is legal only for a single consumer.
    std::map<std::pair<std::string, std::string>, size_t> explicit_fanout;
    for (const auto& conn : stream_connections)
        ++explicit_fanout[{conn.from_step, conn.from_port}];

    // Record that a stream tunnel connection has been established, and Pass 4 will skip these connections and avoid duplication
    std::set<std::string> stream_processed;

    if (!stream_connections.empty()) {
        spdlog::debug("[Scheduler] Found {} stream connections to establish", stream_connections.size());

        // Create tunnel configuration for each stream connection
        for (const auto& conn : stream_connections) {
            // Search for source and target steps
            CompiledStep* from_step = nullptr;
            CompiledStep* to_step = nullptr;

            for (auto& step : steps) {
                if (step.step_id == conn.from_step) from_step = &step;
                if (step.step_id == conn.to_step) to_step = &step;
            }

            if (!from_step || !to_step) {
                spdlog::warn("[Scheduler] Stream connection references non-existent step: {} -> {}",
                           conn.from_step, conn.to_step);
                continue;
            }

            // Generate topic (use session_id as namespace)
            std::string topic = conn.topic.empty()
                ? (session_id + "/stream/" + conn.from_step + "/" + conn.from_port)
                : conn.topic;

            spdlog::debug("[Scheduler] Establishing stream: {}.{} -> {}.{} (topic: {})",
                         conn.from_step, conn.from_port, conn.to_step, conn.to_port, topic);

            // Configure consumers (subscribe)
            nlohmann::json cons_conf;
            cons_conf["type"] = "websocket";
            cons_conf["topic"] = topic;
            cons_conf["server"] = true;
            cons_conf["direction"] = "input";
            cons_conf["primitive_port"] = conn.to_port;
            cons_conf["__stream_source"] = {conn.from_step, conn.from_port};
            cons_conf["__consumer_id"] = to_step->uuids.s_uid;

            // SHM Optimization: Single producer single consumer at the same node
            if (!cycle_boundary_outputs.count(conn.from_step+"."+conn.from_port) &&
                !has_dynamic_stream_replicas(*from_step) && !has_dynamic_stream_replicas(*to_step) &&
                explicit_fanout[{conn.from_step, conn.from_port}] == 1 &&
                from_step->assigned_uid == to_step->assigned_uid && !from_step->re_auction && !to_step->re_auction) {
                cons_conf["type"] = "shm";
                cons_conf["__target_step_uid"] = from_step->uuids.s_uid;
                cons_conf["__target_step_logic_id"] = from_step->step_id;
                spdlog::debug("[Scheduler] Stream optimized with SHM: same node");
            }

            to_step->params["__tunnels"]["in:" + conn.to_port] = cons_conf;

            // Configure producers (publishing end)
            nlohmann::json prod_conf;
            prod_conf["type"] = "websocket";
            prod_conf["topic"] = topic;
            prod_conf["server"] = false;
            prod_conf["direction"] = "output";
            prod_conf["primitive_port"] = conn.from_port;
            prod_conf["__expected_consumers"] = nlohmann::json::array({to_step->uuids.s_uid});

            // SHM Optimization
            if (!cycle_boundary_outputs.count(conn.from_step+"."+conn.from_port) &&
                !has_dynamic_stream_replicas(*from_step) && !has_dynamic_stream_replicas(*to_step) &&
                explicit_fanout[{conn.from_step, conn.from_port}] == 1 &&
                from_step->assigned_uid == to_step->assigned_uid && !from_step->re_auction && !to_step->re_auction) {
                prod_conf["type"] = "shm";
                prod_conf["__target_step_uid"] = to_step->uuids.s_uid;
                prod_conf["__target_step_logic_id"] = to_step->step_id;
            }

            auto out_key = "out:" + conn.from_port;
            auto& producer_tunnels = from_step->params["__tunnels"];
            if (producer_tunnels.contains(out_key)) {
                auto& previous = producer_tunnels[out_key];
                if (previous.value("topic", "") != topic) {
                    spdlog::error("[Compiler] Output {}.{} maps to multiple Zenoh topics",
                                  conn.from_step, conn.from_port);
                    return {};
                }
                previous["__expected_consumers"].push_back(to_step->uuids.s_uid);
            } else {
                producer_tunnels[out_key] = prod_conf;
            }

            // Mark as processed (for Pass 4 Skip)
            // Format: from_step: from_port->to_step:to_port
            std::string conn_key = conn.from_step + ":" + conn.from_port + "->" +
                                  conn.to_step + ":" + conn.to_port;
            stream_processed.insert(conn_key);
        }
    }

    for(auto& owner:steps) {
        if(!owner.params.contains("__replica_policy"))continue;
        auto& policy=owner.params["__replica_policy"];
        if(!policy.contains("cycle_targets"))continue;
        for(auto& target:policy["cycle_targets"])for(const auto* direction:{"input","output"}) {
            if(!target.contains(direction))continue;
            const auto ref=target[direction].get<std::string>();
            const auto dot=ref.find('.');
            const auto source=std::find_if(steps.begin(),steps.end(),[&](const auto& step){return step.step_id==ref.substr(0,dot);});
            const auto key="out:"+ref.substr(dot+1);
            if(source==steps.end() || !source->params.value("__tunnels",nlohmann::json::object()).contains(key))
                throw std::invalid_argument("cycle target boundary requires a connected Stream output: "+ref);
            target[std::string("__")+direction+"_topic"]=source->params["__tunnels"][key]["topic"];
        }
    }

    // --- Pass 4: RPC/Blob Tunnel Establishment (array input output) ---
    struct IOBinding { CompiledStep* step; std::string primitive_port; };
    std::map<std::string, std::vector<IOBinding>> producers;
    std::map<std::string, std::vector<IOBinding>> consumers;

    // Port name (primitive_port) is original get_output_stream()/get_input_stream()
    // There is support for this in all three ways:
    //
    //   outputs: ["var"]                      -> port name "0", "1"...
    //   outputs: {video: "var"}               -> port name "video" (manual name)
    //   Outputs: [{port: "video", var: "v"} - > Portname "video" (manual naming, sequence retention)
    //
    // Note that the port name ** is only the only ** in this direction: the exported "0" and the entered "0" are two different ports.
    // They were covered by each other because they were written to the same __tunnels object, so the prefix was added at the bottom of the table.
    auto index_io = [&](nlohmann::json& io_node, bool is_producer, CompiledStep& step) {
        auto& target_map = is_producer ? producers : consumers;

        if (io_node.is_array()) {
            for (size_t i = 0; i < io_node.size(); ++i) {
                const auto& item = io_node[i];

                if (item.is_string()) {
                    // Traditional writing: port name takes down labels
                    target_map[item.get<std::string>()].push_back({&step, std::to_string(i)});
                } else if (item.is_object()) {
                    // Visible naming: {port: < port name >, var: < tunnel variable >}
                    std::string var = item.contains("var") ? item.value("var", "")
                                                           : item.value("variable", "");
                    std::string port = item.value("port", std::to_string(i));
                    if (var.empty()) {
                        spdlog::error("[Compiler] 步骤 '{}' 的 {} 第 {} 项缺少 'var'（隧道变量名），已跳过",
                                      step.step_id, is_producer ? "outputs" : "inputs", i);
                        continue;
                    }
                    target_map[var].push_back({&step, port});
                } else {
                    spdlog::error("[Compiler] 步骤 '{}' 的 {} 第 {} 项类型非法（应为字符串或对象），已跳过",
                                  step.step_id, is_producer ? "outputs" : "inputs", i);
                }
            }
        } else if (io_node.is_object()) {
            for (auto& [port, val] : io_node.items())
                target_map[val.get<std::string>()].push_back({&step, port});
        }
    };

    for(auto& step : steps) {
        if (!step.outputs.is_null()) index_io(step.outputs, true, step);
        if (!step.inputs.is_null()) index_io(step.inputs, false, step);
    }

    for(auto& [var_name, prod_list] : producers) {
        if (consumers.count(var_name)) {
            auto& cons_list = consumers[var_name];
            if (prod_list.empty() || cons_list.empty()) continue;

            // Check if Pass 3 has been processed as stream connection
            // If it's a single producer, check if it's in stream_processed.
            if (prod_list.size() == 1 && cons_list.size() == 1) {
                std::string conn_key = prod_list[0].step->step_id + ":" + prod_list[0].primitive_port + "->" +
                                      cons_list[0].step->step_id + ":" + cons_list[0].primitive_port;
                if (stream_processed.count(conn_key) > 0) {
                    spdlog::debug("[Scheduler] Skipping connection {} -> {} (already handled as stream)",
                                 prod_list[0].step->step_id, cons_list[0].step->step_id);
                    continue;
                }
            }

            // Port transfers method: rpc is declared at either end and stream tunnels are not built.
            // The connected data removes the blob/RCC channel (producer add_return_blob, consumer route)
            // signals/depends_on relies on the edge of the index get_blob collection, see input_blobs collection.
            // stream, default, does not state that method's established language behaviour remains unchanged.
            {
                bool any_rpc = false;
                for (auto& pi : prod_list) {
                    if (port_method_of(pi.step->action, true, pi.primitive_port) == "rpc") {
                        any_rpc = true;
                        break;
                    }
                }
                if (!any_rpc) {
                    for (auto& ci : cons_list) {
                        if (port_method_of(ci.step->action, false, ci.primitive_port) == "rpc") {
                            any_rpc = true;
                            break;
                        }
                    }
                }
                if (any_rpc) {
                    // rpc does not connect to a stream tunnel, but does "consumer input port → producer output port"
                    // Matches into consumer __blob_routes for running period blob port map.
                    // key is the consumer input port name, value is the producer step_id and the output port name.
                    // That's how it works. get_blob(port=<, my input port, >).
                    // source_port=< producer output port > is translated and rematched.
                    // step_id is named in the same space as the sess.steps key during run-time, so you can cross-compile the / running boundary.
                    for (auto& cons_info : cons_list) {
                        for (auto& prod_info : prod_list) {
                            nlohmann::json route;
                            route["from_step"] = prod_info.step->step_id;
                            route["from_port"] = prod_info.primitive_port;
                            cons_info.step->params["__blob_routes"][cons_info.primitive_port] = route;
                        }
                    }
                    spdlog::info("[Scheduler] Connection var '{}' is rpc, skipped stream tunnel "
                                 "(data flows via blob/RPC dependency channel, routes recorded)", var_name);
                    continue;
                }
            }

            std::string topic = session_id + "/" + var_name;

            // Configure Consumers
            for (auto& cons_info : cons_list) {
                auto* consumer_step = cons_info.step;
                nlohmann::json conf_j;
                conf_j["type"] = "websocket"; // Default use WebSocket/Zenoh
                conf_j["topic"] = topic; conf_j["server"] = true;
                // Direction mark: Worker side therefore decides whether to declare subscriber or publisher.
                // There's no need for the server sign to reverse -- the semantics are too vague.
                conf_j["direction"] = "input";

                // Optimization: shared memory at the same node.
                //
                // The conditions on the side of the producer** must be consistent word for word**, otherwise both ends will judge the type of tunnel
                // Fork: Cons_list. size()=1, so "1 Producer + 2
                // When consumers were marked as SHM, producers were still WEBSOCKET.
                // Once the SHM actually works, it's not right for both of us, and it's all gone.
                //
                // And ring buffers are set up only for single-producer (SPSC), so they have to be required here as well.
                // cons_list.size()==1; multi-consumer returns to Zenoh (which naturally supports fans).
                if (!has_dynamic_stream_replicas(*prod_list[0].step) && !has_dynamic_stream_replicas(*consumer_step) &&
                    prod_list.size() == 1 && cons_list.size() == 1 &&
                    prod_list[0].step->assigned_uid == consumer_step->assigned_uid && !prod_list[0].step->re_auction && !consumer_step->re_auction) {
                    conf_j["type"] = "shm"; conf_j["ip"] = "127.0.0.1";
                }
                // key Add orientation prefix. __tunnels is a single JSON object with port name only
                // Only in the direction: the subscripts for outputs and inputs under the array method start with "0".
                // Without prefixes, two tunnels, both received and sent, will be covered by each other on the same key.
                // This step will be silently lost a stream in one direction.
                // The real port name is saved for primitive_port, and Worker side is returned to the primitive accordingly.
                conf_j["primitive_port"] = cons_info.primitive_port;
                if (prod_list.size() == 1)
                    conf_j["__stream_source"] = {prod_list.front().step->step_id, prod_list.front().primitive_port};
                conf_j["__consumer_id"] = consumer_step->uuids.s_uid;
                consumer_step->params["__tunnels"]["in:" + cons_info.primitive_port] = conf_j;
            }

            // Configure producers
            for (auto& prod_info : prod_list) {
                auto* producer_step = prod_info.step;
                r2r::DataTunnelConfig p_conf;
                p_conf.type = r2r::TunnelType::WEBSOCKET; p_conf.topic = topic; p_conf.is_server = false;

                for (auto& cons_info : cons_list) {
                    auto* consumer_step = cons_info.step;
                    if (producer_step->assigned_uid != consumer_step->assigned_uid) p_conf.fanout_targets.push_back({"zenoh-routed", 0});
                    else p_conf.fanout_targets.push_back({"local", 0});
                }

                nlohmann::json p_conf_j;
                p_conf_j["type"] = "websocket"; p_conf_j["topic"] = p_conf.topic; p_conf_j["server"] = p_conf.is_server;
                // Direction mark: Worker side decides accordingly to declare publisher or subscriber
                p_conf_j["direction"] = "output";
                p_conf_j["__expected_consumers"] = nlohmann::json::array();
                for (const auto& cons_info : cons_list)
                    p_conf_j["__expected_consumers"].push_back(cons_info.step->uuids.s_uid);

                if (!p_conf.fanout_targets.empty()) {
                    nlohmann::json targets_json = nlohmann::json::array();
                    for(auto& t : p_conf.fanout_targets) {
                        nlohmann::json obj; obj["ip"] = t.ip; obj["port"] = t.port; targets_json.push_back(obj);
                    }
                    p_conf_j["targets"] = targets_json;
                }

                // Sharing memory optimization logic
                if (!has_dynamic_stream_replicas(*producer_step) && !has_dynamic_stream_replicas(*cons_list[0].step) &&
                    cons_list.size() == 1 && prod_list.size() == 1 && producer_step->assigned_uid == cons_list[0].step->assigned_uid && !producer_step->re_auction && !cons_list[0].step->re_auction) {
                    p_conf_j["type"] = "shm";
                    p_conf_j["__target_step_uid"] = cons_list[0].step->uuids.s_uid;
                    p_conf_j["__target_step_logic_id"] = cons_list[0].step->step_id;
                }

                // Idem: key plus "out:" prefix to avoid collision with input side.
                p_conf_j["primitive_port"] = prod_info.primitive_port;
                producer_step->params["__tunnels"]["out:" + prod_info.primitive_port] = p_conf_j;
            }
        }
    }

    if(foreach_stage) {
        // Resident owners outlive individual scope compilations. Session topics
        // keep their stream bindings stable when new consumers are activated.
        for(auto& step:steps) {
            for(const auto* direction:{"inputs","outputs"}) {
                const auto& io=std::string(direction)=="inputs"?step.inputs:step.outputs;
                const bool input=std::string(direction)=="inputs";
                auto bind=[&](const std::string& port,const std::string& variable) {
                    if(input && port=="goal" && step.params.contains("__foreach_goal")) {
                        step.params["__tunnels"].erase("in:goal");
                        return true;
                    }
                    if(port_method_of(step.action,!input,port)!="stream") {
                        if(session_info.arbitration_managed)return true;
                        spdlog::error("foreach v1 requires Stream ports");return false;
                    }
                    step.params["__tunnels"][(input?"in:":"out:")+port]={
                        {"type","websocket"},{"topic",session_id+"/"+variable},
                        {"direction",input?"input":"output"},{"primitive_port",port},{"server",input}};
                    return true;
                };
                if(io.is_object()) {
                    for(auto it=io.begin();it!=io.end();++it)
                        if(!bind(it.key(),it.value().get<std::string>()))return {};
                } else if(session_info.arbitration_managed && io.is_array()) {
                    for(size_t i=0;i<io.size();++i) {
                        const auto& item=io[i];
                        const auto port=item.is_object()?item.value("port",std::to_string(i)):std::to_string(i);
                        const auto variable=item.is_object()?item.value("var",item.value("variable",std::string())):item.get<std::string>();
                        if(!bind(port,variable))return {};
                    }
                }
            }
        }
    }
    if(plan.contains("__io")) {
        for(auto& step:steps)for(const auto* direction:{"inputs","outputs"}) {
            const bool input=std::string(direction)=="inputs";const auto& io=input?step.inputs:step.outputs;
            auto bind=[&](const std::string& port,const std::string& variable) {
                for(const auto* exposed_direction:{"inputs","outputs"})for(const auto& exposed:plan["__io"].at(exposed_direction).items()) {
                    const auto& def=exposed.value();if(def.contains("target") || def.value("binding",exposed.key())!=variable)continue;
                    if(port_method_of(step.action,!input,port)!="stream")throw std::invalid_argument("public IO binding requires a stream port");
                    auto spec=catalog_->describe(step.action);
                    if(spec)for(const auto& declared:input?spec->inputs:spec->outputs)if(declared.name==port && r2r::core::normalize_type_name(declared.type).full!=r2r::core::normalize_type_name(def.at("type").get<std::string>()).full)throw std::invalid_argument("public IO binding type mismatch");
                    step.params["__tunnels"][(input?"in:":"out:")+port]={{"type","websocket"},{"topic",session_id+"/"+variable},{"direction",input?"input":"output"},{"primitive_port",port},{"server",input}};
                }
            };
            if(io.is_object())for(const auto& value:io.items())bind(value.key(),value.value().get<std::string>());
            else if(io.is_array())for(size_t i=0;i<io.size();++i){const auto& value=io[i];bind(value.is_object()?value.value("port",std::to_string(i)):std::to_string(i),value.is_object()?value.value("var",value.value("variable",std::string())):value.get<std::string>());}
        }
    }
    // ---Pass 5: Generation Unit ---
    // Debug: Output __tunnels Configuration
    for (const auto& step : steps) {
        if (step.params.contains("__tunnels")) {
            spdlog::info("[Scheduler] Step '{}' __tunnels config: {}", step.step_id, step.params["__tunnels"].dump());
        }
    }

    for (const auto& step : steps) {
        r2r::proto::DistributedTaskUnit unit;
        unit.set_task_session_id(session_id);
        unit.set_step_uuid(step.step_id);
        unit.set_primitive_name(step.action);

        // cpu_cores and cpu_exclude inject into params (use __ prefix to avoid conflict)
        nlohmann::json params_with_cores = step.params;
        if(debug_session) {
            params_with_cores["__definition_id"]=step.params.value("__definition_id",step.logic_step_id);
            params_with_cores["__debug_trace"]=true;
            {std::lock_guard<std::mutex> lock(tasks_mutex_);
             params_with_cores["__debug_capture_inputs"]=debug_capture_inputs_.count(session_id)>0;
             params_with_cores["__debug_capture_blobs"]=debug_capture_blobs_.count(session_id)>0;}
        }
        params_with_cores.erase(distributed_results_key);
        params_with_cores.erase(coordinated_graph_key);
        if (session_info.distributed_results) params_with_cores[distributed_results_key] = true;
        if (session_info.coordinated_graph) params_with_cores[coordinated_graph_key] = true;
        if(dynamic_stage && !step.is_background && step.assigned_uid!=session_info.coordinator_uid) {
            params_with_cores["__dynamic_remote_v1"]=true;
            params_with_cores[distributed_results_key]=true;
            params_with_cores[coordinated_graph_key]=true;
        }
        if (!step.cpu_cores.empty()) {
            params_with_cores["__cpu_cores"] = step.cpu_cores;
        }
        if (!step.cpu_exclude.empty()) {
            params_with_cores["__cpu_exclude"] = step.cpu_exclude;
        }
        if (step.emits.is_object() && !step.emits.empty())
            params_with_cores["__port_mappings__"]["emits"] = step.emits;
        if (step.signals.is_object() && !step.signals.empty())
            params_with_cores["__port_mappings__"]["signals"] = step.signals;
        if (is_task_control(step.action)) params_with_cores["__control_action"] = step.action;
        params_with_cores["__background"] = step.is_background;
        params_with_cores["__task_name"] = task_name;
        if (step.is_race_mode || step.re_auction) {
            if(step.is_background || step.params.contains("__devices") || is_task_control(step.action)) {
                if(failure_reason)*failure_reason="race/re_auction requires a finite primitive without device grants";
                return {};
            }
            params_with_cores["__coordinator_terminal_v2"]=true;
            params_with_cores["__stop_confirmation"]="return";
            params_with_cores["__execution_id"]=step.uuids.start_uid;
            if(step.assigned_uid!=session_info.coordinator_uid) {
                const auto probe=task_rpc(*transport_,context_.manifest().uuid,step.assigned_uid,{{"op","dynamic_probe"},{"session_id",session_id}});
                if(!probe.success || probe.data.value("dynamic_execution",0)<2) {if(failure_reason)*failure_reason="executor lacks activation protocol v2";return {};}
                params_with_cores["__executor_incarnation"]=probe.data.at("incarnation");
                params_with_cores["__dynamic_remote_v1"]=true;
            }
        }
        if (step.is_race_mode) {
            params_with_cores["__race_winner"] = step.race_shared_success_uid;
            session_info.races[step.race_shared_success_uid].members.insert(step.step_id);
        }
        unit.set_params_json(params_with_cores.dump());

        unit.set_emit_success_uuid(step.uuids.s_uid);
        unit.set_emit_fail_uuid(step.uuids.f_uid);
        unit.set_emit_start_uuid(step.uuids.start_uid);

        for (const auto& uid : step.direct_wait_uuids) unit.add_wait_for_uuids(uid);


        bool is_loop_follower = (step.params.contains("_loop_index") && step.params["_loop_index"].get<int>() > 0);

        // Complex logic depends on resolution.
        if (!is_loop_follower && !step.dependency_expr.is_boolean()) {
            std::function<nlohmann::json(const nlohmann::json&)> resolve = [&](const nlohmann::json& n) -> nlohmann::json {
                // depends_on of all forms is ultimately analyzed by the function:
                // Naked string, array (compiled as {"and":[...]}), and/or/not Logical tree,
                // {step:, delay_ms:} leaves. So the background extrapolation just falls here.
                // It can be established under any built-in dependency conditions.
                auto resolve_uuid_str = [&](const std::string& key) -> std::string {
                    // Visible .START suffix: highest priority, maintenance of existing behaviour
                    if (key.size() > 6 && key.substr(key.size() - 6) == ".START") {
                        std::string raw_id = key.substr(0, key.size() - 6);
                        if (symbol_table.count(raw_id) && !symbol_table[raw_id].empty()) {
                            return symbol_table[raw_id].back().start_uid;
                        }
                    }
                    if (symbol_table.count(key) && !symbol_table[key].empty()) {
                        // background: The start_uid (" has initiated ") has been analysed.
                        // The permanent steps will not be "completed" before it's needed downstream.
                        // Fluid pipelines degrade into serials - for historical pub/sub, the receipt of 0 bars.
                        if (background_step_ids.count(key)) {
                            spdlog::debug("[Compiler] 依赖 '{}' 为 background，解析到 START", key);
                            return symbol_table[key].back().start_uid;
                        }
                        return symbol_table[key].back().s_uid;
                    }
                    const auto dot = key.find('.');
                    if (dot != std::string::npos && symbol_table.count(key.substr(0, dot)))
                        return task_signal_key(session_id, key);
                    for (const auto& source : steps) if (source.emits.is_object())
                        for (const auto& mapping : source.emits.items())
                            if (mapping.value() == key) return task_signal_key(session_id, key);
                    return key;
                };

                if (n.is_string()) {
                    return resolve_uuid_str(n.get<std::string>());
                }

                if (n.is_object()) {
                    std::string target_key = "";
                    bool is_leaf = false;
                    if (n.contains("step")) { target_key = n["step"].get<std::string>(); is_leaf = true; }
                    else if (n.contains("signal")) { target_key = n["signal"].get<std::string>(); is_leaf = true; }

                    if (is_leaf) {
                        std::string uuid = resolve_uuid_str(target_key);
                        if (n.contains("delay_ms")) {
                            int d = n["delay_ms"].get<int>();
                            if (d > 0) (*unit.mutable_signal_delays_ms())[uuid] = d;
                        }
                        return uuid;
                    }

                    nlohmann::json o = nlohmann::json::object();
                    for (auto& [k, v] : n.items()) {
                        if (k=="and"||k=="or") { o[k]=nlohmann::json::array(); for(const auto& c:v) o[k].push_back(resolve(c)); }
                        else if (k=="not") o[k]=resolve(v);
                        else if (k=="step" || k=="signal") return resolve(v);
                        else return v;
                    }
                    return o;
                }

                if (n.is_array()) {
                    nlohmann::json o; o["and"]=nlohmann::json::array();
                    for(const auto& i:n) o["and"].push_back(resolve(i)); return o;
                }
                return n;
            };

            nlohmann::json resolved = resolve(step.dependency_expr);
            nlohmann::json p = nlohmann::json::parse(unit.params_json());
            p["__logic"] = resolved;
            unit.set_params_json(p.dump());

            std::set<std::string> sigs; extract_signals(resolved, sigs);
            for (const auto& s : sigs) unit.add_wait_for_uuids(s);
        }

        // Normal task dispatch must only register steps. A verified start RPC
        // releases this shared gate once all participant plans are installed.
        // Foreach stages have their own orchestration and must not be gated.
        if (!foreach_stage) unit.add_wait_for_uuids(session_id + "_START");

        session_info.steps[step.step_id].last_unit = unit;
        session_info.steps[step.step_id].is_background = step.is_background;
        session_info.steps[step.step_id].dynamic_remote = params_with_cores.value("__dynamic_remote_v1",false);
        distribution_map[step.assigned_uid].push_back(unit);
    }

    // Sets the end condition (without a successful downstream step to be considered an end signal for Session)
    for (const auto& [step_id, info] : session_info.steps) {
        if (session_info.coordinated_graph || info.downstream_step_ids.empty()) {
            // background step not to act as a termination signal: a resident service will not take the initiative of " to complete the ".
            // If you count it, the session will wait until it's out of time.
            if (info.is_background) {
                spdlog::info("[Compiler] 步骤 '{}' 为 background，不计入会话终止条件", step_id);
                continue;
            }
            std::string succ_uuid = info.last_unit.emit_success_uuid();
            auto p = nlohmann::json::parse(info.last_unit.params_json());
            if (p.contains("__race_winner")) succ_uuid = p["__race_winner"].get<std::string>();
            session_info.pending_terminal_signals.insert(succ_uuid);
            session_info.has_terminal_conditions = true;
        }
    }

    // A local catalog cannot attest a remote primitive implementation. Keep the
    // first content-locked execution path local instead of guessing compatibility.
    if (!locked_flow_ref.is_null()) for (const auto& step : steps) {
        if (step.assigned_uid != context_.manifest().uuid) {
            spdlog::error("Flow lock v1 requires local execution; remote contracts are not verified"); return {};
        }
    }

    // v1 observes local sources only; reject instead of presenting remote data as complete.
    for (const auto& source : managed_sources) {
        std::set<std::string> participants{source["coordinator_step_id"].get<std::string>()};
        for (const auto& item : source["steps"]) {
            participants.insert(item["step_id"].get<std::string>());
            if (item.contains("milestone")) participants.insert(item["milestone"].get<std::string>());
        }
        for (const auto& step : steps) if (participants.count(step.step_id) && step.assigned_uid != context_.manifest().uuid) {
            spdlog::error("Managed observation participants must execute locally"); return {};
        }
    }

    // Collects compiled results (distributed information) for sending COMPILATION_COMPLETED events
    // This is LLM's key data for learning about dispatch strategies: which steps are assigned to which nodes, and the basis for scoring.
    nlohmann::json compilation_result = nlohmann::json::array();
    for (const auto& step : steps) {
        nlohmann::json alloc;
        alloc["step_id"] = step.step_id;
        alloc["action"] = step.action;
        alloc["assigned_node"] = step.assigned_uid;
        if(debug_session) {
            alloc["definition_id"]=step.params.value("__definition_id",step.logic_step_id);
            alloc["params"]=step.params;alloc["dependencies"]=step.dependency_expr;
        }
        for(const auto* key:{"__flow_interface","__flow_members","__parent_step_id","__flow_hidden"})if(step.params.contains(key))alloc[key]=step.params[key];
        if(step.params.contains("service"))alloc["service"]=step.params["service"];
        if(step.params.contains("__activation"))alloc["activation"]=step.params["__activation"];
        if (!locked_flow_ref.is_null()) {
            auto spec = catalog_ ? catalog_->describe(step.action) : std::nullopt;
            alloc["contract_sha256"] = spec ? nlohmann::json(flow_digest(flow_contract(spec->to_json()))) : nlohmann::json();
            alloc["environment"] = spec ? spec->environment : "";
            alloc["source_digest"] = nullptr;
            alloc["model_revision"] = nullptr;
            alloc["binding_stage"] = "planned_assignment";
        }
        for (const auto& source : managed_sources)
            if (source["coordinator_step_id"] == step.step_id) alloc["business_source"] = source;
        if(step.params.contains("__foreach_goal")) {
            const auto& g=step.params["__foreach_goal"];
            alloc["foreach"]={{"group_id",g["group_id"]},{"batch_id",g["batch_id"]},{"item_index",g["item_index"]}};
        }
        if (step.action == "R2R.VLM.Milestone") {
            alloc["logical_step_id"] = step.params.value("logical_step_id", step.step_id);
            alloc["phase"] = "milestone";
        } else if (has_milestone && step.step_id.rfind("__ms_action_", 0) == 0) {
            alloc["logical_step_id"] = step.step_id.substr(std::string("__ms_action_").size());
            alloc["phase"] = "action";
        }
        // TODO: Current auction_task returns only winning_score, not alternative nodes and scoring details
        // If complete bid information (alternatives / score_breakdown) is required, it will need to be modified
        // Return value of auction_task or record intermediate results in compile_dag
        compilation_result.push_back(alloc);
    }
    session_info.compilation_result = compilation_result;

    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        if(foreach_stage && (!active_sessions_.count(session_id) || (!subgraph_stage && !active_sessions_[session_id].foreach_managed))) return {};
        if (cancel_epoch_.load() != compile_cancel_epoch || closed_sessions_.count(session_id)) {
            if (failure_reason) *failure_reason = "Task cancelled during DAG compilation";
            return {};
        }
        if(foreach_stage && (previous_session.arbitration_managed || subgraph_stage)) {
            // Executions can settle while the compiler allocates new leaves.
            // Merge the live state so a nested compile cannot resurrect an
            // excluded branch or a completed parent's terminal signal.
            const auto& live=active_sessions_.at(session_id);
            session_info.distributed_results |= live.distributed_results;
            for(const auto& [id,info]:live.steps)session_info.steps[id]=info;
            for(const auto& [group,race]:live.races)session_info.races[group]=race;
            session_info.impossible_signals.insert(live.impossible_signals.begin(),live.impossible_signals.end());
            session_info.composition_activations=live.composition_activations;
            if(subgraph_stage) {
                session_info.pending_terminal_signals=live.pending_terminal_signals;
                session_info.has_terminal_conditions = live.has_terminal_conditions;
            }
        }
        active_sessions_[session_id] = session_info;
    }

    if (task_control_) for (const auto& [node, units] : distribution_map)
        for (const auto& unit : units) task_control_->register_step(session_id, unit.step_uuid(), nlohmann::json::parse(unit.params_json()));

    if(task_control_)for(const auto& [node,units]:distribution_map)for(const auto& unit:units) {
        const auto params=nlohmann::json::parse(unit.params_json());
        if(params.contains("__replica_policy")) {
            task_control_->replicas().configure(session_id,unit.step_uuid(),params["__replica_policy"]);
            checkpoint_replica_context(session_id,unit.step_uuid());
        }
    }

    // Compile signal links
    if (context_.signal_router()) {
        try {
            SignalCompiler compiler;
            compiler.compile_signals(plan, session_id, *context_.signal_router());
            spdlog::info("[Compiler] Signal compilation complete for session {}", session_id);
        } catch (const std::exception& e) {
            spdlog::error("[Compiler] Signal compilation failed: {}", e.what());
        }
    }

    return distribution_map;
}

// =============================================================================
// [ Runtime ] Task Execution Portal (Coordinator)
// =============================================================================

// 1. Perform registered jobs (Named Exchange)
// [New] Supports the introduction of runtime_params, which will overwrite the default parameters in the task definition
bool TaskScheduler::execute_task(const std::string& task_name, const nlohmann::json& runtime_params,
                                 std::string* started_session) {
    auto plan=registry_->get_plan(task_name);
    if(!plan) {spdlog::error("[Scheduler] Task definition not found: {}",task_name);return false;}
    return execute_named_plan(*plan,task_name,runtime_params,started_session);
}

bool TaskScheduler::execute_named_plan(const nlohmann::json& plan,const std::string& task_name,
                                       const nlohmann::json& runtime_params,std::string* started_session,
                                       const nlohmann::json& debug,const nlohmann::json& launch) {
    if (!accepting_.load()) {
        spdlog::warn("[Scheduler] 拒绝 execute_task '{}'：工程重载中，暂不接受新任务", task_name);
        return false;
    }
    cancel_token_.store(false);
    if (!debug.is_null()) SessionDebugger::validate(debug);
    std::string session_id = launch.is_object() && launch.contains("session_id") ? launch.at("session_id").get<std::string>() : "sess_" + generate_uuid();
    if (started_session) *started_session = session_id;
    if (!debug.is_null()) {
        // Full capture and content hashing are exclusively debug-mode costs.
        TaskEvent created;created.session_id=session_id;created.task_name=task_name;
        created.status="SESSION_CREATED";created.timestamp_us=context_.time().get_time_us();
        const auto definition_bytes=plan.dump();r2r::transport::StreamSha256 definition_hash;
        definition_hash.update(definition_bytes.data(),definition_bytes.size());
        created.result={{"plan_digest",definition_hash.finalize()},{"digest_format","sha256-json-sorted-keys"},{"plan",plan},{"params",runtime_params},{"launch",launch},{"debug",debug}};
        emit_event(created);
        auto controller=std::make_shared<SessionDebugger>(debug);
        { std::lock_guard<std::mutex> lock(tasks_mutex_); debug_sessions_[session_id]=controller; ++debug_session_count_;
          if(debug.value("capture_inputs",false)) debug_capture_inputs_.insert(session_id);
          if(debug.value("capture_blobs",false)) debug_capture_blobs_.insert(session_id); }
        debug_report(session_id,controller);
    }
    log_banner("SESSION START: " + session_id + " | Task: " + task_name, '#');

    // Get Plan
    try {prepare_task_io(session_id,plan);}catch(const std::exception& e){emit_session_failure(session_id,task_name,e.what());return false;}
    const auto* plan_opt = &plan;

    if(has_foreach(*plan_opt) && plan_opt->contains("metadata") && (*plan_opt)["metadata"].is_object() &&
       ((*plan_opt)["metadata"].contains("flow_ref") || (*plan_opt)["metadata"].contains("flow_lock"))) {
        emit_session_failure(session_id, task_name, "Flow lock v1 does not support foreach"); return false;
    }
    if(has_arbitration(*plan_opt))return start_arbitration(*plan_opt,task_name,session_id,runtime_params);
    if(has_foreach(*plan_opt))return start_foreach(*plan_opt,task_name,session_id,runtime_params);
    // 1. compiles DAG and gets distribution map ( into runtime_params)
    std::string compile_failure;
    auto dist_map = compile_dag(*plan_opt, task_name, session_id, runtime_params, false, &compile_failure);
    if (dist_map.empty()) {
        spdlog::error("[Scheduler] Compile failed.");
        // Before the failure of the compilation period, it was completely invisible to the outside world: the project_plan has returned to "sented for execution" and it is not possible to do so.
        // There's no real reason why you didn't run. There's no bid.
        // This is the path.
        emit_session_failure(session_id, task_name,
                            compile_failure.empty() ?
                            "DAG 编译或竞标失败：没有节点满足步骤的 requirements，或计划里的角色无法匹配到任何节点"
                            : compile_failure);
        return false;
    }

    // A graph-v2 executor can still predate trace support. Probe debug peers
    // before any dispatch or preload so partial observability fails explicitly.
    if(!debug.is_null())for(const auto& [uid,units]:dist_map) {
        if(uid==context_.manifest().uuid)continue;
        const auto capability=task_rpc(*transport_,context_.manifest().uuid,uid,
            {{"op","debug_probe"},{"session_id",session_id},{"step_id",""}});
        if(!capability.success || !capability.data.is_object() || capability.data.value("session_debug",0)!=1) {
            emit_session_failure(session_id,task_name,"Executor does not support session debug v1: "+uid);
            return false;
        }
    }

    // Sending compiled events: record distribution results for LLM to learn dispatch strategy
    {
        TaskEvent e;
        e.session_id = session_id;
        e.task_name = task_name;
        e.node_uid = context_.manifest().uuid;
        e.status = "COMPILATION_COMPLETED";
        e.error_class = ErrorClass::None;
        e.timestamp_us = context_.time().get_time_us();

        // Read compiled results from active_sessions_
        nlohmann::json compilation_result;
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            if (active_sessions_.count(session_id)) {
                compilation_result = active_sessions_[session_id].compilation_result;
                    e.flow_ref = active_sessions_[session_id].flow_ref;
            }
        }
        e.result = compilation_result;
        emit_event(e);
    }

    // 2. preload primitive (if preload is configured)
    // Waiting for the model to be loaded before sending a task
    // Only preload steps assigned to this node
    std::string my_uid = context_.manifest().uuid;
    if (dist_map.count(my_uid) && r2r::core::PythonProcessPool::instance().is_initialized()) {
        std::map<std::string, nlohmann::json> preload_tasks;  // primitive_id -> compiled step params

        // Collection of preloaded primitive(s)
        for (const auto& unit : dist_map[my_uid]) {
            try {
                nlohmann::json params = nlohmann::json::parse(unit.params_json());
                if (params.contains("__preload")) {
                    std::string primitive_id = unit.primitive_name();

                    // Same Primitive_id preloads only once
                    if (!preload_tasks.count(primitive_id)) {
                        preload_tasks[primitive_id] = params;
                    }
                }
            } catch (...) {
                // Parsing failed, skipping preloading of this step
            }
        }

        // Execute preloading
        if (!preload_tasks.empty()) {
            spdlog::info("[Scheduler] 预加载 {} 个原语", preload_tasks.size());

            for (const auto& [primitive_id, preload] : preload_tasks) {
                auto cpu = CpuAffinityPolicy::parse(preload, "__");
                const auto& init_config = preload.at("__preload");
                auto start_time = std::chrono::steady_clock::now();
                auto result = r2r::core::PythonProcessPool::instance().preload_primitive(
                    primitive_id, init_config, primitive_environment(primitive_id), cpu.cores, cpu.excluded
                );
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start_time
                ).count();

                if (result.success) {
                    spdlog::info("[Scheduler] ✓ 预加载成功: {} (耗时 {}ms)",
                                 primitive_id, elapsed);
                } else {
                    spdlog::warn("[Scheduler] ✗ 预加载失败: {} - {}",
                                 primitive_id, result.message);
                    // Preloading failed without blocking task execution and reloading is attempted while running
                }
            }
        }
    }

    bool all_accepted = true;
    std::string dispatch_error;

    // Distribution plan to nodes
    // Build step map information: signal UUID-> (step ID, executive node)
    nlohmann::json step_map = nlohmann::json::object();
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        if (active_sessions_.count(session_id)) {
            const auto& sess = active_sessions_[session_id];
            spdlog::info("[Scheduler] Building step_map: session has {} steps", sess.steps.size());
            for (const auto& [step_id, step_info] : sess.steps) {
                spdlog::info("[Scheduler]   step '{}': node={}, emit_success={}, emit_start={}",
                           step_id, step_info.current_node_uid,
                           step_info.last_unit.emit_success_uuid(),
                           step_info.last_unit.emit_start_uuid());
                if (!step_info.last_unit.emit_success_uuid().empty()) {
                    nlohmann::json step_data;
                    step_data["step_id"] = step_id;
                    step_data["node"] = step_info.current_node_uid;
                    step_map[step_info.last_unit.emit_success_uuid()] = step_data;
                }
                if (!step_info.last_unit.emit_start_uuid().empty()) {
                    nlohmann::json step_data;
                    step_data["step_id"] = step_id;
                    step_data["node"] = step_info.current_node_uid;
                    step_map[step_info.last_unit.emit_start_uuid()] = step_data;
                }
            }
            spdlog::info("[Scheduler] Built step_map with {} entries", step_map.size());
        } else {
            spdlog::warn("[Scheduler] Session {} not found in active_sessions_", session_id);
        }
    }

    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(session_id);
        if(session==active_sessions_.end())return false;
        for(const auto& [node,units]:dist_map)for(const auto& unit:units)
            session->second.steps.at(unit.step_uuid()).dispatch_attempted=true;
    }
    for (const auto& [uid, units] : dist_map) {
        spdlog::info("[Scheduler] Dispatching {} units to Node {}", units.size(), uid);
        if (uid == my_uid) {
            if (!handle_dispatch(session_id, my_uid, units, step_map)) {
                all_accepted = false;
                dispatch_error = "本地节点拒绝了计划派发";
            }
        } else {
            auto peers = transport_->get_peers();
            auto it = std::find_if(peers.begin(), peers.end(), [&](const auto& p){ return p.uuid == uid; });
            if (it != peers.end()) {
                if (!transport_->dispatch_plan(it->uuid, session_id, my_uid, units, step_map)) {
                    all_accepted = false;
                    dispatch_error = dispatch_error_detail(uid, units.front());
                }
            } else {
                spdlog::error("Node {} not found.", uid);
                all_accepted = false;
                dispatch_error = "节点 " + uid + " 不在 peer 列表中（已掉线？）";
            }
        }
    }

    if (!all_accepted) {
        emit_session_failure(session_id, task_name, dispatch_error);
        return false;
    }

    if (!start_distributed_session(session_id, dist_map)) {
        emit_session_failure(session_id, task_name, "启动确认失败或超时");
        return false;
    }
    return true;
}

// 2. Implementation of dynamic mandates (Ad-hoc Implementation)
// [New] Directly into the JSON program, without pre-registration, also supports runtime_params
bool TaskScheduler::execute_dynamic_task(const nlohmann::json& plan_json, const nlohmann::json& runtime_params, std::string* started_session) {
    if (!accepting_.load()) {
        spdlog::warn("[Scheduler] 拒绝 inject_plan：工程重载中，暂不接受新任务");
        return false;
    }
    cancel_token_.store(false);
    std::string session_id = "sess_dyn_" + generate_uuid().substr(0, 8);
    if(started_session) *started_session=session_id;
    // Display names must not mutate content-addressed author plans.
    std::string task_name = plan_json.contains("operations")
        ? plan_json.value("id", std::string("OperationTask")) : "DynamicTask";
    if (plan_json.contains("name")) task_name = plan_json["name"].get<std::string>();

    // LLM Planning Layer Field (optional): sidecar plugs in the user NL original + planning chain ID
    // plan.metadata, this is an overture, no explanation, no verification -- no imposition on other calls.
    // (YAML task /execute_task) abides by this agreement, and default is empty string.
    std::string task_description;
    std::string context_id;
    if (plan_json.contains("metadata") && plan_json["metadata"].is_object()) {
        const auto& meta = plan_json["metadata"];
        task_description = meta.value("description", "");
        context_id = meta.value("context_id", "");
    }

    log_banner("SESSION START (Dynamic): " + session_id + " | Task: " + task_name, '#');

    if(has_foreach(plan_json) && plan_json.contains("metadata") && plan_json["metadata"].is_object() &&
       (plan_json["metadata"].contains("flow_ref") || plan_json["metadata"].contains("flow_lock"))) {
        emit_session_failure(session_id, task_name, "Flow lock v1 does not support foreach"); return false;
    }
    try {prepare_task_io(session_id,plan_json);}catch(const std::exception& e){emit_session_failure(session_id,task_name,e.what());return false;}
    if(has_arbitration(plan_json))return start_arbitration(plan_json,task_name,session_id,runtime_params);
    if(has_foreach(plan_json))return start_foreach(plan_json,task_name,session_id,runtime_params);
    // Directly compile incoming JSON projects
    std::string compile_failure;
    auto dist_map = compile_dag(plan_json, task_name, session_id, runtime_params, false, &compile_failure);
    if (dist_map.empty()) {
        spdlog::error("[Scheduler] Dynamic Compile failed.");
        // This path is particularly tight: inject_plan is going to go to it, which is the portal to the LLM subtask plan.
        // If there are no incidents, the model will wait for a non-attainable result after it has been sent for execution.
        emit_session_failure(session_id, task_name,
                            compile_failure.empty() ?
                            "DAG 编译或竞标失败：没有节点满足步骤的 requirements，或计划里的角色无法匹配到任何节点"
                            : compile_failure);
        return false;
    }

    // Sending compiled events: record distribution results for LLM to learn dispatch strategy
    {
        TaskEvent e;
        e.session_id = session_id;
        e.task_name = task_name;
        e.node_uid = context_.manifest().uuid;
        e.status = "COMPILATION_COMPLETED";
        e.error_class = ErrorClass::None;
        e.timestamp_us = context_.time().get_time_us();
        e.task_description = task_description;
        e.context_id = context_id;

        // Read compiled results from active_sessions_
        nlohmann::json compilation_result;
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            if (active_sessions_.count(session_id)) {
                compilation_result = active_sessions_[session_id].compilation_result;
                    e.flow_ref = active_sessions_[session_id].flow_ref;
            }
        }
        e.result = compilation_result;
        emit_event(e);
    }

    // Preload primitive (if configured)
    std::string my_uid = context_.manifest().uuid;
    if (dist_map.count(my_uid) && r2r::core::PythonProcessPool::instance().is_initialized()) {
        std::map<std::string, nlohmann::json> preload_tasks;

        for (const auto& unit : dist_map[my_uid]) {
            try {
                nlohmann::json params = nlohmann::json::parse(unit.params_json());
                if (params.contains("__preload")) {
                    std::string primitive_id = unit.primitive_name();
                    if (!preload_tasks.count(primitive_id)) {
                        preload_tasks[primitive_id] = params;
                    }
                }
            } catch (...) {}
        }

        if (!preload_tasks.empty()) {
            spdlog::info("[Scheduler] 预加载 {} 个原语", preload_tasks.size());
            for (const auto& [primitive_id, preload] : preload_tasks) {
                auto cpu = CpuAffinityPolicy::parse(preload, "__");
                const auto& init_config = preload.at("__preload");
                auto start_time = std::chrono::steady_clock::now();
                auto result = r2r::core::PythonProcessPool::instance().preload_primitive(
                    primitive_id, init_config, primitive_environment(primitive_id), cpu.cores, cpu.excluded
                );
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start_time
                ).count();

                if (result.success) {
                    spdlog::info("[Scheduler] ✓ 预加载成功: {} (耗时 {}ms)",
                                 primitive_id, elapsed);
                } else {
                    spdlog::warn("[Scheduler] ✗ 预加载失败: {} - {}",
                                 primitive_id, result.message);
                }
            }
        }
    }

    bool all_accepted = true;
    std::string dispatch_error;

    // Build step map information: signal UUID-> (step ID, executive node)
    nlohmann::json step_map = nlohmann::json::object();
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        if (active_sessions_.count(session_id)) {
            const auto& sess = active_sessions_[session_id];
            spdlog::info("[Scheduler] Building step_map: session has {} steps", sess.steps.size());
            for (const auto& [step_id, step_info] : sess.steps) {
                spdlog::info("[Scheduler]   step '{}': node={}, emit_success={}, emit_start={}",
                           step_id, step_info.current_node_uid,
                           step_info.last_unit.emit_success_uuid(),
                           step_info.last_unit.emit_start_uuid());
                if (!step_info.last_unit.emit_success_uuid().empty()) {
                    nlohmann::json step_data;
                    step_data["step_id"] = step_id;
                    step_data["node"] = step_info.current_node_uid;
                    step_map[step_info.last_unit.emit_success_uuid()] = step_data;
                }
                if (!step_info.last_unit.emit_start_uuid().empty()) {
                    nlohmann::json step_data;
                    step_data["step_id"] = step_id;
                    step_data["node"] = step_info.current_node_uid;
                    step_map[step_info.last_unit.emit_start_uuid()] = step_data;
                }
            }
            spdlog::info("[Scheduler] Built step_map with {} entries", step_map.size());
        } else {
            spdlog::warn("[Scheduler] Session {} not found in active_sessions_", session_id);
        }
    }

    // Distribution process is the same as normal tasks
    for (const auto& [uid, units] : dist_map) {
        spdlog::info("[Scheduler] Dispatching {} units to Node {}", units.size(), uid);
        if (uid == my_uid) {
            if (!handle_dispatch(session_id, my_uid, units, step_map)) {
                all_accepted = false;
                dispatch_error = "本地节点拒绝了计划派发";
            }
        }
        else {
            auto peers = transport_->get_peers();
            auto it = std::find_if(peers.begin(), peers.end(), [&](const auto& p){ return p.uuid == uid; });
            if (it != peers.end()) {
                if (!transport_->dispatch_plan(it->uuid, session_id, my_uid, units, step_map)) {
                    all_accepted = false;
                    dispatch_error = dispatch_error_detail(uid, units.front());
                }
            }
            else {
                spdlog::error("Node {} not found.", uid);
                all_accepted = false;
                dispatch_error = "节点 " + uid + " 不在 peer 列表中（已掉线？）";
            }
        }
    }
    if (!all_accepted) {
        emit_session_failure(session_id, task_name, dispatch_error);
        return false;
    }

    if (!start_distributed_session(session_id, dist_map)) {
        emit_session_failure(session_id, task_name, "启动确认失败或超时");
        return false;
    }
    return true;
}

// 3. Preheating Task (Warmup Task)
nlohmann::json TaskScheduler::warmup_task(const std::string& task_name, const nlohmann::json& runtime_params) {
    nlohmann::json result;
    result["success"] = false;
    result["message"] = "";
    result["primitives_loaded"] = nlohmann::json::array();

    log_banner("WARMUP TASK: " + task_name, '=');

    // 1. capture and check task plans
    auto plan_opt = registry_->get_plan(task_name);
    if (!plan_opt) {
        result["message"] = "Task definition not found: " + task_name;
        spdlog::error("[Warmup] {}", result["message"].get<std::string>());
        return result;
    }

    try {
        verify_flow_plan(*plan_opt, [&](const std::string& action) {
            auto spec = catalog_ ? catalog_->describe(action) : std::nullopt;
            return spec ? spec->to_json() : nlohmann::json();
        }, runtime_params);
    } catch (const std::exception& e) {
        result["message"] = std::string("Flow warmup verification failed: ") + e.what();
        return result;
    }

    if(plan_opt->contains("operations")) {
        if(!catalog_ || !runtime_params.empty() || !validate_plan(*plan_opt,*catalog_).valid) {
            result["message"]="automatic operations warmup requires valid plan and no overrides";
            return result;
        }
    }

    if (catalog_) {
        auto validation = validate_plan(*plan_opt, *catalog_);
        for (const auto& issue : validation.issues) {
            if (issue.severity == "error" && issue.code == "invalid-cpu-affinity") {
                result["message"] = "Invalid CPU affinity: " + issue.message;
                result["issues"] = validation.to_json()["issues"];
                return result;
            }
        }
    }

    // Clean up all worker case pool caches
    spdlog::info("[Warmup] 清理所有 Worker 实例池缓存...");
    if (r2r::core::PythonProcessPool::instance().is_initialized()) {
        int cleared = r2r::core::PythonProcessPool::instance().clear_all_instances();
        if (cleared < 0) {
            result["message"] = "Worker pool is busy or cache clearing failed; stop active tasks before warmup";
            return result;
        }
        spdlog::info("[Warmup] 已清理 {} 个 Worker 的实例缓存", cleared);
    }

    // 3. compiles DAG (not implemented)
    std::string warmup_session_id = "warmup_" + generate_uuid().substr(0, 8);
    spdlog::info("[Warmup] 编译任务 DAG...");

    auto warmup_plan=*plan_opt;
    if(has_foreach(warmup_plan)) {
        if(!catalog_ || !runtime_params.empty()) {result["message"]="foreach warmup requires catalog and no overrides";return result;}
        auto validation=r2r::collab::validate_plan(warmup_plan,*catalog_);
        if(!validation.valid) {result["message"]=validation.to_json().dump();return result;}
        warmup_plan=expand_foreach(warmup_plan);
    }
    auto dist_map = compile_dag(warmup_plan, task_name, warmup_session_id, runtime_params);
    if (dist_map.empty()) {
        result["message"] = "DAG 编译失败：竞标失败或无节点满足要求";
        spdlog::error("[Warmup] {}", result["message"].get<std::string>());

        // Cleanup session
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            active_sessions_.erase(warmup_session_id);
        }
        return result;
    }

    spdlog::info("[Warmup] DAG 编译成功，分配到 {} 个节点", dist_map.size());

    // 4. collects and preloads all primitive assigned to this node
    std::string my_uid = context_.manifest().uuid;
    if (!dist_map.count(my_uid)) {
        result["success"] = true;
        result["message"] = "本节点无分配任务";
        spdlog::info("[Warmup] 本节点无分配任务，预热完成");

        // Cleanup session
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            active_sessions_.erase(warmup_session_id);
        }
        return result;
    }

    if (!r2r::core::PythonProcessPool::instance().is_initialized()) {
        result["message"] = "Python process pool not initialized";
        spdlog::error("[Warmup] {}", result["message"].get<std::string>());

        // Cleanup session
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            active_sessions_.erase(warmup_session_id);
        }
        return result;
    }

    // Preserve the step CPU policy during model/resource initialization too.
    std::map<std::string, nlohmann::json> primitives_to_warmup;
    for (const auto& unit : dist_map[my_uid]) {
        const auto primitive_id = unit.primitive_name();
        auto params = nlohmann::json::parse(unit.params_json());
        if (!params.contains("__preload")) params["__preload"] = nlohmann::json::object();
        primitives_to_warmup.emplace(primitive_id, std::move(params));
    }

    spdlog::info("[Warmup] 开始预加载 {} 个原语...", primitives_to_warmup.size());

    // Execute preloading
    int success_count = 0;
    int fail_count = 0;
    nlohmann::json loaded_list = nlohmann::json::array();

    for (const auto& [primitive_id, preload] : primitives_to_warmup) {
        auto cpu = CpuAffinityPolicy::parse(preload, "__");
        const auto& init_config = preload.at("__preload");
        auto start_time = std::chrono::steady_clock::now();

        auto preload_result = r2r::core::PythonProcessPool::instance().preload_primitive(
            primitive_id, init_config, primitive_environment(primitive_id), cpu.cores, cpu.excluded
        );

        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_time
        ).count();

        nlohmann::json item;
        item["primitive_id"] = primitive_id;
        item["success"] = preload_result.success;
        item["elapsed_ms"] = elapsed;

        if (preload_result.success) {
            success_count++;
            spdlog::info("[Warmup] ✓ {} (耗时 {}ms)", primitive_id, elapsed);
            item["message"] = "OK";
        } else {
            fail_count++;
            spdlog::warn("[Warmup] ✗ {} - {}", primitive_id, preload_result.message);
            item["message"] = preload_result.message;
        }

        loaded_list.push_back(item);
    }

    // Clean-up of warmup session (no task)
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        active_sessions_.erase(warmup_session_id);
    }

    // Return Result
    result["success"] = (fail_count == 0);
    result["primitives_loaded"] = loaded_list;
    result["total"] = primitives_to_warmup.size();
    result["success_count"] = success_count;
    result["fail_count"] = fail_count;

    if (fail_count == 0) {
        result["message"] = "所有原语预加载成功";
        spdlog::info("[Warmup] ✅ 预热完成：{}/{} 个原语加载成功",
                     success_count, primitives_to_warmup.size());
    } else {
        result["message"] = "部分原语预加载失败";
        spdlog::warn("[Warmup] ⚠️  预热完成：{} 成功 / {} 失败", success_count, fail_count);
    }

    return result;
}

// -----------------------------------------------------------------------------
// [Run-time] Process distribution (Worker)
// -----------------------------------------------------------------------------
r2r::core::ExecutionResult TaskScheduler::handle_task_result(const nlohmann::json& request, const std::string& caller) {
    const auto sid = request.at("session_id").get<std::string>();
    const auto operation = request.at("op").get<std::string>();
    if(operation=="replica_discovered")return accept_replica_discovery(request,caller);
    if(operation=="debug_probe")return r2r::core::ExecutionResult::ok("Debug protocol",{{"session_debug",1}});
    if (operation == "stop") return stop_remote_session(sid, caller);
    if(operation=="dynamic_terminal")return handle_dynamic_terminal(request,caller);
    if(operation=="dynamic_probe") {
        nlohmann::json data={{"dynamic_execution",2},{"incarnation",execution_incarnation_}};
        if(request.contains("primitive_id"))data["checkpoint_contract"]=checkpoint_execution_contract(request.at("primitive_id").get<std::string>());
        return ExecutionResult::ok("Dynamic execution protocol",data);
    }
    if(operation=="interrupt" || operation=="revoke" || operation=="activation_status")return control_remote_activation(request,caller);
    if(operation=="capability_catalog") {
        auto params=request.value("params",nlohmann::json::object());
        params.erase("node_uid");
        return ExecutionResult::ok("Capabilities",capability_catalog(params));
    }
    const auto step = request.at("step_id").get<std::string>();
    if (operation == "launch") {
        auto checked=control_remote_activation(request,caller);
        if(!checked.success)return checked;
        return launch_remote_step(sid, step, caller);
    }
    if(operation=="observe") {
        const auto& body=request.at("event");
        if(body.dump().size()>65536)return ExecutionResult::error("debug observation exceeds 64 KiB");
        auto event=TaskEvent::from_json(body);
        if(event.session_id!=sid || event.step_id!=step || event.node_uid!=caller ||
            (event.status!="RUNNING" && event.status!="RETRYING" && event.status!="INPUT_RESOLVED" && event.status!="ARTIFACTS" && event.status!="LOG"))
            return ExecutionResult::error("invalid debug observation identity or status");
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            auto session=active_sessions_.find(sid);
            if(session==active_sessions_.end())return ExecutionResult::error("debug session unavailable");
            auto info=session->second.steps.find(step);
            if(info==session->second.steps.end() || info->second.current_node_uid!=caller || !info->second.launched ||
               !nlohmann::json::parse(info->second.last_unit.params_json()).value("__debug_trace",false))
                return ExecutionResult::error("debug executor admission mismatch");
            const auto sequence=body.value("executor_cursor",uint64_t(0));
            if(!sequence)return ExecutionResult::error("debug executor cursor is required");
            auto& seen=info->second.trace_cursors;
            if(!seen)seen=std::make_shared<std::set<uint64_t>>();
            if(!seen->insert(sequence).second)return ExecutionResult::ok("Observation already accepted");
            if(seen->size()>4096)seen->erase(seen->begin());
        }
        // Cursor is coordinator-local; executor cursor stays in execution_binding.
        if(!event.execution_binding.is_object())event.execution_binding=nlohmann::json::object();
        event.execution_binding.erase("__trace_coordinator");
        event.execution_binding["executor_cursor"]=body.value("executor_cursor",uint64_t(0));
        event.journal_cursor=0;emit_event(event);return ExecutionResult::ok("Observation accepted");
    }
    const auto& my_uid = context_.manifest().uuid;
    const bool terminal = operation == "commit" || operation == "fail";
    const bool failed = operation == "fail";
    const ReceiptKey key{sid, step};
    TerminalReceipt identity;
    TaskEvent failure_event;
    if (terminal) {
        const auto& body = request.at(failed ? "failure" : "result");
        const auto encoded = body.dump();
        if (encoded.size() > max_task_result_bytes)
            return ExecutionResult::error("Result exceeds 64 KiB; use a Blob port for bulk data");
        r2r::transport::StreamSha256 digest;
        if (!digest.valid()) return ExecutionResult::error("Terminal receipt digest unavailable");
        digest.update(operation.data(), operation.size());
        digest.update(encoded.data(), encoded.size());
        identity = {caller, request.at("completion").get<std::string>(), digest.finalize()};
        if (identity.digest.empty()) return ExecutionResult::error("Terminal receipt digest unavailable");
        if (failed) {
            failure_event.status = body.at("status").get<std::string>();
            failure_event.error_class = error_class_from_string(body.at("error_class").get<std::string>());
            if (failure_event.error_class == ErrorClass::None ||
                failure_event.status != (failure_event.error_class == ErrorClass::Timeout ? "TIMEOUT" : "FAILED"))
                return ExecutionResult::error("Invalid step failure classification");
            failure_event.error_detail = body.at("error_detail").get<std::string>();
            failure_event.duration_ms = body.value("duration_ms", int64_t{0});
            failure_event.attempt = body.value("attempt", 1);
            failure_event.max_retries = body.value("max_retries", 0);
            failure_event.result = body.value("result", nlohmann::json());
        }
    }
    std::string success_signal;
    nlohmann::json graph_params;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        if (terminal) if (const auto cached = terminal_receipts_.find(key); cached != terminal_receipts_.end()) {
            const auto& previous = cached->second;
            return previous.executor == identity.executor && previous.completion == identity.completion &&
                   previous.digest == identity.digest ? ExecutionResult::ok("Terminal result already accepted")
                                                        : ExecutionResult::error("Conflicting terminal result");
        }
        auto session = active_sessions_.find(sid);
        if (session == active_sessions_.end() || !session->second.distributed_results ||
            session->second.coordinator_uid != my_uid)
            return ExecutionResult::error("Distributed result session is not active on the coordinator");
        auto producer = session->second.steps.find(step);
        if (producer == session->second.steps.end()) return ExecutionResult::error("Unknown result step");
        auto& info = producer->second;
        if (operation == "read") {
            const auto consumer_id = request.at("consumer_step").get<std::string>();
            const auto consumer = session->second.steps.find(consumer_id);
            if (consumer == session->second.steps.end() || caller != consumer->second.current_node_uid ||
                (session->second.coordinated_graph && !consumer->second.launched) ||
                !task_result_dependencies(nlohmann::json::parse(consumer->second.last_unit.params_json())).count(step))
                return ExecutionResult::error("Not a result dependency of the caller's step");
            const auto value = task_control_->step_result(sid, step);
            if (!value) return ExecutionResult::error("Result is not committed: " + step);
            if (value->dump().size() > max_task_result_bytes)
                return ExecutionResult::error("Result exceeds 64 KiB; use a Blob port for bulk data");
            return ExecutionResult::ok("Committed step result", {{"result", *value}});
        }
        if (!terminal || caller != info.current_node_uid || caller == my_uid ||
            identity.completion != info.last_unit.emit_success_uuid())
            return ExecutionResult::error("Task result executor or activation mismatch");
        if (session->second.coordinated_graph) {
            if (!info.launched || info.skipped) return ExecutionResult::error("Step was not admitted by the coordinator");
            graph_params = nlohmann::json::parse(info.last_unit.params_json());
            if (!failed && graph_params.contains("__branches"))
                (void)selected_task_branch(graph_params.at("__branches"), request.at("result"));
        }
        if (info.result_failed) return ExecutionResult::error("Step already failed");
        if (info.result_committed) {
            const auto previous = task_control_->step_result(sid, step);
            return !failed && previous && *previous == request.at("result")
                       ? ExecutionResult::ok("Result already committed") : ExecutionResult::error("Conflicting terminal result");
        }
        if (failed) {
            info.result_failed = true;
            failure_event.session_id = sid;
            failure_event.step_id = step;
            failure_event.node_uid = caller;
            failure_event.task_name = session->second.task_name;
            failure_event.action = info.last_unit.primitive_name();
            failure_event.timestamp_us = context_.time().get_time_us();
        } else {
            task_control_->record_result(sid, step, request.at("result"));
            info.result_committed = true;
            if(request.contains("telemetry"))info.telemetry=request["telemetry"];
            success_signal = info.last_unit.emit_success_uuid();
        }
        terminal_receipts_.emplace(key, std::move(identity));
        terminal_receipt_order_.push_back(key);
        if (terminal_receipt_order_.size() > max_terminal_receipts) {
            terminal_receipts_.erase(terminal_receipt_order_.front());
            terminal_receipt_order_.pop_front();
        }
    }
    if (failed) {
        emit_event(failure_event);
        if (abort_session_internal(sid, true, failure_event.error_detail, failure_event.error_class))
            transport_->broadcast_signal(sid + "_ABORT", false);
        return ExecutionResult::ok("Failure accepted");
    }
    // This is the only release of a remote success on the coordinator. A
    // dependent on another node will read the already-committed JSON via RPC.
    handle_signal(success_signal, true, my_uid);
    transport_->broadcast_signal(success_signal, true);
    if (!graph_params.is_null()) emit_step_result_facts(sid, step, graph_params, request.at("result"));
    return ExecutionResult::ok("Result committed");
}

r2r::core::ExecutionResult TaskScheduler::stop_remote_session(const std::string& sid, const std::string& caller) {
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        const auto live = active_sessions_.find(sid);
        const auto closed = closed_coordinators_.find(sid);
        if (caller == context_.manifest().uuid || (live != active_sessions_.end()
            ? !live->second.distributed_results || live->second.coordinator_uid != caller
            : closed == closed_coordinators_.end() || closed->second != caller))
            return ExecutionResult::error("Session is not registered for this coordinator");
    }
    abort_session_internal(sid);
    std::lock_guard<std::mutex> lock(tasks_mutex_);
    return ExecutionResult::ok("Session admission closed", {{"stopped", session_execution_stopped(sid)}});
}

bool TaskScheduler::session_execution_stopped(const std::string& sid) {
    const auto running = in_flight_executions_.find(sid);
    return running == in_flight_executions_.end() || running->second->load() == 0;
}

void TaskScheduler::confirm_session_stop(TaskEvent event, std::set<std::string> participants) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    auto job = [this, event, participants = std::move(participants), deadline]() mutable {
        const auto& sid = event.session_id;
        const auto local = context_.manifest().uuid;
        const auto request = nlohmann::json{{"op", "stop"}, {"session_id", sid}}.dump();
        nlohmann::json confirmations = nlohmann::json::object();
        for (const auto& node : participants) confirmations[node] = false;
        while (std::chrono::steady_clock::now() < deadline) {
            for (const auto& node : participants) {
                if (confirmations[node] == true) continue;
                if (node == local) {
                    std::lock_guard<std::mutex> lock(tasks_mutex_);
                    confirmations[node] = session_execution_stopped(sid);
                } else {
                    auto reply = transport_->call_remote_primitive(node, "__task_result_v1__", request, local);
                    confirmations[node] = reply.success && reply.data.is_object() && reply.data.value("stopped", false);
                }
                if (std::chrono::steady_clock::now() >= deadline) break;
            }
            if (std::all_of(confirmations.begin(), confirmations.end(), [](const auto& value) { return value == true; })) break;
            if (std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        const bool stopped = std::all_of(confirmations.begin(), confirmations.end(), [](const auto& value) { return value == true; });
        event.status = "SESSION_STOP_CONFIRMATION";
        event.timestamp_us = context_.time().get_time_us();
        event.error_detail.clear();
        event.result = {{"stop_confirmation", stopped ? "CONFIRMED" : "UNKNOWN"}, {"nodes", std::move(confirmations)}};
        emit_event(event);
    };
    if (!stop_confirmation_executor_->submit(std::move(job))) {
        event.status = "SESSION_STOP_CONFIRMATION";
        event.timestamp_us = context_.time().get_time_us();
        event.error_detail = "Stop confirmation queue unavailable";
        event.result = {{"stop_confirmation", "UNKNOWN"}};
        emit_event(event);
    }
}

r2r::core::ExecutionResult TaskScheduler::launch_remote_step(const std::string& sid, const std::string& step,
                                                              const std::string& caller) {
    std::shared_ptr<RuntimeTask> task;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session = active_sessions_.find(sid);
        if (session == active_sessions_.end() || (!session->second.coordinated_graph &&
            (!session->second.steps.count(step) || !nlohmann::json::parse(session->second.steps.at(step).last_unit.params_json()).value("__dynamic_remote_v1",false))) ||
            caller != session->second.coordinator_uid || caller == context_.manifest().uuid ||
            !processed_signals_.count(sid + "_START"))
            return ExecutionResult::error("Graph is not started by this coordinator");
        auto info = session->second.steps.find(step);
        if (info == session->second.steps.end() || info->second.current_node_uid != context_.manifest().uuid)
            return ExecutionResult::error("Step is not allocated to this executor");
        if(info->second.interrupt_requested || info->second.admission_revoked)
            return ExecutionResult::error("Activation admission is closed");
        if (info->second.launched) return ExecutionResult::ok("Step already admitted");
        auto pending = std::find_if(pending_tasks_.begin(), pending_tasks_.end(), [&](const auto& t) {
            return t->awaiting_launch && t->unit.task_session_id() == sid && t->unit.step_uuid() == step;
        });
        if (pending == pending_tasks_.end()) return ExecutionResult::error("Step is not awaiting admission");
        task = *pending;
        pending_tasks_.erase(pending);
        info->second.launched = true;
    }
    run_unit(task);
    return ExecutionResult::ok("Step admitted");
}

void TaskScheduler::emit_step_result_facts(const std::string& sid, const std::string& step,
                                          const nlohmann::json& params, const nlohmann::json& result) {
    task_control_->emit(sid, step, "__success__", result);
    task_control_->emit(sid, step, "__settled__", {{"status", "COMPLETED"}});
    if (params.contains("__branches")) {
        task_control_->emit(sid, step, "result", result);
        task_control_->emit(sid, step, selected_task_branch(params.at("__branches"), result), result);
        task_control_->emit(sid, step, "__selection__", result);
    } else if (params.value("__control_action", std::string()) == "R2R.Control.Barrier") {
        task_control_->emit(sid, step, "result", result);
    }
}

bool TaskScheduler::start_registered_session(const std::string& sid, const std::string& coordinator) {
    if (!accepting_.load() || cancel_token_.load()) return false;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto it = active_sessions_.find(sid);
        if (closed_sessions_.count(sid) || it == active_sessions_.end() ||
            it->second.coordinator_uid != coordinator) return false;
        if (processed_signals_.count(sid + "_START")) return true;
    }
    handle_signal(sid + "_START", true, coordinator);
    // Cancellation/reload may win the race after the first validation. A
    // successful ACK must mean the start signal actually entered the ledger.
    std::lock_guard<std::mutex> lock(tasks_mutex_);
    return processed_signals_.count(sid + "_START") != 0;
}

bool TaskScheduler::start_distributed_session(const std::string& sid,
    const std::map<std::string, std::vector<r2r::proto::DistributedTaskUnit>>& participants) {
    // Dispatch RPCs acknowledge synchronous registration. Start over the same
    // bounded unicast RPC path, rather than guessing subscriber readiness with
    // a sleep. Missing/reloading/old peers fail explicitly instead of hanging.
    const auto my_uid = context_.manifest().uuid;
    bool coordinated = false;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        const auto session = active_sessions_.find(sid);
        if (session == active_sessions_.end()) return false;
        coordinated = session->second.coordinated_graph;
    }
    // Install dependency-only copies on the coordinator. Remote executors
    // retain the original dependency IDs for Blob routing, not admission.
    if (coordinated) for (const auto& [uid, units] : participants) {
        if (uid != my_uid && !handle_dispatch(sid, my_uid, units, {}, false, false, uid)) return false;
    }
    // Start releases registered scheduler steps. Worker input subscriptions are
    // created later; this handshake does not promise lossless first-frame delivery.
    if (!coordinated && participants.count(my_uid) && !start_registered_session(sid, my_uid)) return false;
    for (const auto& [uid, units] : participants) {
        if (uid == my_uid) continue;
        if (!transport_->start_session(uid, sid)) return false;
    }
    if (coordinated || !participants.count(my_uid)) handle_signal(sid + "_START", true, my_uid);
    transport_->broadcast_signal(sid + "_START", true);
    return true;
}

nlohmann::json TaskScheduler::capability_catalog(const nlohmann::json& params) {
    using Json=nlohmann::json;
    const auto node=params.value("node_uid",context_.manifest().uuid);
    if(node!=context_.manifest().uuid) {
        bool known=false;for(const auto& peer:transport_->get_peers())if(peer.uuid==node && peer.ready)known=true;
        if(!known)throw std::invalid_argument("capability node is not ready");
        auto query=params;query.erase("node_uid");
        const auto reply=task_rpc(*transport_,context_.manifest().uuid,node,{{"op","capability_catalog"},{"session_id",""},{"params",query}});
        if(!reply.success)throw std::runtime_error(reply.message);
        return reply.data;
    }
    const auto sid=params.value("session_id",std::string());
    if(!sid.empty()) {
        auto result=describe_arbitration(sid,params.value("scope_path",std::string("/task")),params.value("after",std::string()),params.value("limit",size_t(64)),true);
        result["capability_schema"]="r2r.capability.v1";
        return result;
    }
    if(!catalog_)throw std::runtime_error("capability catalog unavailable");
    const auto limit=params.value("limit",Json(64));
    if(!limit.is_number_integer() || limit<1 || limit>128)throw std::invalid_argument("limit must be 1..128");
    const auto after=params.value("after",std::string());
    auto entries=catalog_->list();
    std::sort(entries.begin(),entries.end(),[](const auto& a,const auto& b){return a.reference<b.reference;});
    Json items=Json::array();std::string last;bool more=false;
    const auto requested=params.value("primitive_id",std::string());
    for(const auto& entry:entries) {
        if(!requested.empty() && entry.reference!=requested && entry.spec.id!=requested)continue;
        if(entry.reference<=after)continue;
        if(items.size()==limit.get<size_t>()){more=true;break;}
        auto spec=catalog_->describe(entry.reference.empty()?entry.spec.id:entry.reference);
        if(!spec || !spec->spec_declared)continue;
        auto item=primitive_capability_contract(spec->to_json());
        item["node_uid"]=node;item["availability"]={{"status","UNKNOWN"},{"basis","installed_spec"}};
        items.push_back(item);last=entry.reference;
    }
    Json result={{"schema_version","r2r.capability.catalog.v1"},{"capability_schema","r2r.capability.v1"},
        {"node_uid",node},{"items",items},{"next_after",more?Json(last):Json()},{"complete",after.empty() && !more}};
    result["page_sha256"]=arbitration_contract_digest(items);
    return result;
}

nlohmann::json TaskScheduler::session_trace(const nlohmann::json& params) {
    using Json=nlohmann::json;
    const auto sid=params.at("session_id").get<std::string>();
    if(sid.empty() || sid.size()>128 || sid.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos)
        throw std::invalid_argument("invalid session_id");
    auto summary=journal_.get_session(sid);if(!summary)throw std::invalid_argument("unknown session");
    auto after=params.value("after",Json(0)),limit=params.value("limit",Json(100));
    if(!after.is_number_integer() || after<0 || !limit.is_number_integer() || limit<1 || limit>128)
        throw std::invalid_argument("invalid trace cursor/limit");
    auto page=journal_.events_page(sid,after.get<uint64_t>(),limit.get<size_t>());
    auto through=params.value("through",page.at("total"));
    if(!through.is_number_integer() || through<0 || through>page.at("total") || through<after)
        throw std::invalid_argument("invalid trace watermark");
    auto& events=page["events"];
    events.erase(std::remove_if(events.begin(),events.end(),[&](const auto& e){return e.at("journal_cursor")>through;}),events.end());
    page["next_cursor"]=events.empty()?after:events.back().at("journal_cursor");
    page["has_more"]=page["next_cursor"]<through;
    page["through"]=through;
    const bool data=params.value("include_data",false);
    for(auto& event:page["events"]) {
        auto binding=event.value("execution_binding",Json::object());if(!binding.is_object())binding=Json::object();
        const auto step=event.value("step_id",std::string());
        binding["trace_id"]=sid;
        binding["invocation_id"]=binding.value("invocation_id",step.empty()?sid:sid+"/"+step);
        binding["parent_id"]=binding.value("parent_id",std::string());event["execution_binding"]=binding;
        if(!data) {
            Json metadata=Json::object();
            for(const auto* key:{"trace_id","invocation_id","parent_id","event_id","decision_id","observation_id","output_id","state_version","scope","turn_id","instance_id","contract_sha256","model","revision","node_uid","primitive_reference","activation_id","executor_incarnation"})
                if(binding.contains(key) && !binding[key].is_structured())metadata[key]=binding[key];
            event["execution_binding"]=metadata;
            event.erase("result");event.erase("error_detail");event.erase("task_name");event.erase("task_description");event.erase("message");event.erase("flow_ref");
        }
        redact_debug_value(event);

    }
    Json result={{"schema_version","r2r.harness.trace.v1"},{"trace_id",sid},{"summary",summary->to_json()},
        {"coverage",data?"journal_payloads":"metadata"},{"replayable",false},{"page",page}};
    result["note"]="Observational trace; external effects and uncaptured evidence are never replayed automatically";
    if(!data){for(const auto* key:{"first_error_detail","task_description","task_name","flow_ref","execution_bindings"})result["summary"].erase(key);}
    redact_debug_value(result["summary"]);
    return result;
}

nlohmann::json TaskScheduler::checkpoint_execution_contract(const std::string& action) {
    if(!catalog_)return nullptr;
    const auto spec=catalog_->describe(action);
    if(!spec || !spec->resumption.is_object() || spec->resumption.empty())return nullptr;
    const auto contract=primitive_capability_contract(spec->to_json());
    return {{"node_uid",context_.manifest().uuid},{"executor_incarnation",execution_incarnation_},
        {"primitive_reference",contract.at("primitive_reference")},{"contract_sha256",contract.at("contract_sha256")},
        {"resumption",spec->resumption}};
}

nlohmann::json TaskScheduler::migrate_replica(const nlohmann::json& params) {
    if(!task_control_)throw std::invalid_argument("replica runtime unavailable");
    if (params.value("scope", std::string("affinity")) == "stream") {
        if (!params.value("session_id", nlohmann::json()).is_string() || !params.value("service_id", nlohmann::json()).is_string() ||
            !params.contains("target_replica") || !(params["target_replica"].is_null() || params["target_replica"].is_string()) ||
            params.contains("affinity_key")) throw std::invalid_argument("stream routing requires session_id, service_id and target_replica (null for pool)");
        return task_control_->replicas().route_stream(params["session_id"], params["service_id"],
            params["target_replica"].is_null() ? std::string() : params["target_replica"].get<std::string>());
    }
    if (params.value("scope", std::string("affinity")) != "affinity") throw std::invalid_argument("invalid migration scope");
    for(const auto* key:{"session_id","service_id","affinity_key","target_replica"})
        if(!params.contains(key) || !params[key].is_string() || params[key].get_ref<const std::string&>().empty())
            throw std::invalid_argument(std::string("missing migration field: ")+key);
    return task_control_->replicas().migrate(params["session_id"],params["service_id"],params["affinity_key"],params["target_replica"]);
}
nlohmann::json TaskScheduler::replica_status() const {
    return task_control_?task_control_->replicas().snapshot():nlohmann::json::array();
}
void TaskScheduler::checkpoint_replica_context(const std::string& sid,const std::string& service) {
    if(!task_control_)return;
    using Json=nlohmann::json;Json saved;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto found=active_sessions_.find(sid);if(found==active_sessions_.end())return;
        const auto& session=found->second;
        saved={{"task_name",session.task_name}};
    }
    task_control_->replicas().set_recovery_context(sid,service,saved);
}
void TaskScheduler::enable_replica_recovery(const std::string& directory) {
    if(!task_control_)return;
    task_control_->replicas().set_recovery_directory(directory);
    // A replica checkpoint cannot reconstruct pending graph activations or external effects.
    // Preserve a terminal diagnosis instead of reviving a partially restored session.
    std::set<std::string> interrupted;
    for(const auto& pool:task_control_->replicas().recovery_contexts()) {
        const auto sid=pool.at("session_id").get<std::string>();
        if(!interrupted.insert(sid).second)continue;
        TaskEvent event;
        event.session_id=sid;
        event.task_name=pool.at("context").value("task_name",std::string());
        event.node_uid=context_.manifest().uuid;
        event.status="SESSION_FAILED";
        event.error_class=ErrorClass::NodeLost;
        event.error_detail="Coordinator restarted before session completion; execution outcome unknown. Submit a new session after application reconciliation.";
        event.timestamp_us=context_.time().get_time_us();
        {std::lock_guard<std::mutex> lock(tasks_mutex_);remember_closed_session(sid);}
        transport_->broadcast_signal(sid+"_ABORT",false);
        emit_event(event);
        cleanup_session_blobs(sid);
    }
}
bool TaskScheduler::launch_replica(const std::string& sid,const std::string& owner,const std::string& replica,const nlohmann::json& policy) {
    ActiveSession::StepInfo info;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);
        if(session==active_sessions_.end() || closed_sessions_.count(sid) || !session->second.steps.count(owner))return false;
        info=session->second.steps.at(owner);
    }
    auto request=info.original_req;
    const auto owner_params=nlohmann::json::parse(info.last_unit.params_json());
    const bool stage_replica=owner_params.contains("__replica_stage");
    request.task_id=sid+"/"+replica;
    request.cancelled=[this,sid] {std::lock_guard<std::mutex> lock(tasks_mutex_);return !accepting_.load() || closed_sessions_.count(sid) || !active_sessions_.count(sid);};
    // Prefer a different node when the task's hard requirements allow it.
    // The fallback keeps single-node installations useful.
    const auto target=policy.value("__target_node",std::string());
    if(!target.empty()) {
        auto pinned=request.requirements.find("uuid");
        if(pinned!=request.requirements.end() && pinned->second!=target)return false;
        request.requirements["uuid"]=target;
    }
    auto spread_request=request;
    if(target.empty() && !request.requirements.count("uuid") && !request.requirements.count("__exclude_node"))
        spread_request.requirements["__exclude_node"]=info.current_node_uid;
    auto bid=collab_manager_.auction_task(spread_request);
    if(!stage_replica && !bid.successful && spread_request.requirements!=request.requirements)
        bid=collab_manager_.auction_task(request);
    if(!bid.successful)return false;
    if(stage_replica) {
        std::set<std::string> occupied{info.current_node_uid};
        for(const auto& pool:task_control_->replicas().snapshot())
            if(pool["session_id"]==sid && pool["service_id"]==owner)
                for(const auto& member:pool["members"])if(!member.value("stopped",false))
                    occupied.insert(member.value("node_uid",std::string()));
        if(occupied.count(bid.winner_uid)) {
            if(!target.empty() || request.requirements.count("uuid"))return false;
            bool found=false;
            for(const auto& peer:transport_->get_peers())if(peer.ready && !occupied.count(peer.uuid)) {
                auto candidate=request;
                candidate.requirements["uuid"]=peer.uuid;
                bid=collab_manager_.auction_task(candidate);
                if(bid.successful){found=true;break;}
            }
            if(!found)return false;
        }
    }
    auto unit=info.last_unit;
    unit.set_step_uuid(replica);unit.clear_wait_for_uuids();
    unit.set_emit_start_uuid(sid+"_"+replica+"_START");
    unit.set_emit_success_uuid(sid+"_"+replica+"_SUCCESS");
    unit.set_emit_fail_uuid(sid+"_"+replica+"_FAIL");
    auto params=nlohmann::json::parse(unit.params_json());
    for(const auto* key:{"__activation","__definition_id","__execution_id","__executor_incarnation","__scope","__devices","__preload"})params.erase(key);
    params["__replica_policy"]=policy;params["__replica_policy"].erase("__target_node");params["__background"]=true;
    params["__replica_enabled"]=false;params["__coordinator_terminal_v2"]=true;
    if(params.contains("__replica_stage"))params["__replica_stage_only"]=true;
    if(!bid.winner_impl.empty())params["__impl"]=bid.winner_impl;
    if(!bid.winner_profile.empty())params["__profile"]=bid.winner_profile;
    unit.set_params_json(params.dump());
    info=ActiveSession::StepInfo{};info.current_node_uid=bid.winner_uid;info.original_req=request;
    info.last_unit=unit;info.is_background=true;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);
        if(session==active_sessions_.end() || closed_sessions_.count(sid))return false;
        session->second.steps.emplace(replica,std::move(info));
    }
    task_control_->register_step(sid,replica,params);
    checkpoint_replica_context(sid,owner);
    const bool accepted=dispatch_dynamic_unit(sid,unit,true);
    return accepted;
}

bool TaskScheduler::dispatch_dynamic_unit(const std::string& sid,r2r::proto::DistributedTaskUnit unit,bool subgraph) {
    const auto local=context_.manifest().uuid;
    std::string node;
    nlohmann::json step_map=nlohmann::json::object();
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);
        if(session==active_sessions_.end() || closed_sessions_.count(sid))return false;
        const auto& info=session->second.steps.at(unit.step_uuid());
        if(info.admission_revoked)return true;
        node=info.current_node_uid;
        if(node!=local && unit.wait_for_uuids_size()) {
            std::set<std::string> needed(unit.wait_for_uuids().begin(),unit.wait_for_uuids().end());
            // Only dependency placeholders are consumed by the remote executor.
            for(const auto& [id,info]:session->second.steps) {
                for(const auto& signal:{info.last_unit.emit_success_uuid(),info.last_unit.emit_start_uuid()})
                    if(needed.erase(signal))step_map[signal]={{"step_id",id},{"node",info.current_node_uid}};
                if(needed.empty())break;
            }
        }
    }
    auto params=nlohmann::json::parse(unit.params_json());
    if(params.value("__re_auction",false)) {
        TaskRequest request;
        {std::lock_guard<std::mutex> lock(tasks_mutex_);auto session=active_sessions_.find(sid);if(session==active_sessions_.end())return false;
         request=session->second.steps.at(unit.step_uuid()).original_req;}
        auto bid=collab_manager_.auction_task(request);
        if(!bid.successful)return false;
        node=bid.winner_uid;params["__re_auction"]=false;
        {std::lock_guard<std::mutex> lock(tasks_mutex_);auto session=active_sessions_.find(sid);if(session==active_sessions_.end())return false;
         auto& info=session->second.steps.at(unit.step_uuid());if(info.admission_revoked)return true;if(info.interrupt_requested)return false;info.current_node_uid=node;}
    }
    if(node==local) {
        if(params.contains("__scope")) {
            auto contract=checkpoint_execution_contract(unit.primitive_name());
            if(params.contains("__resume_contract") && params["__resume_contract"]!=contract)return false;
            if(!contract.is_null())params["__execution_contract"]=contract;
        }
        params.erase("__dynamic_remote_v1");
        if(params.value("__coordinator_terminal_v2",false))params["__executor_incarnation"]=execution_incarnation_;
        unit.set_params_json(params.dump());
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            auto session=active_sessions_.find(sid);
            if(session==active_sessions_.end() || closed_sessions_.count(sid))return false;
            auto& info=session->second.steps.at(unit.step_uuid());
            if(info.admission_revoked)return true;
            if(info.interrupt_requested || info.launched)return false;
            info.last_unit=unit;info.dynamic_remote=false;
        }
        return handle_dispatch(sid,local,{unit},{},true,subgraph);
    }
    // Bind request/context snapshots at admission. Cross-step results remain authoritative on the coordinator.
    params=task_control_->bind(sid,unit.step_uuid(),params);
    params["__dynamic_remote_v1"]=true;params["__result_binding_v1"]=true;params["__coordinated_graph_v2"]=true;
    unit.set_params_json(params.dump());
    nlohmann::json probe_request={{"op","dynamic_probe"},{"session_id",sid}};
    if(params.contains("__scope"))probe_request["primitive_id"]=unit.primitive_name();
    const auto probe=task_rpc(*transport_,local,node,probe_request);
    if(!probe.success || probe.data.value("dynamic_execution",0)<2)return false;
    if(params.contains("__scope")) {
        const auto contract=probe.data.value("checkpoint_contract",nlohmann::json());
        if(params.contains("__resume_contract") && params["__resume_contract"]!=contract)return false;
        if(!contract.is_null())params["__execution_contract"]=contract;
    }
    params["__executor_incarnation"]=probe.data.at("incarnation");
    params["__execution_id"]=params.value("__execution_id",unit.emit_start_uuid());
    unit.set_params_json(params.dump());
    // Persist the assignment before contacting a participant, including ambiguous registration outcomes.
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);if(session==active_sessions_.end())return false;
        session->second.distributed_results=true;
        auto& info=session->second.steps.at(unit.step_uuid());
        if(info.admission_revoked)return true;
        if(info.interrupt_requested)return false;
        info.last_unit=unit;info.dynamic_remote=true;info.dispatch_attempted=true;
    }
    if(!transport_->dispatch_plan(node,sid,local,{unit},step_map) || !transport_->start_session(node,sid))return false;
    const bool accepted=handle_dispatch(sid,local,{unit},{},true,subgraph,node);
    bool interrupted=false;
    {std::lock_guard<std::mutex> lock(tasks_mutex_);auto session=active_sessions_.find(sid);
     if(session!=active_sessions_.end())interrupted=session->second.steps.at(unit.step_uuid()).interrupt_requested;}
    if(accepted && interrupted)interrupt_scope(sid,{unit.step_uuid()});
    return accepted;
}

void TaskScheduler::send_dynamic_terminal(const r2r::proto::DistributedTaskUnit& unit,TaskEvent& event,bool killed,bool not_started) {
    std::string coordinator;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(unit.task_session_id());
        if(session==active_sessions_.end())return;
        coordinator=session->second.coordinator_uid;
    }
    auto body=event.to_json();body.erase("journal_cursor");
    nlohmann::json request={{"op","dynamic_terminal"},{"session_id",unit.task_session_id()},
        {"step_id",unit.step_uuid()},{"completion",unit.emit_success_uuid()},
        {"event",body},{"killed",killed},{"not_started",not_started}};
    const auto params=nlohmann::json::parse(unit.params_json());
    request["activation_id"]=params.value("__execution_id",unit.emit_start_uuid());
    request["incarnation"]=params.value("__executor_incarnation",execution_incarnation_);
    if(request.dump().size()>60000) {
        event.status="FAILED";event.result=nullptr;event.error_class=ErrorClass::Precondition;
        event.error_detail="Dynamic terminal exceeds 60 KiB; use Blob or Stream ports for bulk data";
        event.execution_binding=nlohmann::json::object();
        request["event"]=event.to_json();request["event"].erase("journal_cursor");
    }
    auto reply=coordinator==context_.manifest().uuid?handle_dynamic_terminal(request,coordinator):task_rpc(*transport_,context_.manifest().uuid,coordinator,request);
    if(!reply.success && coordinator!=context_.manifest().uuid) {
        auto query=request;query["op"]="activation_status";
        auto status=task_rpc(*transport_,context_.manifest().uuid,coordinator,query);
        if(status.success && status.data.value("terminal_accepted",false))reply=status;
    }
    if(!reply.success) {
        spdlog::warn("Dynamic terminal unconfirmed for {}/{}: {}",unit.task_session_id(),unit.step_uuid(),reply.message);
        event.status="RESULT_UNCONFIRMED";event.error_class=ErrorClass::Transport;
        event.error_detail="Dynamic terminal receipt unconfirmed";
        transport_->broadcast_signal(unit.emit_fail_uuid()+"#UNCONFIRMED",false);
    }
}

r2r::core::ExecutionResult TaskScheduler::control_remote_activation(const nlohmann::json& request,const std::string& caller) {
    using Json=nlohmann::json;
    const auto sid=request.at("session_id").get<std::string>(),step=request.at("step_id").get<std::string>();
    const auto op=request.at("op").get<std::string>();
    std::shared_ptr<RuntimeTask> revoked;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        if(op=="activation_status" && request.contains("event")) {
            auto terminal=request;terminal["op"]="dynamic_terminal";
            const auto bytes=terminal.dump();r2r::transport::StreamSha256 hash;hash.update(bytes.data(),bytes.size());
            const auto receipt=terminal_receipts_.find({sid,step});
            const auto digest=hash.finalize();
            bool accepted=receipt!=terminal_receipts_.end() && receipt->second.executor==caller && receipt->second.digest==digest && receipt->second.published;
            if(!accepted)if(auto session=active_sessions_.find(sid);session!=active_sessions_.end()) {
                auto found=session->second.steps.find(step);
                accepted=found!=session->second.steps.end() && found->second.terminal_executor==caller && found->second.terminal_digest==digest && found->second.terminal_published;
            }
            return accepted?ExecutionResult::ok("Terminal accepted",{{"terminal_accepted",true}}):ExecutionResult::error("Terminal not confirmed");
        }
        auto session=active_sessions_.find(sid);
        if(session==active_sessions_.end() || session->second.coordinator_uid!=caller || caller==context_.manifest().uuid)
            return ExecutionResult::error("Invalid activation coordinator");
        auto found=session->second.steps.find(step);
        if(found==session->second.steps.end())return ExecutionResult::error("Unknown activation");
        auto& info=found->second;const auto params=Json::parse(info.last_unit.params_json());
        if(request.value("activation_id",std::string())!=params.value("__execution_id",info.last_unit.emit_start_uuid()))
            return ExecutionResult::error("Stale activation identity");
        if((params.value("__dynamic_remote_v1",false) || params.value("__coordinator_terminal_v2",false)) &&
           (request.value("incarnation",std::string())!=execution_incarnation_ || params.value("__executor_incarnation",std::string())!=execution_incarnation_))
            return ExecutionResult::error("Executor incarnation changed; execution outcome unknown");
        if(op=="activation_status")return ExecutionResult::ok("Activation status",{{"admitted",info.launched},{"revoked",info.admission_revoked},{"interrupted",info.interrupt_requested}});
        if(op=="launch")return info.interrupt_requested || info.admission_revoked?ExecutionResult::error("Activation admission closed"):ExecutionResult::ok("Activation identity verified");
        if(op=="revoke") {
            if(info.launched)return ExecutionResult::error("Activation was admitted; transfer forbidden");
            info.admission_revoked=true;info.interrupt_requested=true;
            for(auto it=pending_tasks_.begin();it!=pending_tasks_.end();++it)if((*it)->unit.task_session_id()==sid && (*it)->unit.step_uuid()==step) {
                revoked=*it;revoked->cancel_flag->store(true);pending_tasks_.erase(it);break;
            }
        } else info.interrupt_requested=true;
    }
    task_control_->interrupt_executions(sid,{step});
    if(op=="revoke") {
        task_control_->complete_execution(sid,step,Json::object(),false,true,false);
        task_control_->publish_execution(sid,step);
        return ExecutionResult::ok("Admission revoked before execution",{{"not_started",true}});
    }
    interrupt_scope(sid,{step});
    return ExecutionResult::ok("Interrupt latched; await terminal receipt");
}

void TaskScheduler::publish_dynamic_terminal(TaskEvent event,const nlohmann::json& params,const std::string& signal) {
    const auto& sid=event.session_id;const auto& step=event.step_id;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);if(session==active_sessions_.end())return;
        auto& info=session->second.steps.at(step);
        info.result_committed=event.status=="COMPLETED";info.result_failed=!info.result_committed;
        info.skipped=event.status=="SKIPPED";
        if(event.status!="COMPLETED")exclude_cancelled_outputs(session->second,info.last_unit);
    }
    event.journal_cursor=0;
    if(event.execution_binding.is_object())event.execution_binding.erase("__trace_coordinator");
    if(event.status=="COMPLETED")task_control_->record_result(sid,step,event.result);
    emit_event(event);
    task_control_->publish_execution(sid,step);
    if(auto debug=debug_controller(sid)){debug->settled(step);debug_report(sid,debug);}
    if(event.status=="COMPLETED") {
        emit_step_result_facts(sid,step,params,event.result);
        handle_signal(signal,true,context_.manifest().uuid);transport_->broadcast_signal(signal,true);
    } else {
        task_control_->emit(sid,step,"__settled__",{{"status",event.status}});
        handle_signal(task_signal_key(sid,step+".__success__")+"#UNSELECTED",true,context_.manifest().uuid);
        if(event.status!="SKIPPED" && event.status!="CANCELLED" && !params.contains("__scope") && !params.contains("__parent_step_id") && !params.contains("__replica_policy")) {
            if(abort_session_internal(sid,true,event.error_detail.empty()?"Distributed execution failed":event.error_detail,event.error_class))
                transport_->broadcast_signal(sid+"_ABORT",false);
        }
    }
}

void TaskScheduler::settle_races(const std::string& sid) {
    using Json=nlohmann::json;
    struct Publication {TaskEvent event;Json params;std::string signal,group;};
    std::vector<Publication> publications;
    std::string failure;
    ErrorClass failure_class=ErrorClass::PrimitiveError;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);if(session==active_sessions_.end() || session->second.coordinator_uid!=context_.manifest().uuid)return;
        for(auto& [group,race]:session->second.races) {
            if(race.finalized)continue;
            const bool returned=race.terminals.size()==race.members.size();
            if(!returned && (!race.closing || std::chrono::steady_clock::now()<race.deadline))continue;
            bool confirmed=returned;
            for(const auto& member:race.members) {
                const auto state=task_control_->execution_state(sid,member);
                confirmed&=state.is_object() && state.value("terminal",false) && state.value("confirmed",false);
            }
            race.finalized=true;
            if(!confirmed || race.winner.empty()) {
                if(!confirmed) {failure="Race stop unconfirmed; execution outcome unknown";failure_class=ErrorClass::Transport;}
                else if(failure.empty())failure="All race candidates failed";
                continue;
            }
            for(const auto& member:race.members)if(member!=race.winner) {
                auto event=race.terminals.at(member);event.status="SKIPPED";event.error_class=ErrorClass::None;
                event.result={{"reason","race_lost"},{"winner",race.winner}};
                auto& info=session->second.steps.at(member);
                publications.push_back({event,Json::parse(info.last_unit.params_json()),info.last_unit.emit_success_uuid(),{}});
            }
            const auto& info=session->second.steps.at(race.winner);
            publications.push_back({race.terminals.at(race.winner),Json::parse(info.last_unit.params_json()),info.last_unit.emit_success_uuid(),group});
        }
    }
    if(!failure.empty()) {
        if(abort_session_internal(sid,true,failure,failure_class))transport_->broadcast_signal(sid+"_ABORT",false);
        return;
    }
    for(auto& p:publications) {
        publish_dynamic_terminal(p.event,p.params,p.signal);
        if(!p.group.empty()) {handle_signal(p.group,true,context_.manifest().uuid);transport_->broadcast_signal(p.group,true);}
    }
}

r2r::core::ExecutionResult TaskScheduler::handle_dynamic_terminal(const nlohmann::json& request,const std::string& caller,bool coordinator_not_started) {
    using Json=nlohmann::json;
    const auto sid=request.at("session_id").get<std::string>(),step=request.at("step_id").get<std::string>();
    if(request.dump().size()>65536)return ExecutionResult::error("Dynamic terminal exceeds 64 KiB");
    auto event=TaskEvent::from_json(request.at("event"));
    if(event.session_id!=sid || event.step_id!=step || (!coordinator_not_started && event.node_uid!=caller) ||
       (event.status!="COMPLETED" && event.status!="FAILED" && event.status!="TIMEOUT" && event.status!="CANCELLED" && event.status!="KILLED" && event.status!="SKIPPED"))
        return ExecutionResult::error("Invalid dynamic terminal identity or status");
    r2r::transport::StreamSha256 hash;const auto encoded=request.dump();hash.update(encoded.data(),encoded.size());
    const auto digest=hash.finalize();if(digest.empty())return ExecutionResult::error("Receipt digest unavailable");
    const ReceiptKey key{sid,step};std::string signal;Json params;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        if(auto previous=terminal_receipts_.find(key);previous!=terminal_receipts_.end()) {
            if(previous->second.executor!=caller || previous->second.digest!=digest)return ExecutionResult::error("Conflicting terminal receipt");
            return previous->second.published?ExecutionResult::ok("Terminal already accepted"):ExecutionResult{false,"Terminal commit in progress",-1,{{"rpc_status","BUSY"}}};
        }
        auto session=active_sessions_.find(sid);
        if(session==active_sessions_.end() || session->second.coordinator_uid!=context_.manifest().uuid)return ExecutionResult::error("Dynamic coordinator unavailable");
        auto found=session->second.steps.find(step);if(found==session->second.steps.end())return ExecutionResult::error("Unknown dynamic activation");
        auto& info=found->second;params=Json::parse(info.last_unit.params_json());
        if(!info.terminal_digest.empty()) {
            if(info.terminal_executor!=caller || info.terminal_digest!=digest)return ExecutionResult::error("Conflicting terminal receipt");
            return info.terminal_published?ExecutionResult::ok("Terminal already accepted"):ExecutionResult{false,"Terminal commit in progress",-1,{{"rpc_status","BUSY"}}};
        }
        const bool local=caller==context_.manifest().uuid;
        if((coordinator_not_started && (!local || info.dispatch_attempted || !info.admission_revoked || !request.value("not_started",false))) ||
           (!coordinator_not_started && info.current_node_uid!=caller) || (!info.launched && !local && !request.value("not_started",false)) ||
           !(params.value("__dynamic_remote_v1",false) || params.value("__coordinator_terminal_v2",false)) ||
           request.at("completion")!=info.last_unit.emit_success_uuid() || event.action!=info.last_unit.primitive_name() ||
           request.value("activation_id",std::string())!=params.value("__execution_id",info.last_unit.emit_start_uuid()) ||
           request.value("incarnation",std::string())!=params.value("__executor_incarnation",execution_incarnation_))
            return ExecutionResult::error("Dynamic executor or activation mismatch");
        signal=info.last_unit.emit_success_uuid();event.task_name=session->second.task_name;
        event.execution_binding["activation_id"]=request["activation_id"];
        event.execution_binding["executor_incarnation"]=request["incarnation"];
        event.execution_binding.erase("execution_contract");
        if(params.contains("__execution_contract"))event.execution_binding["execution_contract"]=params["__execution_contract"];
        terminal_receipts_[key]={caller,request.at("completion").get<std::string>(),digest,false};terminal_receipt_order_.push_back(key);
        info.terminal_digest=digest;info.terminal_executor=caller;
        // Active step tombstones retain idempotency after bounded cache eviction.
        while(terminal_receipt_order_.size()>max_terminal_receipts) {
            terminal_receipts_.erase(terminal_receipt_order_.front());terminal_receipt_order_.pop_front();
        }
    }
    if(params.contains("__replica_policy"))task_control_->replicas().lost(sid,step);
    task_control_->begin_execution(sid,step);
    const bool interrupted=task_control_->complete_execution(sid,step,event.result,request.value("killed",false),request.value("not_started",false),event.status=="COMPLETED");
    if(interrupted && event.status=="COMPLETED")event.status="CANCELLED";
    std::vector<std::string> losers;
    if(params.contains("__race_winner")) {
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            auto session=active_sessions_.find(sid);if(session==active_sessions_.end())return ExecutionResult::error("Race session closed");
            auto& race=session->second.races.at(params["__race_winner"].get<std::string>());
            race.terminals.emplace(step,event);
            if(event.status=="COMPLETED" && race.winner.empty()) {
                race.winner=step;race.closing=true;race.deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(params.value("__stop_timeout_ms",5000));
                for(const auto& member:race.members)if(member!=step)losers.push_back(member);
            }
        }
        if(!losers.empty()) {task_control_->interrupt_executions(sid,losers);interrupt_scope(sid,losers);}
        settle_races(sid);
    } else publish_dynamic_terminal(event,params,signal);
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto receipt=terminal_receipts_.find(key);if(receipt!=terminal_receipts_.end())receipt->second.published=true;
        if(auto session=active_sessions_.find(sid);session!=active_sessions_.end())session->second.steps.at(step).terminal_published=true;
    }
    return ExecutionResult::ok("Dynamic terminal accepted");
}

bool TaskScheduler::handle_dispatch(const std::string& sid, const std::string& sch, const std::vector<r2r::proto::DistributedTaskUnit>& units, const nlohmann::json& step_map, bool foreach_stage, bool subgraph_stage, const std::string& remote_executor) {
    if (!accepting_.load()) {
        spdlog::warn("[Scheduler] 拒绝远端 dispatch（session={}）：工程重载中", sid);
        return false;
    }
    spdlog::info("[Scheduler] handle_dispatch: session={}, scheduler={}, units={}, step_map_size={}",
                 sid, sch, units.size(), step_map.size());
    if (!step_map.empty()) {
        spdlog::info("[Scheduler] step_map content: {}", step_map.dump());
    }

    std::vector<std::shared_ptr<RuntimeTask>> ready_to_launch;

    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);

        if (closed_sessions_.count(sid)) return false;
        // cancel is scoped to already existing RuntimeTasks (their flags persist).
        // Accepting a new remote session must not inherit the global stop latch.
        cancel_token_.store(false);
        if(foreach_stage && (!active_sessions_.count(sid) || (!subgraph_stage && !active_sessions_[sid].foreach_managed)))return false;
        if(!foreach_stage)for(const auto& [id,s]:active_sessions_)if(s.foreach_managed)return false;
        // Creates a record for session sent remotely (if not available)
        // This way the blob collection logic of run_unit can find session.
        if (!active_sessions_.count(sid)) {
            ActiveSession sess;
            sess.session_id = sid;
            sess.coordinator_uid = sch;
            const auto flags = units.empty() ? nlohmann::json::object() : nlohmann::json::parse(units.front().params_json());
            sess.distributed_results = flags.value(distributed_results_key, false);
            sess.coordinated_graph = flags.value(coordinated_graph_key, false);
            active_sessions_[sid] = sess;
            spdlog::debug("[Scheduler] Created session record for remote dispatch: {}", sid);
        }

        auto& admitted=active_sessions_.at(sid);
        for(const auto& unit:units) {
            auto params=nlohmann::json::parse(unit.params_json());
            if(sch!=context_.manifest().uuid && params.contains("__executor_incarnation") && params["__executor_incarnation"]!=execution_incarnation_)return false;
            if(remote_executor.empty() && (params.contains("__execution_contract") || params.contains("__resume_contract"))) {
                const auto actual=checkpoint_execution_contract(unit.primitive_name());
                if(params.value("__execution_contract",nlohmann::json())!=actual ||
                   (params.contains("__resume_contract") && params["__resume_contract"]!=actual))return false;
            }
        }
        std::set<std::string> duplicate_dynamic;
        for(const auto& unit:units) {
            if(sch==context_.manifest().uuid || !nlohmann::json::parse(unit.params_json()).value("__dynamic_remote_v1",false))continue;
            if(admitted.coordinator_uid!=sch)return false;
            auto previous=admitted.steps.find(unit.step_uuid());
            if(previous==admitted.steps.end() || previous->second.last_unit.primitive_name().empty())continue;
            if(previous->second.last_unit.SerializeAsString()!=unit.SerializeAsString())return false;
            duplicate_dynamic.insert(unit.step_uuid());
        }
        int added = 0;
        for (const auto& unit : units) {
            if(duplicate_dynamic.count(unit.step_uuid()))continue;
            auto rt = std::make_shared<RuntimeTask>();
            rt->unit = unit;
            if (auto debugger=debug_sessions_.find(sid); debugger!=debug_sessions_.end()) {
                rt->debugger=debugger->second; rt->capture_inputs=debug_capture_inputs_.count(sid);
            }

            spdlog::info("[Scheduler] Received unit: step_uuid={}, wait_for_uuids={}",
                        unit.step_uuid(), unit.wait_for_uuids_size());
            for (int i = 0; i < unit.wait_for_uuids_size(); ++i) {
                spdlog::info("  -> depends on signal: {}", unit.wait_for_uuids(i));
            }

            // Initialization Dependence
            for(const auto& dep : unit.wait_for_uuids()) rt->remaining_dependencies.insert(dep);
            for(const auto& stop : unit.stop_on_uuids()) rt->stop_conditions.insert(stop);
            for(const auto& node : unit.watchdog_node_uids()) rt->watchdog_nodes.insert(node);

            // Create placeholder records for dependent steps, mark schedule nodes
            // Use step_map to access information about dependent steps
            auto& sess = active_sessions_[sid];
            auto& local_info = sess.steps[unit.step_uuid()];
            if(local_info.admission_revoked)continue;
            local_info.dispatch_attempted=true;
            rt->remote_executor = remote_executor;
            rt->awaiting_launch = (sess.coordinated_graph || nlohmann::json::parse(unit.params_json()).value("__dynamic_remote_v1",false)) && sch != context_.manifest().uuid;
            local_info.last_unit = unit;
            if (task_control_) {
                task_control_->register_step(sid, unit.step_uuid(), nlohmann::json::parse(unit.params_json()));
                task_control_->register_execution(sid,unit.step_uuid(),rt->cancel_flag);
            }
            local_info.current_node_uid = remote_executor.empty() ? context_.manifest().uuid : remote_executor;
            for(const auto& dep_uuid : unit.wait_for_uuids()) {
                // Find step information from step_map that depends on the signal
                if (step_map.contains(dep_uuid)) {
                    std::string dep_step_id = step_map[dep_uuid]["step_id"];
                    std::string dep_node = step_map[dep_uuid]["node"];

                    if (!sess.steps.count(dep_step_id)) {
                        ActiveSession::StepInfo placeholder;
                        placeholder.current_node_uid = dep_node;
                        placeholder.last_unit.set_emit_success_uuid(dep_uuid);
                        sess.steps[dep_step_id] = placeholder;
                        spdlog::info("[Scheduler] Created placeholder for dep step '{}' on node {} (signal: {})",
                                   dep_step_id, dep_node, dep_uuid);
                    }
                }
            }

            // A visible record of the registration of the cessation conditions.
            // In the absence of this log, do you have a complete copy of stop_on_uuids at the far end?
            // Can't see: race-type losers don't leave any traces, but they'll have to run in reverse by chance.
            // With it, problems such as the loss of fields across nodes can be directly observed.
            if (!rt->stop_conditions.empty()) {
                spdlog::info("[Scheduler] Step '{}' 注册了 {} 个停止条件（race 模式）",
                             unit.step_uuid(), rt->stop_conditions.size());
            }

            try {
                auto j = nlohmann::json::parse(unit.params_json());
                rt->require_re_auction = j.value("__re_auction", false);
                rt->debug_trace=j.value("__debug_trace",false);
                if(rt->debug_trace) {
                    rt->capture_inputs=j.value("__debug_capture_inputs",false);
                    rt->capture_blobs=j.value("__debug_capture_blobs",false);
                }
                local_info.is_background = j.value("__background", false);
                local_info.dynamic_remote = j.value("__dynamic_remote_v1",false);
                if(local_info.interrupt_requested)rt->cancel_flag->store(true);
                if (sess.task_name.empty()) sess.task_name = j.value("__task_name", "");

                // Extract Policy
                if (j.contains("__policy")) {
                    auto p = j["__policy"];
                    rt->timeout_ms = p.value("timeout", 0);
                    rt->max_retries = p.value("retry", 0);
                    rt->retry_interval_ms = p.value("interval", 1000);
                } else if (j.contains("params") && j["params"].contains("__policy")) {
                    auto p = j["params"]["__policy"];
                    rt->timeout_ms = p.value("timeout", 0);
                    rt->max_retries = p.value("retry", 0);
                    rt->retry_interval_ms = p.value("interval", 1000);
                }

                // The extraction logic depends on the tree
                if (j.contains("__logic")) rt->dependency_logic = j["__logic"];
                else if (j.contains("params") && j["params"].contains("__logic")) rt->dependency_logic = j["params"]["__logic"];
                else rt->dependency_logic = true;
            } catch(...) {}

            // Replay successful signals which arrived before dispatch registration.
            for (const auto& dep : rt->remaining_dependencies)
                if (processed_signals_.count(dep)) rt->satisfied_signals.insert(dep);
            bool stopped = false;
            for (const auto& stop : rt->stop_conditions)
                if (processed_signals_.count(stop)) stopped = true;
            if (rt->awaiting_launch) {
                pending_tasks_.push_back(rt);
            } else if (stopped) {
                rt->cancel_flag->store(true);
            } else if (rt->remaining_dependencies.empty() ||
                       ((rt->dependency_logic.is_boolean()
                         ? std::all_of(rt->remaining_dependencies.begin(), rt->remaining_dependencies.end(),
                             [&](const auto& dep) { return rt->satisfied_signals.count(dep); })
                         : evaluate_logic(rt->dependency_logic, rt->satisfied_signals, sess.impossible_signals)) &&
                        (!rt->remaining_dependencies.count(sid + "_START") ||
                         rt->satisfied_signals.count(sid + "_START")))) {
                rt->remaining_dependencies.clear();
                rt->is_running = true;
                ready_to_launch.push_back(rt);
            } else {
                pending_tasks_.push_back(rt);
            }

            added++;
        }
        log_banner("PLAN RECEIVED | Session: " + sid + " | Units: " + std::to_string(added), '*');
    }

    // Immediate implementation of non-dependent tasks
    for (auto& t : ready_to_launch) {
        if (t->require_re_auction) handle_re_auction(t);
        else run_unit(t);
    }

    return true;
}

// -----------------------------------------------------------------------------
// [ Runtime ] signal processing core & WebSocket status reported
// -----------------------------------------------------------------------------
void TaskScheduler::handle_signal(const std::string& uuid, bool success, const std::string& src) {
    spdlog::debug("[Scheduler] handle_signal called: uuid={}, success={}, src={}", uuid, success, src);

    constexpr const char* unselected = "#UNSELECTED";
    const bool impossible_event=uuid.size()>11 && uuid.compare(uuid.size()-11,11,unselected)==0;
    if (impossible_event) {
        std::vector<TaskEvent> skipped;
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            for (auto& [sid, session] : active_sessions_) {
                if (uuid.rfind("@task/" + sid + "/", 0) != 0) continue;
                if (!session.impossible_signals.insert(uuid.substr(0,uuid.size()-11)).second) continue;
                bool changed = true;
                while (changed) {
                    changed = false;
                    for (auto it = pending_tasks_.begin(); it != pending_tasks_.end();) {
                        const auto& task = *it;
                        if (task->awaiting_launch || task->unit.task_session_id() != sid ||
                            dependency_possible(task->dependency_logic, session.impossible_signals)) { ++it; continue; }
                        const auto& unit = task->unit;
                        exclude_cancelled_outputs(session, unit);
                        session.impossible_signals.insert(task_signal_key(sid, unit.step_uuid()+".__success__"));
                        auto& info = session.steps.at(unit.step_uuid());
                        if (session.coordinated_graph) info.skipped = true;
                        else session.pending_terminal_signals.erase(unit.emit_success_uuid());
                        TaskEvent event;
                        event.session_id=sid; event.task_name=session.task_name; event.step_id=unit.step_uuid();
                        event.action=unit.primitive_name(); event.node_uid=info.current_node_uid;
                        event.status="SKIPPED"; event.timestamp_us=context_.time().get_time_us();
                        event.result={{"reason","unselected_branch"}};
                        skipped.push_back(std::move(event));
                        it=pending_tasks_.erase(it); changed=true;
                    }
                }
            }
        }
        for (const auto& event : skipped) {
            emit_event(event);
            if(task_control_) {
                task_control_->complete_execution(event.session_id,event.step_id,nlohmann::json::object());
                task_control_->publish_execution(event.session_id,event.step_id);
                task_control_->emit(event.session_id,event.step_id,"__settled__",{{"status","SKIPPED"}});
            }
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            const auto session = active_sessions_.find(event.session_id);
            if (session != active_sessions_.end() && session->second.coordinated_graph)
                session->second.pending_terminal_signals.erase(session->second.steps.at(event.step_id).last_unit.emit_success_uuid());
        }
        // Continue through the session completion check with a unique progress
        // key; this is not the skipped step's success signal.
    }

    // Session control signals must be processed even after this node's local
    // cancel latch is set. Otherwise cancel_all() broadcasts _CANCEL but the
    // receiver returns before reaching the control branch.
    // Session completion is owned by its coordinator, cancellation by a known
    // participant. Do not infer a remote session's terminal state from local steps.
    for (const auto& suffix : {std::string("_COMPLETE"), std::string("_CANCEL")}) {
        if (uuid.size() > suffix.size() && uuid.compare(uuid.size()-suffix.size(), suffix.size(), suffix)==0) {
            const auto sid = uuid.substr(0, uuid.size()-suffix.size());
            bool allowed = false;
            bool coordinator = false;
            {
                std::lock_guard<std::mutex> lock(tasks_mutex_);
                auto it = active_sessions_.find(sid);
                if (it != active_sessions_.end()) {
                    coordinator = it->second.coordinator_uid == context_.manifest().uuid;
                    allowed = src == it->second.coordinator_uid;
                    if (suffix == "_CANCEL") for (const auto& [id, info] : it->second.steps)
                        allowed = allowed || src == info.current_node_uid;
                }
            }
            if (allowed) {
                if (suffix == "_CANCEL" && coordinator) abort_session_internal(sid);
                else finish_session(sid, suffix == "_COMPLETE" ? "SESSION_COMPLETED" : "SESSION_CANCELLED");
                // An executor may cancel the session; coordinator fans that
                // terminal decision out to every other participant.
                if (coordinator && suffix == "_CANCEL")
                    transport_->broadcast_signal(sid + "_CANCEL", true);
            }
            return;
        }
    }

    if (cancel_token_.load()) return;

    // Process global breakup signal
    if (uuid.size() > 6 && uuid.substr(uuid.size() - 6) == "_ABORT") {
        std::string target_sid = uuid.substr(0, uuid.size() - 6);
        spdlog::warn("[Signal] Received GLOBAL ABORT command for Session {}", target_sid);
        // Due_to_failure=true:_ABORT has only one generator - recover_step
        // "Step failed and unable to resume" branch (only broadcast_signal (sid+"_ABOT") in this document).
        // That means that _ABORT must have failed somewhere in the cluster, and no one has voluntarily cancelled it.
        // Remarkable cancellation goes to cancel_all(), not this way.
        abort_session_internal(target_sid, /*due_to_failure=*/true);
        return;
    }

    // Parsing the signal with the time stamp (Name@Timestamp)
    std::string real_signal_name = impossible_event?uuid.substr(0,uuid.size()-11):uuid;
    constexpr std::string_view unconfirmed_suffix = "#UNCONFIRMED";
    const bool unconfirmed = !success && real_signal_name.size() > unconfirmed_suffix.size() &&
        real_signal_name.compare(real_signal_name.size() - unconfirmed_suffix.size(), unconfirmed_suffix.size(), unconfirmed_suffix) == 0;
    if (unconfirmed) real_signal_name.resize(real_signal_name.size() - unconfirmed_suffix.size());
    int64_t target_time_us = 0;
    size_t at_pos = uuid.rfind('@');
    if (at_pos != std::string::npos && at_pos > 0) {
        try { real_signal_name = uuid.substr(0, at_pos); target_time_us = std::stoll(uuid.substr(at_pos + 1)); }
        catch (...) { real_signal_name = uuid; }
    }

    // =========================================================================
    // [Keys] Active broadcasting task execution (Monitor Status Broadcasting)
    //
    // Here you can recheck the status of the remote step by uuid. The session that supports the result will also record the business output identified by the co-ordinater.
    //
    // The steps taken by this node itself have to skip: run_unit has already sent more full-text events, and it has to be done by the end of the year.
    // The signal is broadcast and the transmitting party will receive it itself, and the same step will be recorded twice.
    // The symptoms are measured as completed_steps=2 and total_steps=1 (one step cannot be completed twice).
    // RUNNING/COMPLETED appears in two rows each in the landing log.
    //
    // I used to say here, "Status is the same, not the same" -- that's wrong:
    // Non-conflict does not amount to non-repetition, and numbers are counted twice.
    //
    // Collect and send separation: emit_event has to write files, send Zenoh, do it in tasks_mutex_
    // The dispatch main path is stuck on IO.
    // =========================================================================
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        for (auto& [sid, session] : active_sessions_) {
            if (!session.distributed_results || session.coordinator_uid != context_.manifest().uuid) continue;
            for (auto& [step, info] : session.steps) {
                if (info.current_node_uid == session.coordinator_uid) continue;
                if (real_signal_name == info.last_unit.emit_success_uuid() &&
                    (!info.result_committed || src != session.coordinator_uid)) return;
                if (real_signal_name == info.last_unit.emit_fail_uuid()) {
                    if (info.result_committed || info.result_failed || src != info.current_node_uid ||
                        (session.coordinated_graph && !info.launched)) return;
                    info.result_failed = true;
                }
            }
        }
        if (processed_signals_.count(uuid)) return;
        if (success) {
            processed_signals_.insert(uuid);
            processed_signal_order_.push_back(uuid);
            // Bounded early-signal latch (never unbounded for resident workloads).
            while (processed_signal_order_.size() > 16384) {
                processed_signals_.erase(processed_signal_order_.front());
                processed_signal_order_.pop_front();
            }
        }
    }
    std::vector<TaskEvent> pending_events;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        const std::string my_uid = context_.manifest().uuid;

        for (const auto& [sess_id, sess_info] : active_sessions_) {
            for (const auto& [step_id, info] : sess_info.steps) {

                // Locally executed steps are taken by run_unit and are not repeated here.
                // By carrying nodes rather than the source of the signal: the signal's src will be in some path.
                // Transmit the node, and current_node_uid is always the real one.
                if (info.current_node_uid == my_uid) continue;
                if(info.dynamic_remote)continue;

                std::string status_str = "";
                // Determines whether the signal corresponds to a life cycle event of the current task
                if (real_signal_name == info.last_unit.emit_start_uuid()) {
                    if(debug_sessions_.count(sess_id))continue;
                    status_str = "RUNNING";
                }
                else if (real_signal_name == info.last_unit.emit_success_uuid()) {
                    status_str = "COMPLETED";


                }
                else if (real_signal_name == info.last_unit.emit_fail_uuid()) {
                    status_str = "FAILED";
                }

                if (!status_str.empty()) {
                    TaskEvent e;
                    e.session_id = sess_id;
                    e.task_name = sess_info.task_name;
                    e.step_id = step_id;
                    e.node_uid = info.current_node_uid;
                    e.action = info.last_unit.primitive_name();
                    e.status = status_str;
                    e.timestamp_us = context_.time().get_time_us();
                    if(status_str=="COMPLETED" && info.telemetry.is_object()) {
                        e.duration_ms=info.telemetry.value("duration_ms",int64_t(0));
                        e.attempt=info.telemetry.value("attempt",1);e.max_retries=info.telemetry.value("max_retries",0);
                        e.timestamp_us=info.telemetry.value("timestamp_us",e.timestamp_us);
                    }
                    if (status_str == "COMPLETED" && sess_info.distributed_results &&
                        sess_info.coordinator_uid == my_uid && info.result_committed)
                        if (auto value = task_control_->step_result(sess_id, step_id)) e.result = std::move(*value);
                    // Failed classification: This path only knows that "a long-range failure" cannot be based on a classification.
                    // The standard PRIMITIVE_ERROR would be made up -- the remote end could be time-out, possibly out of line.
                    // So None stays and explains the source in detail so that the model knows that it's going to check that node.
                    if (status_str == "FAILED" && unconfirmed) {
                        e.error_class = ErrorClass::Transport;
                        e.error_detail = "Remote result not confirmed; execution outcome unknown";
                    } else if (status_str == "FAILED") {
                        e.error_detail = "远端节点 " + info.current_node_uid +
                                         " 报告步骤失败（分类需查该节点日志）";
                    }
                    pending_events.push_back(std::move(e));

                    spdlog::info("[Monitor] Status: {}/{}: {}", sess_id, step_id, status_str);
                }
            }
        }
    }
    for (const auto& e : pending_events) {
        std::shared_ptr<SessionDebugger> controller;
        if(debug_session_count_.load(std::memory_order_relaxed))controller=debug_controller(e.session_id);
        if(controller && (e.status=="COMPLETED" || e.status=="FAILED" || e.status=="CANCELLED")) {
            controller->settled(e.step_id); debug_report(e.session_id,controller);
        }
        emit_event(e);
    }
    // =========================================================================

    // Failure to address: trigger recovery mechanisms
    std::set<std::string> failed_bound_sessions;
    if (!success) {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        for (const auto& [sess_id, sess_info] : active_sessions_) {
            if (sess_info.coordinator_uid != context_.manifest().uuid) continue;
            for (const auto& [step_id, info] : sess_info.steps) {
                if (info.last_unit.emit_fail_uuid() == real_signal_name) {
                    spdlog::warn("[Recovery] Detected failure of step {}. Initiating recovery...", step_id);
                    if (sess_info.distributed_results) failed_bound_sessions.insert(sess_id);
                    else if(!sess_info.arbitration_managed && !nlohmann::json::parse(info.last_unit.params_json()).value("__composition_leaf",false)) std::thread([this, sess_id, step_id](){ recover_step(sess_id, step_id); }).detach();
                }
            }
        }
    }
    for (const auto& sid : failed_bound_sessions) {
        abort_session_internal(sid, true);
        transport_->broadcast_signal(sid + "_ABORT", false);
    }

    // Successfully processed: check if Session is complete and if Reinject is needed
    std::string task_to_reinject = "";
    std::vector<std::string> completed_sessions;
    // The name of the session must be captured in the lock: immediately following it, it's an event_sessions_.
    // The only way to find a session name after the lock is out is to get empty strings.
    if (success) {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        std::vector<std::string> sessions_to_remove;
        for (auto& [sess_id, sess_info] : active_sessions_) {
            if (sess_info.coordinator_uid != context_.manifest().uuid) continue;
            if (!sess_info.has_terminal_conditions) continue;
            if (sess_info.pending_terminal_signals.count(real_signal_name) || sess_info.pending_terminal_signals.empty()) {
                sess_info.pending_terminal_signals.erase(real_signal_name);
                if (sess_info.pending_terminal_signals.empty() && !sess_info.foreach_managed) {
                    spdlog::info("[Scheduler] Session {} COMPLETED.", sess_id);
                    if (sess_info.reinject) task_to_reinject = sess_info.task_name;
                    sessions_to_remove.push_back(sess_id);
                }
            }
        }
        // finish_session takes care of flags, journal and remote completion.

        completed_sessions = sessions_to_remove;
    }

    for (const auto& sid : completed_sessions) {
        finish_session(sid, "SESSION_COMPLETED");
        transport_->broadcast_signal(sid + "_COMPLETE", true);
    }

    if (!task_to_reinject.empty() && !cancel_token_.load()) {
        spdlog::info("[Scheduler] >>> Auto Re-injecting Task: {} <<<", task_to_reinject);
        std::thread([this, task_to_reinject]() {
             std::this_thread::sleep_for(std::chrono::milliseconds(100));
             this->execute_task(task_to_reinject);
        }).detach();
    }

    // Reliance on satisfaction check: activate Pending task
    std::vector<std::shared_ptr<RuntimeTask>> ready_immediately;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);

        for (auto it = pending_tasks_.begin(); it != pending_tasks_.end(); ) {
            auto& t = *it;
            if (t->awaiting_launch) { ++it; continue; }
            // Check cessation conditions
            if (t->stop_conditions.count(real_signal_name)) {
                spdlog::warn("[Scheduler] Pending task {} CANCELLED by signal {}", t->unit.primitive_name(), real_signal_name);
                it = pending_tasks_.erase(it);
                continue;
            }

            // Check Dependency
            const auto active = active_sessions_.find(t->unit.task_session_id());
            if (active == active_sessions_.end()) { ++it; continue; }
            const auto& session = active->second;
            if (t->remaining_dependencies.count(real_signal_name) ||
                (impossible_event && uuid.rfind("@task/" + session.session_id + "/", 0) == 0)) {
                if(!impossible_event)t->satisfied_signals.insert(real_signal_name);

                // Calculate logic depends on
                if ((t->dependency_logic.is_boolean()
                     ? std::all_of(t->remaining_dependencies.begin(), t->remaining_dependencies.end(),
                         [&](const auto& dep) { return t->satisfied_signals.count(dep); })
                         : evaluate_logic(t->dependency_logic, t->satisfied_signals, session.impossible_signals)) &&
                    (!t->remaining_dependencies.count(t->unit.task_session_id() + "_START") ||
                     t->satisfied_signals.count(t->unit.task_session_id() + "_START"))) {
                    // Check Time Barrier
                    int64_t now_us = context_.time().get_time_us();
                    int64_t wait_us = 0;
                    if (target_time_us > 0) wait_us = target_time_us - now_us;

                    if (t->unit.signal_delays_ms().count(real_signal_name)) {
                        wait_us += (int64_t)t->unit.signal_delays_ms().at(real_signal_name) * 1000;
                    }

                    if (wait_us > 0) {
                        spdlog::info("[Scheduler] Time Barrier: Wait {:.2f}ms for '{}'", wait_us / 1000.0, real_signal_name);
                        std::thread([this, t, real_signal_name, wait_us]() {
                            std::this_thread::sleep_for(std::chrono::microseconds(wait_us));
                            this->satisfy_dependency(t, real_signal_name);
                        }).detach();
                        ++it;
                    } else {
                        t->remaining_dependencies.clear();
                        t->is_running = true;
                        ready_immediately.push_back(t);
                        it = pending_tasks_.erase(it);
                    }
                } else {
                    ++it;
                }
            } else ++it;
        }

        // Check for stop conditions for running tasks (, e. g. Race Mode, successful )
        std::vector<std::string> to_remove_running;
        for (auto& [step_id, task] : running_tasks_) {
            if (task->stop_conditions.count(real_signal_name)) {
                spdlog::warn("[Scheduler] Running task {} KILLED by signal {}", step_id, real_signal_name);
                if (task->cancel_flag) task->cancel_flag->store(true);

                // And ask the process pool to be cancelled: cancel_flag will only check the C++ execution path, and
                // Multiprocess Python in original is checking the cancellation form in shared memory -- both are each other.
                // Independent mechanism. If only cancel_flag, the race model loses until
                // This post is part of our special coverage Syria Protests 2011.
                // PythonProcessPool::cancel_step was a zero caller before.
                //
                // tasks_mutex_ -> pool_mutex_: The process pool does not have a scheduler reference.
                // It's not locked in reverse, so it's not a ring.
                r2r::core::PythonProcessPool::instance().cancel_step(
                    task->unit.task_session_id(), task->unit.step_uuid());

                to_remove_running.push_back(step_id);
            }
        }
        for (const auto& id : to_remove_running) running_tasks_.erase(id);
    }

    // Carry out readiness tasks
    for (auto& t : ready_immediately) {
        if (t->require_re_auction) handle_re_auction(t);
        else run_unit(t);
    }
}

void TaskScheduler::satisfy_dependency(std::shared_ptr<RuntimeTask> task, const std::string& uuid) {
    std::shared_ptr<RuntimeTask> ready_task = nullptr;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto it = std::find(pending_tasks_.begin(), pending_tasks_.end(), task);
        if (it == pending_tasks_.end()) return;

        task->remaining_dependencies.clear();
        task->is_running = true;
        ready_task = task;
        pending_tasks_.erase(it);
    }
    if (ready_task) {
        if (ready_task->require_re_auction) handle_re_auction(ready_task);
        else run_unit(ready_task);
    }
}

// -----------------------------------------------------------------------------
// [ characteristic ] Re-competitive logic (Re-Auction)
// -----------------------------------------------------------------------------
void TaskScheduler::handle_re_auction(std::shared_ptr<RuntimeTask> task) {
    context_.thread_pool().enqueue([this,task] {
        const auto sid=task->unit.task_session_id(),step=task->unit.step_uuid(),local=context_.manifest().uuid;
        try {
            TaskRequest req;std::string old;
            {
                std::lock_guard<std::mutex> lock(tasks_mutex_);
                auto session=active_sessions_.find(sid);if(session==active_sessions_.end() || closed_sessions_.count(sid))return;
                auto& info=session->second.steps.at(step);
                if(info.interrupt_requested || task->cancel_flag->load()) {task->cancel_flag->store(true);}
                if(info.launched)return;
                req=info.original_req;old=info.current_node_uid;
            }
            if(task->cancel_flag->load()) {skip_scope_step(task);return;}
            req.cancelled=[cancel=task->cancel_flag]{return cancel->load();};
            auto result=collab_manager_.auction_task(req);
            if(task->cancel_flag->load()) {skip_scope_step(task);return;}
            if(!result.successful || result.winner_uid==old) {task->require_re_auction=false;run_unit(task);return;}
            auto params=nlohmann::json::parse(task->unit.params_json());
            // An ambiguous revoke never grants execution to a replacement.
            if(old!=local) {
                auto revoked=task_rpc(*transport_,local,old,{{"op","revoke"},{"session_id",sid},{"step_id",step},
                    {"activation_id",params.value("__execution_id",task->unit.emit_start_uuid())},{"incarnation",params.value("__executor_incarnation",std::string())}});
                if(!revoked.success || !revoked.data.value("not_started",false))throw std::runtime_error("old admission revocation unconfirmed; transfer forbidden");
            }
            bool interrupted=false;
            {
                std::lock_guard<std::mutex> lock(tasks_mutex_);
                auto session=active_sessions_.find(sid);if(session==active_sessions_.end() || closed_sessions_.count(sid))return;
                auto& info=session->second.steps.at(step);
                if(info.launched)return;
                // Local admission is still held by this proxy; a remote revoke
                // has just proven the old activation cannot execute.
                info.dispatch_attempted=false;
                interrupted=info.interrupt_requested || task->cancel_flag->load();
                if(!interrupted)info.current_node_uid=result.winner_uid;
            }
            if(interrupted) {interrupt_scope(sid,{step});return;}
            auto unit=task->unit;unit.clear_wait_for_uuids();params["__logic"]=true;params["__re_auction"]=false;
            params["__execution_id"]=generate_uuid();params.erase("__executor_incarnation");
            if(result.winner_uid==local)params.erase("__dynamic_remote_v1");
            unit.set_params_json(params.dump());
            TaskEvent event;event.session_id=sid;event.step_id=step;event.status="ASSIGNMENT_CHANGED";event.node_uid=local;
            event.timestamp_us=context_.time().get_time_us();event.result={{"old_node",old},{"new_node",result.winner_uid},{"previous_not_started",true},{"activation_id",params["__execution_id"]}};emit_event(event);
            if(!dispatch_dynamic_unit(sid,unit,true))throw std::runtime_error("replacement admission unconfirmed; no local fallback");
        } catch(const std::exception& error) {
            if(abort_session_internal(sid,true,error.what(),ErrorClass::Transport))transport_->broadcast_signal(sid+"_ABORT",false);
        }
    });
}

// -----------------------------------------------------------------------------
// [ Bottom ] run_unit ( contains timeout, retry and custom signals )
// -----------------------------------------------------------------------------
// Caller holds tasks_mutex_. The scoped success key itself is inserted by
// handle_signal, which then propagates exclusion through ordinary dependencies.
void exclude_cancelled_outputs(ActiveSession& session,const r2r::proto::DistributedTaskUnit& unit) {
    const auto& sid=unit.task_session_id();const auto& step=unit.step_uuid();
    session.impossible_signals.insert(unit.emit_success_uuid());
    const auto params=nlohmann::json::parse(unit.params_json());
    const auto emits=params.value("__port_mappings__",nlohmann::json::object()).value("emits",nlohmann::json::object());
    for(const auto& port:emits.items()) {
        session.impossible_signals.insert(task_signal_key(sid,step+"."+port.key()));
        if(port.value().is_string())session.impossible_signals.insert(task_signal_key(sid,port.value().get<std::string>()));
    }
    if (params.contains("__branches")) {
        session.impossible_signals.insert(task_signal_key(sid, step+".result"));
        for (const auto& port : params["__branches"]["cases"].items())
            session.impossible_signals.insert(task_signal_key(sid, step+"."+port.key()));
    }
    if(is_task_control(unit.primitive_name()))for(const auto* port:{"result","passed","rejected","unknown","match","no_match","uncertain"})
        session.impossible_signals.insert(task_signal_key(sid,step+"."+port));
}
void TaskScheduler::skip_scope_step(const std::shared_ptr<RuntimeTask>& task) {
    const auto sid=task->unit.task_session_id(),step=task->unit.step_uuid();
    TaskEvent event;event.session_id=sid;event.step_id=step;event.action=task->unit.primitive_name();
    event.node_uid=context_.manifest().uuid;event.status="SKIPPED";
    event.result={{"reason","phase_interrupted"}};event.timestamp_us=context_.time().get_time_us();
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto it=active_sessions_.find(sid);if(it==active_sessions_.end())return;
        event.task_name=it->second.task_name;
        it->second.pending_terminal_signals.erase(task->unit.emit_success_uuid());
        exclude_cancelled_outputs(it->second,task->unit);
        running_tasks_.erase(sid+"/"+step);
    }
    task_control_->complete_execution(sid,step,nlohmann::json::object(),false,true);
    const auto params=nlohmann::json::parse(task->unit.params_json());
    if(params.value("__dynamic_remote_v1",false) || params.value("__coordinator_terminal_v2",false)) {
        send_dynamic_terminal(task->unit,event,false,true);
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);
        if(session!=active_sessions_.end() && session->second.coordinator_uid==context_.manifest().uuid)return;
    }
    emit_event(event);
    task_control_->publish_execution(sid,step);
    task_control_->emit(sid,step,"__settled__",{{"status","SKIPPED"}});
    handle_signal(task_signal_key(sid,step+".__success__")+"#UNSELECTED",true,context_.manifest().uuid);
}
void TaskScheduler::interrupt_scope(const std::string& sid,const std::vector<std::string>& members) {
    const std::set<std::string> selected(members.begin(),members.end());
    std::vector<std::shared_ptr<RuntimeTask>> pending;
    std::vector<std::pair<r2r::proto::DistributedTaskUnit,std::string>> unadmitted;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        for(auto it=pending_tasks_.begin();it!=pending_tasks_.end();) {
            const auto& t=*it;
            if(t->unit.task_session_id()==sid && selected.count(t->unit.step_uuid())) {
                pending.push_back(t);it=pending_tasks_.erase(it);
            } else ++it;
        }
        // Execution records stay alive until the executing thread publishes its
        // terminal result. Removing a record is never evidence of a device stop.
        auto session=active_sessions_.find(sid);
        if(session!=active_sessions_.end())for(const auto& member:members) {
            auto info=session->second.steps.find(member);
            if(info!=session->second.steps.end()) {
                auto& state=info->second;state.interrupt_requested=true;
                const auto params=nlohmann::json::parse(state.last_unit.params_json());
                if(session->second.coordinator_uid==context_.manifest().uuid && !state.dispatch_attempted && !state.admission_revoked &&
                   (params.value("__dynamic_remote_v1",false) || params.value("__coordinator_terminal_v2",false))) {
                    state.admission_revoked=true;unadmitted.emplace_back(state.last_unit,state.current_node_uid);
                }
            }
        }
        for(const auto& member:members) {
            auto it=running_tasks_.find(sid+"/"+member);
            if(it!=running_tasks_.end())it->second->cancel_flag->store(true);
        }
    }
    for(const auto& [unit,node]:unadmitted) {
        const auto params=nlohmann::json::parse(unit.params_json());
        TaskEvent event;event.session_id=sid;event.step_id=unit.step_uuid();event.action=unit.primitive_name();
        event.node_uid=node;event.status="SKIPPED";event.timestamp_us=context_.time().get_time_us();event.result={{"reason","not_admitted"}};
        nlohmann::json request={{"op","dynamic_terminal"},{"session_id",sid},{"step_id",unit.step_uuid()},
            {"completion",unit.emit_success_uuid()},{"event",event.to_json()},{"killed",false},{"not_started",true},
            {"activation_id",params.value("__execution_id",unit.emit_start_uuid())},
            {"incarnation",params.value("__executor_incarnation",execution_incarnation_)}};
        handle_dynamic_terminal(request,context_.manifest().uuid,true);
    }
    if(auto debugger=debug_controller(sid)) {
        // Marks the flags shared by parked RuntimeTasks before releasing them
        // through the cancellation path; no primitive is invoked.
        task_control_->interrupt_executions(sid,members);
        debugger->interrupt(members);
    }
    std::vector<std::pair<std::string,std::string>> remote;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto session=active_sessions_.find(sid);
        if(session!=active_sessions_.end() && session->second.coordinator_uid==context_.manifest().uuid)
            for(const auto& member:members) {
                auto info=session->second.steps.find(member);
                if(info!=session->second.steps.end() && info->second.current_node_uid!=context_.manifest().uuid && !info->second.admission_revoked && (info->second.launched || info->second.dynamic_remote))
                    remote.emplace_back(info->second.current_node_uid,member);
            }
    }
    for(const auto& [node,step]:remote)context_.thread_pool().enqueue([this,sid,node,step] {
        nlohmann::json request={{"op","interrupt"},{"session_id",sid},{"step_id",step}};
        {std::lock_guard<std::mutex> lock(tasks_mutex_);auto session=active_sessions_.find(sid);
         if(session==active_sessions_.end())return;
         const auto& unit=session->second.steps.at(step).last_unit;
         auto params=nlohmann::json::parse(unit.params_json());
         request["activation_id"]=params.value("__execution_id",unit.emit_start_uuid());
         request["incarnation"]=params.value("__executor_incarnation",std::string());}
        auto result=task_rpc(*transport_,context_.manifest().uuid,node,request);
        if(!result.success)spdlog::warn("Stop unconfirmed for {}/{} on {}: {}",sid,step,node,result.message);
    });
    for(const auto& member:members)r2r::core::PythonProcessPool::instance().cancel_step(sid,member);
    for(const auto& task:pending)if(task->remote_executor.empty())skip_scope_step(task);
}
void TaskScheduler::run_unit(std::shared_ptr<RuntimeTask> task) {
    if (task->debugger && !task->debug_admitted) {
        auto params=nlohmann::json::parse(task->unit.params_json());
        const bool resident=params.value("channel",std::string())=="task_services" ||
            params.value("__background",false);
        const bool structural=resident || params.contains("__composition") ||
            task->unit.primitive_name()=="R2R.Control.Flow" || task->unit.primitive_name()=="R2R.Control.Barrier";
        const auto definition=params.value("__definition_id",task->unit.step_uuid());
        auto launch=[this,task] { task->debug_admitted=true; run_unit(task); };
        if (!task->debugger->admit(task->unit.step_uuid(),structural,std::move(launch),definition)) {
            debug_report(task->unit.task_session_id(),task->debugger); return;
        }
        task->debug_admitted=true;
        debug_report(task->unit.task_session_id(),task->debugger);
    }
    if (task->debugger && task->cancel_flag->load()) {
        task->debugger->settled(task->unit.step_uuid());
        debug_report(task->unit.task_session_id(),task->debugger);
        skip_scope_step(task);
        return;
    }
    if (!task->remote_executor.empty()) {
        const auto sid = task->unit.task_session_id();
        const auto step = task->unit.step_uuid();
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            const auto session = active_sessions_.find(sid);
            if (session == active_sessions_.end()) return;
            auto& info = session->second.steps.at(step);
            if (info.launched || info.skipped) return;
            info.launched = true;
        }
        context_.thread_pool().enqueue([this, sid, step, node = task->remote_executor, cancel = task->cancel_flag] {
            const auto needed = [&] {
                std::lock_guard<std::mutex> lock(tasks_mutex_);
                const auto session = active_sessions_.find(sid);
                if (session == active_sessions_.end()) return false;
                const auto& info = session->second.steps.at(step);
                return !info.result_committed && !info.result_failed;
            };
            nlohmann::json request={{"op",cancel->load()?"interrupt":"launch"},{"session_id",sid},{"step_id",step}};
            {std::lock_guard<std::mutex> lock(tasks_mutex_);auto session=active_sessions_.find(sid);
             if(session==active_sessions_.end())return;
             const auto& unit=session->second.steps.at(step).last_unit;
             const auto params=nlohmann::json::parse(unit.params_json());
             request["activation_id"]=params.value("__execution_id",unit.emit_start_uuid());
             request["incarnation"]=params.value("__executor_incarnation",std::string());}
            const auto receipt = task_rpc(*transport_, context_.manifest().uuid, node, request, needed);
            if (receipt.success) return;
            const auto detail = "Admission not confirmed for step '" + step + "' on " + node +
                "; execution outcome unknown: " + receipt.message;
            if (abort_session_internal(sid, true, detail, ErrorClass::Transport, node, step))
                transport_->broadcast_signal(sid + "_ABORT", false);
        });
        return;
    }
    std::string name = task->unit.primitive_name();
    std::string step_uuid = task->unit.step_uuid();
    std::shared_ptr<void> execution_guard;

    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        if (closed_sessions_.count(task->unit.task_session_id())) return;
        if (const auto active = active_sessions_.find(task->unit.task_session_id());
            active != active_sessions_.end() && active->second.distributed_results) {
            auto& count = in_flight_executions_[active->first];
            if (!count) count = std::make_shared<std::atomic<size_t>>(0);
            execution_guard = std::shared_ptr<void>(nullptr, [count](void*) { count->fetch_sub(1); });
            count->fetch_add(1);
        }
        auto session=active_sessions_.find(task->unit.task_session_id());
        if(session!=active_sessions_.end()) {
            auto& info=session->second.steps.at(step_uuid);
            info.launched=true;
            if(info.interrupt_requested)task->cancel_flag->store(true);
        }
        running_tasks_[task->unit.task_session_id() + "/" + step_uuid] = task;
    }

    nlohmann::json custom_signals;
    try {
        auto p = nlohmann::json::parse(task->unit.params_json());
        if (p.contains("__signals")) custom_signals = p["__signals"];
    } catch(...) {}

    auto emit_custom_signal = [this, task, custom_signals](const std::string& stage, bool status) {
        if (custom_signals.contains(stage)) {
            std::string sig_name = custom_signals[stage].get<std::string>();
            transport_->broadcast_signal(sig_name, status);
            spdlog::info("[Signal] Step '{}' emitted {}: {}", task->unit.primitive_name(), stage, sig_name);
        }
    };

    // Sends a "Start" signal that handle_signal will capture and report to "RUNNING" status
    if (!task->unit.emit_start_uuid().empty()) {
        transport_->broadcast_signal(task->unit.emit_start_uuid(), true);
    }

    // Sends a __start__ signal from a user signal system
    if (context_.signal_router()) {
        std::string session_id = task->unit.task_session_id();
        std::string step_id = step_uuid;

        // Find Logical Steps ID
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            auto sit = active_sessions_.find(session_id);
            if (sit != active_sessions_.end()) {
                for (const auto& [sid, info] : sit->second.steps) {
                    if (info.last_unit.step_uuid() == step_uuid) {
                        step_id = sid;
                        break;
                    }
                }
            }
        }

        context_.signal_router()->emit_signal(session_id, step_id, "__start__");
    }

    log_banner("UNIT START: " + name + " [" + step_uuid + "]", '-');

    auto supervise = [this, task, name, step_uuid, emit_custom_signal, execution_guard]() {
        auto debug_guard = task->debugger ? std::shared_ptr<void>(nullptr,[this,task](void*) {
            task->debugger->settled(task->unit.step_uuid());
            debug_report(task->unit.task_session_id(),task->debugger);
        }) : std::shared_ptr<void>();
        if(task_control_ && !task_control_->begin_execution(task->unit.task_session_id(),step_uuid)) {
            if(task_control_->scope_cancelled(task->unit.task_session_id(),step_uuid))skip_scope_step(task);
            return;
        }
        bool final_success = false;
        std::string final_msg = "";

        // The final failure classification and original output.
        // So you have to live outside the cycle.
        ErrorClass final_error_class = ErrorClass::None;
        nlohmann::json final_result;
        nlohmann::json final_checkpoint;
        // Primitive does not respond to cancellation, is killed by process pool. Final KILLED is not CANCELLED.
        bool final_killed = false;
        bool final_not_started = false;

        // The public field of a structured event. session/task's name is active_sessions_.
        // So you take it inside the lock and avoid locking it in every incident.
        const std::string sess_id = task->unit.task_session_id();
        std::string task_name_for_event;
        std::string coordinator_uid;
        nlohmann::json flow_for_event;
        std::string logical_step_id = step_uuid;
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            auto sit = active_sessions_.find(sess_id);
            if (sit != active_sessions_.end()) {
                task_name_for_event = sit->second.task_name;
                coordinator_uid = sit->second.coordinator_uid;
                flow_for_event = sit->second.flow_ref;
                // active_sessions_ indexed by ** logic ** step_id, and here's the one on hand.
                // step_uuid (generation of compilation period). Logical ID is used in the event -- that's the user.
                // It's a name written in yaml and recognized in the model.
                for (const auto& [sid, info] : sit->second.steps) {
                    if (info.last_unit.step_uuid() == step_uuid) { logical_step_id = sid; break; }
                }
            }
        }

        const auto params_for_activation=nlohmann::json::parse(task->unit.params_json());
        auto make_event = [&](const std::string& status_str) {
            TaskEvent e;
            e.session_id = sess_id;
            e.task_name = task_name_for_event;
            e.step_id = logical_step_id;
            e.node_uid = context_.manifest().uuid;
            e.action = name;
            e.status = status_str;
            e.flow_ref = flow_for_event;
            if (!flow_for_event.is_null()) {
                e.execution_binding = {{"stage", "scheduler_dispatch"}, {"node_uid", e.node_uid},
                    {"primitive_id", name}, {"attempt", task->current_retry_count + 1},
                    {"source_digest", nullptr}, {"model_revision", nullptr}};
            }
            if(params_for_activation.contains("__activation")) {
                e.execution_binding["activation"]=params_for_activation["__activation"];
                e.execution_binding["activation"]["session_id"]=sess_id;
                e.execution_binding["activation"]["activation_id"]=sess_id+"/"+step_uuid;
            }
            if(params_for_activation.contains("__activation") || params_for_activation.value("__dynamic_task",false) || task->debug_trace) {
                if(params_for_activation.contains("__trace_origin"))e.execution_binding.update(params_for_activation["__trace_origin"]);
                e.execution_binding["trace_id"]=sess_id;
                e.execution_binding["invocation_id"]=sess_id+"/"+step_uuid;
                const auto invocation=params_for_activation.value("__invocation",nlohmann::json::object());
                e.execution_binding["parent_id"]=invocation.value("parent_id",params_for_activation.contains("__parent_step_id")?sess_id+"/"+params_for_activation["__parent_step_id"].get<std::string>():std::string());
            }
            if(task->debug_trace) {
                if(coordinator_uid!=context_.manifest().uuid)e.execution_binding["__trace_coordinator"]=coordinator_uid;
                e.execution_binding["invocation_id"]=sess_id+"/"+step_uuid;
                auto invocation=params_for_activation.value("__invocation",nlohmann::json::object());
                e.execution_binding["parent_id"]=invocation.value("parent_id",std::string());
                e.execution_binding["batch_id"]=invocation.value("batch_id",sess_id+"/task");
            }
            if(params_for_activation.contains("__execution_contract"))e.execution_binding["execution_contract"]=params_for_activation["__execution_contract"];
            e.attempt = task->current_retry_count + 1;
            e.max_retries = task->max_retries;
            e.timestamp_us = context_.time().get_time_us();
            return e;
        };

        // Steps take time with steady_clock, without cluster time.
        // Reason: ntp_sync will change offset during implementation and the difference will be calculated using cluster time.
        // Time-consuming (or even negative) levels contaminated with calibrations.
        const auto step_t0 = std::chrono::steady_clock::now();
        auto elapsed_ms = [&]() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - step_t0)
                .count();
        };

        // Locally executed RUNNING event. Same as status in handle_signal.
        // However, the field is complete (with action, attempt) - see the description of handle_signal.
        emit_event(make_event("RUNNING"));

        emit_custom_signal("on_start", true);

        std::vector<r2r::Blob> input_blobs;
        struct DependencyBlobs { std::string step, node; std::vector<r2r::Blob> blobs; };
        std::vector<DependencyBlobs> dependencies;
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            auto it = active_sessions_.find(sess_id);
            if (it != active_sessions_.end()) for (const auto& dep : task->unit.wait_for_uuids()) {
                for (const auto& [step, info] : it->second.steps)
                    if (info.last_unit.emit_success_uuid() == dep) {
                        dependencies.push_back({step, info.current_node_uid, info.output_blobs});
                        break;
                    }
            }
        }
        auto execution_params = nlohmann::json::parse(task->unit.params_json());
        nlohmann::json input_indices = nlohmann::json::object();
        for (auto& dep : dependencies) {
            if (dep.blobs.empty() && !dep.node.empty() && dep.node != context_.manifest().uuid)
                dep.blobs = transport_->request_step_blobs(dep.node, sess_id, dep.step);
            if (execution_params.contains("__blob_routes"))
                for (auto& [port, route] : execution_params["__blob_routes"].items()) {
                    if (route.value("from_step", "") != dep.step) continue;
                    for (size_t i = 0; i < dep.blobs.size(); ++i)
                        if (dep.blobs[i].source_port == route.value("from_port", "")) {
                            input_indices[port] = input_blobs.size() + i;
                            break;
                        }
                }
            input_blobs.insert(input_blobs.end(), dep.blobs.begin(), dep.blobs.end());
        }
        execution_params["__blob_input_indices"] = input_indices;
        std::string binding_error;
        try {
            auto committed = nlohmann::json::object();
            if (execution_params.value(distributed_results_key, false)) {
                for (const auto& source : task_result_dependencies(execution_params)) {
                    if (coordinator_uid == context_.manifest().uuid) {
                        auto result = task_control_->step_result(sess_id, source);
                        if (!result) throw std::runtime_error("Result is not committed: " + source);
                    } else {
                        const nlohmann::json request = {{"op", "read"}, {"session_id", sess_id},
                            {"step_id", source}, {"consumer_step", step_uuid}};
                        auto result = task_rpc(*transport_, context_.manifest().uuid, coordinator_uid, request,
                                               [&] { return !task->cancel_flag->load(); });
                        if (!result.success || !result.data.contains("result"))
                            throw std::runtime_error("Cannot read committed result of '" + source + "': " + result.message);
                        committed[source] = std::move(result.data["result"]);
                    }
                }
            }
            if(task_control_)execution_params=task_control_->bind(sess_id,step_uuid,execution_params,committed);
            if(task->capture_inputs) {
                auto event=make_event("INPUT_RESOLVED");
                event.result={{"params",execution_params},{"blob_count",input_blobs.size()}};
                // Large values remain in the bounded event API as payload references.
                emit_event(event);
            }
            if(catalog_) {
                std::string spec_error;
                const auto spec=catalog_->describe(name, &spec_error);
                if (!spec_error.empty()) throw std::invalid_argument(spec_error);
                if (spec) r2r::core::require_robot_admission(spec->compatible, context_.manifest().robot,
                    execution_params.value("__reqs", nlohmann::json::object()));
                if(execution_params.contains("__primitive_lock")) {
                    if(!spec || !spec->spec_declared)throw std::invalid_argument("locked primitive declaration is unavailable on executor");
                    r2r::core::validate_primitive_lock(*spec,execution_params["__primitive_lock"]);
                    execution_params.erase("__primitive_lock");
                }
                if(spec && spec->execution.is_object() && task->max_retries>0 && spec->execution.value("retry",std::string("never"))!="safe")
                    throw std::invalid_argument("primitive execution contract forbids automatic retries");

                const auto channel=execution_params.value("channel",std::string());
                if(spec && !spec->request_schema.is_null() && channel!="task_services" && channel!="task_goal" && !execution_params.value("__operation_service",false))
                    execution_params.update(r2r::core::normalize_primitive_request(*spec,execution_params,true));
            }
            if(execution_params.value("__dynamic_task",false) && catalog_) {
                auto spec=catalog_->describe(name);
                if(spec && spec->spec_declared)for(const auto& arg:spec->args)
                    if(execution_params.contains(arg.name) && !r2r::core::json_matches_arg_type(execution_params[arg.name],arg.type))
                        throw std::invalid_argument("resolved parameter type mismatch: "+arg.name);
            }
        } catch(const std::exception& e) {binding_error=e.what();}
        nlohmann::json device_grants;
        bool device_acquired=false;
        if(binding_error.empty() && execution_params.contains("__devices")) {
            try {
                (void)CpuAffinityPolicy::parse(execution_params,"__");
                if(task->cancel_flag->load())throw std::runtime_error("device action cancelled before admission");
                if(!device_authority_)throw std::runtime_error("device authority not configured");
                device_grants=device_authority_->acquire(sess_id,step_uuid,name,execution_params["__devices"]);
                device_acquired=true;execution_params["__device_grants"]=device_grants;
                auto event=make_event("DEVICE_GRANTED");event.result={{"grants",device_grants}};emit_event(event);
            } catch(const std::exception& e) {binding_error=e.what();}
        }
        auto execution_json = execution_params.dump();

        // Retry Loop
        while (true) {
            if(task->debug_trace) {execution_params["__debug_attempt"]=task->current_retry_count+1;execution_json=execution_params.dump();}
            ExecutionContext ctx(context_.manifest().uuid, task->unit.task_session_id(), step_uuid);

            std::string cpu_error;
            try {
                auto cpu = CpuAffinityPolicy::parse(nlohmann::json::parse(task->unit.params_json()), "__");
                ctx.cpu_cores = cpu.cores;
                ctx.cpu_exclude = cpu.excluded;
            } catch (const std::exception& e) {
                cpu_error = e.what();
            }

            std::future_status status = std::future_status::ready;
            r2r::core::ExecutionResult res;

            if (!binding_error.empty()) {
                res=ExecutionResult::error("Invalid task binding: "+binding_error);
            } else if (!cpu_error.empty()) {
                res = ExecutionResult::error("Invalid CPU affinity: " + cpu_error);
            } else if (is_task_control(task->unit.primitive_name())) {
                res = task_control_->run(task->unit.primitive_name(), task->unit.task_session_id(), step_uuid,
                                         execution_params, task->cancel_flag);
            } else if (task->timeout_ms > 0) {
                // It's timed out: it has to be "forgive the wait" and only the future can do it.
                // So the path is still embedded in enqueue (in 2 threads).
                auto future = execute_local_tracked(task->unit.primitive_name(), execution_json,
                                            ctx, input_blobs, task->cancel_flag, execution_guard);
                status = future.wait_for(std::chrono::milliseconds(task->timeout_ms));
                if (status == std::future_status::ready) {
                    res = future.get();
                }
            } else {
                // Timeout is not matched (normal of / flow steps): directly synchronized at this thread.
                //
                // I used to go to execute_local, and then "supervise lambda for a 1 thread" +.
                // 1 Threads + Outer future.wait() Dry etc. " , each step in parallel
                // Eat a 2 thread. Only the 4 and the 3 take steps to keep the inner layer in line.
                // publisher/relay won't get it until sink's run out of 11.9s.
                // The time window for the permanent step is long past, and the 0 is over.
                // The 2 step is just as good as the 2 x 2=4, so the previous E2E has not been exposed.
                res = execute_local_blocking(task->unit.primitive_name(), execution_json,
                                             ctx, input_blobs, task->cancel_flag);
                status = std::future_status::ready;
            }

            if(device_acquired && status==std::future_status::ready) {
                bool released=false;
                try {
                    // The request terminal may arrive after call() returned, or
                    // after its Session was erased. Consume it atomically, or
                    // transfer it to the independent late-receipt path.
                    const bool service=name=="R2R.Control.ServiceCall";
                    const auto terminal=service?task_control_->finish_device_service(sess_id,step_uuid):nlohmann::json();
                    const auto device_data=terminal.is_null()?res.data:terminal.value("data",nlohmann::json::object());
                    released=device_authority_->settle(sess_id+"/"+step_uuid,device_grants,device_data,
                        res.error_code==PythonTaskResult::kKilledExitCode,res.not_started,
                        !service || res.not_started || !terminal.is_null());
                    auto event=make_event(released?"DEVICE_RELEASED":"DEVICE_UNKNOWN");
                    event.result=device_authority_->action(sess_id+"/"+step_uuid);emit_event(event);
                } catch(const std::exception& e) {res.message=std::string("device ledger failure: ")+e.what();}
                if(!released) {
                    res.success=false;res.message="device outcome UNKNOWN; occupancy retained: "+res.message;
                    if(res.data.is_object())res.data.erase("stop_receipt");
                }
            }
            final_checkpoint=res.checkpoint;
            final_not_started=res.not_started;
            bool contract_error=false;
            if(status==std::future_status::ready && res.success && execution_params.contains("__branches")) {
                try {(void)selected_task_branch(execution_params["__branches"],res.data);}
                catch(const std::exception& e) {res.success=false;res.message=std::string("Invalid branch result: ")+e.what();contract_error=true;}
            }
            ErrorClass ec = ErrorClass::None;
            nlohmann::json step_result;

            if (status == std::future_status::ready) {
                if (res.success) {
                    final_success = true;
                    final_msg = res.message;
                    step_result = res.data;
                    // Success exits the retry loop below, before the failure-only
                    // assignment. Preserve data for COMPLETED and Milestone evidence.
                    final_result = res.data;
                    if(task->capture_blobs && !res.blobs.empty()) {
                        auto event=make_event("ARTIFACTS");event.result=nlohmann::json::array();
                        for(const auto& blob:res.blobs) {
                            auto reference=journal_.store_artifact(blob.data);
                            reference["name"]=blob.name;reference["mime_type"]=blob.mime_type;
                            reference["source_port"]=blob.source_port;reference["shape"]=blob.shape;
                            reference["node_uid"]=context_.manifest().uuid;
                            event.result.push_back(std::move(reference));
                        }
                        emit_event(event);
                    }
                    final_error_class = ErrorClass::None;

                    // Save blob for global storage (for cross-node transfer)
                    if (!res.blobs.empty()) {
                        std::lock_guard<std::mutex> lock(blob_store_mutex_);
                        std::string blob_key = task->unit.task_session_id() + "_" + step_uuid;
                        global_blob_store_[blob_key] = res.blobs;
                        spdlog::info("[Scheduler] 步骤 {} 产出 {} 个 blob，已保存到全局存储，key={}",
                                   step_uuid, res.blobs.size(), blob_key);
                    }

                    // Save to StepInfo at the same time (for local step transfer)
                    if (!res.blobs.empty()) {
                        std::lock_guard<std::mutex> lock(tasks_mutex_);
                        const std::string session_id = task->unit.task_session_id();
                        if (active_sessions_.count(session_id)) {
                            auto& sess = active_sessions_[session_id];
                            if (sess.steps.count(step_uuid)) {
                                sess.steps[step_uuid].output_blobs = res.blobs;
                                spdlog::info("[Scheduler] 步骤 {} 产出 {} 个 blob，已保存到StepInfo",
                                           step_uuid, res.blobs.size());
                            }
                        }
                    }

                    break;
                } else {
                    final_msg = "Failed: " + res.message;
                    step_result = res.data;
                    final_killed = res.error_code == PythonTaskResult::kKilledExitCode;
                    // The primitive does not exist and the failure of the primitive is a different action for the model: the former has to change its capabilities.
                    // or fills the primitive, which can be retried or replaced with parameters.
                    if (!binding_error.empty()) {
                        ec = ErrorClass::Precondition;
                    } else if (res.message.find("Primitive not found") != std::string::npos ||
                        res.message.find("not found") != std::string::npos) {
                        ec = ErrorClass::ResourceMissing;
                    } else if (task->cancel_flag && task->cancel_flag->load()) {
                        ec = ErrorClass::Cancelled;
                    } else {
                        ec = ErrorClass::PrimitiveError;
                    }
                }
            } else {
                final_msg = "Timeout";
                ec = ErrorClass::Timeout;
                if (task->cancel_flag) task->cancel_flag->store(true);
            }

            if (task->current_retry_count < task->max_retries && !params_for_activation.value("__dynamic_remote_v1",false) &&
                !params_for_activation.value("__coordinator_terminal_v2",false) && !contract_error && binding_error.empty() && !cancel_token_.load() &&
                !(task->cancel_flag && task->cancel_flag->load())) {
                task->current_retry_count++;
                spdlog::warn("[Scheduler] Task '{}' failed/timeout (Attempt {}/{}). Retrying in {}ms...",
                             name, task->current_retry_count, task->max_retries, task->retry_interval_ms);

                // RETRYING event: Let the model know that "the system failed but the system tried again."
                // So there's no need to intervene immediately. If it's final, it's a step that's automatically retrying.
                // It does not seem to be the same as a total failure.
                {
                    auto ev = make_event("RETRYING");
                    ev.error_class = ec;
                    ev.error_detail = final_msg;
                    ev.duration_ms = elapsed_ms();
                    // attempt uses the incremental value: this event describes "the upcoming start of N"
                    ev.attempt = task->current_retry_count + 1;
                    ev.result = step_result;
                    emit_event(ev);
                }

                std::this_thread::sleep_for(std::chrono::milliseconds(task->retry_interval_ms));
                continue;
            }

            // Final failure: categorizing for circular outburst events
            final_error_class = ec;
            final_result = step_result;
            break;
        }

        const bool remote_result = params_for_activation.value(distributed_results_key, false) &&
                                   coordinator_uid != context_.manifest().uuid;
        const bool coordinated = params_for_activation.value(coordinated_graph_key, false);
        const bool cancelled = task->cancel_flag->load() && final_error_class != ErrorClass::Timeout;
        if (remote_result && cancelled) {
            final_success = false;
            final_error_class = ErrorClass::Cancelled;
            final_msg = "Session cancelled";
        }
        bool failure_receipt_accepted = false;
        if (remote_result && !cancelled && !params_for_activation.value("__dynamic_remote_v1",false)) {
            if (final_success && final_result.dump().size() > max_task_result_bytes) {
                final_success = false;
                final_error_class = ErrorClass::Precondition;
                final_msg = "Result exceeds 64 KiB; use a Blob port for bulk data";
                final_result = nullptr;
            }
            nlohmann::json request = {{"op", final_success ? "commit" : "fail"}, {"session_id", sess_id},
                {"step_id", step_uuid}, {"completion", task->unit.emit_success_uuid()}};
            if (final_success) {
                request["result"] = final_result;
                if(task->debug_trace)request["telemetry"]={{"duration_ms",elapsed_ms()},{"attempt",task->current_retry_count+1},
                    {"max_retries",task->max_retries},{"timestamp_us",context_.time().get_time_us()}};
            }
            else {
                auto& body = request["failure"];
                body = {{"status", final_error_class == ErrorClass::Timeout ? "TIMEOUT" : "FAILED"},
                        {"error_class", error_class_to_string(final_error_class)}, {"error_detail", final_msg},
                        {"duration_ms", elapsed_ms()}, {"attempt", task->current_retry_count + 1},
                        {"max_retries", task->max_retries}, {"result", final_result}};
                if (body.dump().size() > max_task_result_bytes) body.erase("result");
                if (body.dump().size() > max_task_result_bytes) body["error_detail"] = "Remote failure detail exceeds 64 KiB; see executor log";
            }
            const auto receipt = task_rpc(*transport_, context_.manifest().uuid, coordinator_uid, request);
            failure_receipt_accepted = !final_success && receipt.success;
            if (final_success && !receipt.success) {
                // The action has executed. A lost ACK is not evidence of business failure.
                auto event = make_event("RESULT_UNCONFIRMED");
                event.error_class = ErrorClass::Transport;
                event.error_detail = "Result delivery not confirmed: " + receipt.message;
                event.duration_ms = elapsed_ms();
                emit_event(event);
                {
                    std::lock_guard<std::mutex> lock(tasks_mutex_);
                    running_tasks_.erase(sess_id + "/" + step_uuid);
                }
                // The coordinator ignores this notification if the commit was accepted.
                transport_->broadcast_signal(task->unit.emit_fail_uuid() + "#UNCONFIRMED", false);
                return;
            }
        }
        if(task_control_ && params_for_activation.contains("__replica_policy"))task_control_->replicas().lost(sess_id,step_uuid);
        const bool scope_interrupted=task_control_ && task_control_->complete_execution(sess_id,step_uuid,final_result,final_killed,final_not_started,final_success);
        if(scope_interrupted) {
            final_success=false;final_error_class=ErrorClass::Cancelled;
            final_msg="phase interrupted; execution returned";
        }
        if(params_for_activation.value("__dynamic_remote_v1",false) || params_for_activation.value("__coordinator_terminal_v2",false)) {
            auto event=make_event(final_success?"COMPLETED":final_killed?"KILLED":cancelled || scope_interrupted?"CANCELLED":final_error_class==ErrorClass::Timeout?"TIMEOUT":"FAILED");
            event.result=final_result;event.error_class=final_error_class;event.error_detail=final_msg;
            if(params_for_activation.contains("__replica_policy") && !params_for_activation.value("__replica_enabled",false) && final_not_started) {
                event.status="SKIPPED";event.error_class=ErrorClass::None;
                event.result={{"replica_admission","rejected"},{"reason",final_msg}};
            }
            event.duration_ms=elapsed_ms();
            if(!final_checkpoint.is_null())event.execution_binding["checkpoint"]=final_checkpoint;
            send_dynamic_terminal(task->unit,event,final_killed,final_not_started);
            if(event.execution_binding.is_object())event.execution_binding.erase("__trace_coordinator");
            if(coordinator_uid!=context_.manifest().uuid) {
                emit_event(event);
                task_control_->publish_execution(sess_id,step_uuid);
            }
            {
                std::lock_guard<std::mutex> lock(tasks_mutex_);
                running_tasks_.erase(sess_id+"/"+step_uuid);
            }
            // Only the coordinator publishes committed results and dependency signals.
            return;
        }
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            running_tasks_.erase(task->unit.task_session_id() + "/" + step_uuid);
        }

        // Result processing: send a Success/Fail signal
        // handle_signal captures these signals and reports them to "COMPLETED" or "FAILED"
        if (final_success) {
            emit_custom_signal("on_success", true);
            log_banner("UNIT DONE: " + name, '-');

            // COMPLETED incident with primitive output (ExecutionResult.data).
            // DAG's path was completely abandoned -- so it's "detected 3 bugs and coordinates."
            // As a result, it was not possible to move to the next stage of decision-making, but to write documents in the primitive.
            auto ev = make_event("COMPLETED");
            ev.duration_ms = elapsed_ms();
            ev.result = final_result;
            if(!final_checkpoint.is_null())ev.execution_binding["checkpoint"]=final_checkpoint;
            emit_event(ev);

            if (task_control_ && coordinated && !remote_result) {
                task_control_->record_result(sess_id, step_uuid, final_result);
                emit_step_result_facts(sess_id, step_uuid, execution_params, final_result);
            } else if (task_control_ && !coordinated) {
                task_control_->record_result(sess_id,step_uuid,final_result);
                task_control_->emit(sess_id, step_uuid, "__success__", final_result);
                task_control_->emit(sess_id, step_uuid, "__settled__",{{"status","COMPLETED"}});
                if(execution_params.contains("__branches")) {
                    task_control_->emit(sess_id,step_uuid,"result",final_result);
                    task_control_->emit(sess_id,step_uuid,selected_task_branch(execution_params["__branches"],final_result),final_result);
                }
                if (is_task_control(task->unit.primitive_name()) && task->unit.primitive_name()!="R2R.Control.SignalWatch") {
                    task_control_->emit(sess_id, step_uuid, "result", final_result);
                    const auto verdict = final_result.is_object() ? final_result.value("verdict", "") : std::string();
                    const bool gate = task->unit.primitive_name() == "R2R.Control.SignalGate";
                    if ((gate && (verdict == "passed" || verdict == "rejected" || verdict == "unknown")) ||
                        (!gate && (verdict == "match" || verdict == "no_match" || verdict == "uncertain")))
                        task_control_->emit(sess_id, step_uuid, verdict, final_result);
                }
            }
            if (!remote_result) {
                transport_->broadcast_signal(task->unit.emit_success_uuid(), true);
            }
            if (task_control_ && !coordinated && ((is_task_control(task->unit.primitive_name()) && task->unit.primitive_name()!="R2R.Control.SignalWatch") || execution_params.contains("__branches")) && final_result.is_object())
                task_control_->emit(sess_id, step_uuid, "__selection__", final_result);
            auto unit_params = nlohmann::json::parse(task->unit.params_json());
            if (unit_params.contains("__race_winner"))
                transport_->broadcast_signal(unit_params.at("__race_winner").get<std::string>(), true);

            // Sends a __success__ signal from a user signal system
            if (context_.signal_router()) {
                std::string session_id = task->unit.task_session_id();
                std::string step_id = step_uuid;

                // Find Logical Steps ID
                {
                    std::lock_guard<std::mutex> lock(tasks_mutex_);
                    auto sit = active_sessions_.find(session_id);
                    if (sit != active_sessions_.end()) {
                        for (const auto& [sid, info] : sit->second.steps) {
                            if (info.last_unit.step_uuid() == step_uuid) {
                                step_id = sid;
                                break;
                            }
                        }
                    }
                }

                context_.signal_router()->emit_signal(session_id, step_id, "__success__", final_result);

                // Only the lifecycle success mapping is automatic. Conditional
                // ports are emitted explicitly by the primitive or control node.

            }
        } else {
            emit_custom_signal("on_failed", false);
            bool terminated = !failure_receipt_accepted && task->cancel_flag->load() && final_msg != "Timeout";
            if (terminated)
                log_banner("UNIT TERMINATED: " + name, '!');
            else
                log_banner("UNIT FAILED: " + name + " | " + final_msg, '!', true);

            // Dissociation between cancellation and real failure: the normal end of the permanent step is "cancelled."
            // Put it in a FAILED that makes the model think it's wrong.
            auto ev = make_event(terminated ? (final_killed ? "KILLED" : "CANCELLED")
                                            : (final_error_class == ErrorClass::Timeout ? "TIMEOUT"
                                                                                        : "FAILED"));
            ev.error_class = terminated ? ErrorClass::Cancelled : final_error_class;
            ev.error_detail = final_msg;
            ev.duration_ms = elapsed_ms();
            ev.result = final_result;
            if(!final_checkpoint.is_null())ev.execution_binding["checkpoint"]=final_checkpoint;
            emit_event(ev);

            if(scope_interrupted && task_control_) {
                {
                    std::lock_guard<std::mutex> lock(tasks_mutex_);
                    auto it=active_sessions_.find(sess_id);
                    if(it!=active_sessions_.end()) {
                        it->second.pending_terminal_signals.erase(task->unit.emit_success_uuid());
                        exclude_cancelled_outputs(it->second,task->unit);
                    }
                }
                task_control_->emit(sess_id,step_uuid,"__settled__",{{"status","CANCELLED"}});
                handle_signal(task_signal_key(sess_id,step_uuid+".__success__")+"#UNSELECTED",true,context_.manifest().uuid);
            }
            // A race loser / completed-session background shutdown is not a
            // failed business step and must not trigger re-auction/recovery.
            if (!terminated && !failure_receipt_accepted && !execution_params.contains("__replica_policy")) transport_->broadcast_signal(task->unit.emit_fail_uuid(), false);

            // Sends a __failure__ signal from a user signal system
            if (context_.signal_router()) {
                std::string session_id = task->unit.task_session_id();
                std::string step_id = step_uuid;

                // Find Logical Steps ID
                {
                    std::lock_guard<std::mutex> lock(tasks_mutex_);
                    auto sit = active_sessions_.find(session_id);
                    if (sit != active_sessions_.end()) {
                        for (const auto& [sid, info] : sit->second.steps) {
                            if (info.last_unit.step_uuid() == step_uuid) {
                                step_id = sid;
                                break;
                            }
                        }
                    }
                }

                nlohmann::json error_data;
                error_data["message"] = final_msg;
                error_data["error_class"] = static_cast<int>(final_error_class);
                error_data["terminated"] = terminated;
                error_data["killed"] = final_killed;

                context_.signal_router()->emit_signal(session_id, step_id, "__failure__", error_data);
            }
        }

        emit_custom_signal("on_termination", final_success);
        if(task_control_)task_control_->publish_execution(sess_id,step_uuid);
    };
    if (is_task_control(name)) {
        // Waiting for a fact/request consumes no Python Worker and must never
        // occupy a slot needed to start its producer in the primitive pool.
        std::lock_guard<std::mutex> lock(control_jobs_mutex_);
        control_jobs_.erase(std::remove_if(control_jobs_.begin(), control_jobs_.end(), [](auto& f) {
            return f.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
        }), control_jobs_.end());
        if (control_jobs_.size() >= 256) {
            task->cancel_flag->store(true);
            std::thread([this, sid=task->unit.task_session_id()] { abort_session_internal(sid, true); }).detach();
        } else control_jobs_.push_back(std::async(std::launch::async, std::move(supervise)));
    } else context_.thread_pool().enqueue(std::move(supervise));
}

// -----------------------------------------------------------------------------
// [Facilitation recovery and surveillance]
// -----------------------------------------------------------------------------
bool TaskScheduler::update_dependency_node(const std::string& step_uuid, const std::string& old_node, const std::string& new_node) {
    std::lock_guard<std::mutex> lock(tasks_mutex_);
    for (auto& task : pending_tasks_) {
        if (task->watchdog_nodes.count(old_node)) {
            task->watchdog_nodes.erase(old_node);
            task->watchdog_nodes.insert(new_node);
        }
    }
    return true;
}

void TaskScheduler::recover_step(const std::string& session_id, const std::string& step_id) {
    r2r::collab::TaskRequest req;
    std::string old_node;
    r2r::proto::DistributedTaskUnit unit_tpl;
    std::vector<std::string> downstream;

    if (cancel_token_.load()) return;

    bool is_background = false;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        if (!active_sessions_.count(session_id)) return;
        auto& info = active_sessions_[session_id].steps[step_id];
        req = info.original_req;
        old_node = info.current_node_uid;
        unit_tpl = info.last_unit;
        downstream = info.downstream_step_ids;
        is_background = info.is_background;
    }

    const auto params = nlohmann::json::parse(unit_tpl.params_json(), nullptr, false);
    if (is_task_control(unit_tpl.primitive_name()) ||
        (params.is_object() && (params.value("__result_binding_v1",false) || params.value("__coordinator_terminal_v2",false))) ||
        (params.is_object() && (params.value("channel", "") == "task_services" || params.contains("__scope") || params.contains("__devices")))) {
        transport_->broadcast_signal(session_id + "_ABORT", false);
        abort_session_internal(session_id, true);
        return;
    }
    req.requirements["__exclude_node"] = old_node;
    spdlog::info("[Recovery] Re-bidding for step {} (Old Node: {})", step_id, old_node);

    auto res = collab_manager_.auction_task(req);

    if (res.successful && res.winner_uid != old_node) {
        std::string new_node = res.winner_uid;
        spdlog::info("[Recovery] Found new node {} for step {}", new_node, step_id);

        try {
            nlohmann::json params = nlohmann::json::parse(unit_tpl.params_json());
            bool params_modified = false;

            // Tunnel rehabilitation: shared memory may no longer be available if nodes change
            if (params.contains("__tunnels")) {
                for (auto& [port, cfg] : params["__tunnels"].items()) {

                    if (cfg.value("type", "") == "shm") {

                        std::string target_step_id = cfg.value("__target_step_logic_id", "");

                        if (!target_step_id.empty()) {
                            std::string target_node_uid = "";
                            {
                                std::lock_guard<std::mutex> lock(tasks_mutex_);
                                if (active_sessions_.count(session_id) &&
                                    active_sessions_[session_id].steps.count(target_step_id)) {
                                    target_node_uid = active_sessions_[session_id].steps[target_step_id].current_node_uid;
                                }
                            }

                            if (target_node_uid != new_node) {
                                spdlog::warn("[Recovery] Downgrading SHM to WEBSOCKET for port '{}'. Reason: Nodes separated ({} -> {}).",
                                             port, new_node, target_node_uid);

                                cfg["type"] = "websocket";

                                std::string target_ip = "127.0.0.1";
                                int target_port = 0;

                                if (!target_node_uid.empty()) {
                                    auto peers = transport_->get_peers();
                                    if (target_node_uid != context_.manifest().uuid) {
                                        auto it = std::find_if(peers.begin(), peers.end(),
                                            [&](const auto& p){ return p.uuid == target_node_uid; });
                                        if (it != peers.end()) {
                                            target_ip = it->ip;
                                            target_port = 0; // Zenoh does not need to specify port
                                        } else {
                                            spdlog::error("[Recovery] Target node {} IP not found!", target_node_uid);
                                        }
                                    }
                                }

                                nlohmann::json target_obj;
                                target_obj["ip"] = target_ip;
                                target_obj["port"] = target_port;
                                cfg["targets"] = nlohmann::json::array({target_obj});

                                params_modified = true;
                            }
                        }
                    }
                }
            }

            if (params_modified) {
                unit_tpl.set_params_json(params.dump());
            }

        } catch (const std::exception& e) {
            spdlog::error("[Recovery] Failed to patch tunnel config: {}", e.what());
        }

        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            active_sessions_[session_id].steps[step_id].current_node_uid = new_node;
        }
        std::vector<r2r::proto::DistributedTaskUnit> units = {unit_tpl};
        transport_->dispatch_plan(new_node, session_id, context_.manifest().uuid, units);

        // Notify downstream update dependency
        for (const auto& ds_id : downstream) {
            std::string ds_node;
            {
                std::lock_guard<std::mutex> lock(tasks_mutex_);
                if (active_sessions_[session_id].steps.count(ds_id)) {
                    ds_node = active_sessions_[session_id].steps[ds_id].current_node_uid;
                }
            }
            if (!ds_node.empty()) {
                nlohmann::json args; args["step"] = ds_id; args["old"] = old_node; args["new"] = new_node;
                transport_->call_remote_primitive(ds_node, "__update_dep__", args.dump(), context_.manifest().uuid);
            }
        }
    } else if (is_background) {
        // The background step failed without even sitting on the whole session.
        // The end of the permanent service is often characterized by an irregular exit (cancelled, time-out, upstream stoppage).
        // Thinking of it as a fatal error will turn normal endings into sessions.
        // Let's keep running.
        spdlog::warn("[Recovery] background 步骤 {} 未能恢复，但不中止会话 {}（常驻服务退出视为正常）",
                     step_id, session_id);
    } else {
        spdlog::critical("[Recovery] Failed to recover step {}. Initiating GLOBAL ABORT for Session {}.", step_id, session_id);

        transport_->broadcast_signal(session_id + "_ABORT", false);

        // due_to_failure=true: This path is "step failed and cannot be restored" and it is not cancelled.
        // Remembering CANCELLED would contradict the step-level TIMEOUT/PRIMITIVE_ERROR.
        abort_session_internal(session_id, /*due_to_failure=*/true);
    }
}

void TaskScheduler::watchdog_loop() {
    while (watchdog_running_) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if(task_control_)task_control_->replicas().tick();
        if(!replica_discovery_job_.valid() || replica_discovery_job_.wait_for(std::chrono::seconds(0))==std::future_status::ready) {
            if(replica_discovery_job_.valid())replica_discovery_job_.get();
            replica_discovery_job_=std::async(std::launch::async,[this] {
                try {discover_stream_replicas();}
                catch(const std::exception& error){spdlog::debug("Stream replica discovery: {}",error.what());}
            });
        }
        auto peers = transport_->get_peers();
        std::set<std::string> active_nodes;
        active_nodes.insert(context_.manifest().uuid);
        for (const auto& p : peers) active_nodes.insert(p.uuid);

        std::map<std::string, std::string> lost_bound_executors;
        std::vector<std::string> lost_coordinators, race_sessions;
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            for (auto& [sess_id, sess_info] : active_sessions_) {
                if(!sess_info.races.empty())race_sessions.push_back(sess_id);
                if (sess_info.distributed_results && !active_nodes.count(sess_info.coordinator_uid)) {
                    lost_coordinators.push_back(sess_id);
                    continue;
                }
                for (auto& [step_id, info] : sess_info.steps) {
                    if (active_nodes.find(info.current_node_uid) == active_nodes.end()) {
                        if(task_control_ && task_control_->replicas().owns(sess_id,step_id)) {task_control_->replicas().lost(sess_id,step_id,false);continue;}
                        if (sess_info.distributed_results) {
                            if (sess_info.coordinator_uid == context_.manifest().uuid && !info.result_committed && !info.result_failed &&
                                !info.skipped && (!sess_info.coordinated_graph || info.launched))
                                lost_bound_executors.emplace(sess_id, info.current_node_uid);
                            continue;
                        }
                        spdlog::error("[Watchdog] Node {} died! Recovering step {}...", info.current_node_uid, step_id);
                        std::thread([this, sess_id, step_id](){ recover_step(sess_id, step_id); }).detach();
                    }
                }
            }
        }
        for(const auto& sid:race_sessions)settle_races(sid);
        for (const auto& sid : lost_coordinators)
            abort_session_internal(sid, true, "Result coordinator disappeared; execution outcome unknown", ErrorClass::NodeLost);
        for (const auto& [sid, node] : lost_bound_executors) {
            if (abort_session_internal(sid, true, "Node " + node +
                    " disappeared before committing all assigned results; execution outcome unknown", ErrorClass::NodeLost, node))
                transport_->broadcast_signal(sid + "_ABORT", false);
        }
    }
}

// -----------------------------------------------------------------------------
// [Blob Cross-Node Transfer ] Global Storage and RPC Request
// -----------------------------------------------------------------------------
std::vector<r2r::Blob> TaskScheduler::get_step_blobs(const std::string& session_id, const std::string& step_id) {
    std::lock_guard<std::mutex> lock(blob_store_mutex_);
    std::string key = session_id + "_" + step_id;

    if (global_blob_store_.count(key)) {
        spdlog::debug("[Scheduler] 返回步骤 {}/{} 的 {} 个 blob", session_id, step_id, global_blob_store_[key].size());
        return global_blob_store_[key];
    }

    spdlog::warn("[Scheduler] 步骤 {}/{} 的 blob 不存在", session_id, step_id);
    return {};
}

void TaskScheduler::cleanup_session_blobs(const std::string& session_id) {
    if (task_control_) task_control_->close_session(session_id);
    std::lock_guard<std::mutex> lock(blob_store_mutex_);

    size_t total_blobs = 0;
    size_t total_bytes = 0;

    // Delete all blob from this session
    for (auto it = global_blob_store_.begin(); it != global_blob_store_.end();) {
        if (it->first.find(session_id + "_") == 0) {
            total_blobs += it->second.size();
            for (const auto& blob : it->second) {
                total_bytes += blob.data.size();
            }
            it = global_blob_store_.erase(it);
        } else {
            ++it;
        }
    }

    if (total_blobs > 0) {
        spdlog::info("[Scheduler] 清理会话 {} 的 blob: {} 个 ({:.2f} MB)",
                     session_id, total_blobs, total_bytes / (1024.0 * 1024.0));
    }
}

std::future<ExecutionResult> TaskScheduler::execute_local(const std::string& prim_id,
                                                          const std::string& params_json,
                                                          const ExecutionContext& ctx,
                                                          const std::vector<r2r::Blob>& input_blobs,
                                                          std::shared_ptr<std::atomic<bool>> task_cancel_flag) {
    return execute_local_tracked(prim_id, params_json, ctx, input_blobs, std::move(task_cancel_flag), {});
}

std::future<ExecutionResult> TaskScheduler::execute_local_tracked(const std::string& prim_id,
                                                          const std::string& params_json,
                                                          const ExecutionContext& ctx,
                                                          const std::vector<r2r::Blob>& input_blobs,
                                                          std::shared_ptr<std::atomic<bool>> task_cancel_flag,
                                                          std::shared_ptr<void> execution_guard) {
    // Still entering the thread pool: external RPC path (daemon_main / server / bindings) to obtain future
    // Immediately after that, .get(), needs to finish running on another line.
    //
    // But dispat_unit doesn't go here anymore -- it's called execute_local_blocking().
    // Reason: dispatch_unit's supervisor lambda is already in the pool, and enqueue is a nest,
    // And there's future.wait() drying on the outer layer, so each step takes the 2 thread. There's only 4 in the pool.
    // 3 steps will starve the inner task to death in line. (Sink measured after 11.9s)
    // relay only got the thread. 2's step is just the same as 2 x 2=4, so it's never been exposed.
    return context_.thread_pool().enqueue(
        [this, prim_id, params_json, ctx, input_blobs, task_cancel_flag, execution_guard]() -> ExecutionResult {
            return execute_local_blocking(prim_id, params_json, ctx, input_blobs, task_cancel_flag);
        });
}

std::string TaskScheduler::primitive_environment(const std::string& primitive_id) {
    // Catalog lookup is already O(1), and follows the current project generation.
    if (catalog_) return catalog_->environment_of(primitive_id);
    auto prim=context_.registry().get_primitive_silent(primitive_id);
    return prim?prim->spec().environment:std::string();
}

ExecutionResult TaskScheduler::execute_local_blocking(const std::string& prim_id,
                                                      const std::string& request_params_json,
                                                      const ExecutionContext& ctx,
                                                      const std::vector<r2r::Blob>& input_blobs,
                                                      std::shared_ptr<std::atomic<bool>> task_cancel_flag) {
    std::string params_json=request_params_json;
    auto validate_result = [&](ExecutionResult result) {
        if (!result.success || !catalog_) return result;
        try {
            const auto params = nlohmann::json::parse(params_json);
            const auto channel = params.value("channel", std::string());
            if (channel == "task_services" || channel == "task_goal" ||
                params.value("__operation_service", false)) return result;
        } catch (...) {}
        const auto spec = catalog_->describe(prim_id);
        if (!spec) return result;
        const auto error = r2r::core::validate_result_channels(*spec, result.data);
        if (!error.empty()) {
            result.success = false;
            result.message = error;
            result.data = nlohmann::json::object();
            result.error_code = -1;
        }
        return result;
    };
    {
        const auto rpc_cancelled = r2r::core::RpcExecutionScope::cancellation();
        if (!context_.project_ready()) return ExecutionResult::error("Node not ready (project loading/failed)");
        if (rpc_cancelled()) return ExecutionResult::error("RPC deadline exceeded or stopping");
        if (!context_.is_available_for(ctx.requester_uid)) return ExecutionResult::error("Access Denied");
        if (cancel_token_.load() || (task_cancel_flag && task_cancel_flag->load())) {
            auto out=ExecutionResult::error("Task Cancelled");out.not_started=true;return out;
        }

        try {
            const auto requirements = nlohmann::json::parse(params_json).value("__reqs", nlohmann::json::object());
            if (auto primitive = context_.registry().get_primitive_silent(prim_id))
                r2r::core::require_robot_admission(primitive->spec().compatible, context_.manifest().robot, requirements);
            else r2r::core::require_robot_admission({}, context_.manifest().robot, requirements);
        } catch (const std::exception& error) {
            auto out=ExecutionResult::error(error.what());out.not_started=true;return out;
        }
        if(catalog_) {
            std::optional<r2r::core::PrimitiveSpec> spec;
            try {
                std::string error;
                spec=catalog_->describe(prim_id, &error);
                if (!error.empty()) throw std::invalid_argument(error);
                if (spec) r2r::core::require_robot_admission(spec->compatible, context_.manifest().robot,
                    nlohmann::json::parse(params_json).value("__reqs", nlohmann::json::object()));
            } catch (const std::exception& error) {
                auto out=ExecutionResult::error(error.what());out.not_started=true;return out;
            }
            if(prim_id.find('@')!=std::string::npos && (!spec || !spec->spec_declared)) {
                auto out=ExecutionResult::error("requested primitive version is unavailable: "+prim_id);out.not_started=true;return out;
            }
            if(spec && !spec->request_schema.is_null())try {
                auto params=nlohmann::json::parse(params_json);
                const auto channel=params.value("channel",std::string());
                if(channel!="task_services" && channel!="task_goal" && !params.value("__operation_service",false)) {
                    params.update(r2r::core::normalize_primitive_request(*spec,params,true));
                    params_json=params.dump();
                }
            } catch(const std::exception& e) {
                auto out=ExecutionResult::error(e.what());out.not_started=true;return out;
            }
        }

        // Inline language: mutually exclusive locks
        if (prim_id == "R2R.Coord.Mutex") {
            std::string mode = "ACQUIRE";
            std::string resource = "";
            try {
                auto j = nlohmann::json::parse(params_json);
                mode = j.value("mode", "ACQUIRE");
                resource = j.value("resource", "");
            } catch (...) {
                if (params_json.find("RELEASE") != std::string::npos) mode = "RELEASE";
            }

            if (resource.empty()) {
                if (mode == "ACQUIRE") return context_.try_occupy(ctx.requester_uid) ? ExecutionResult::ok() : ExecutionResult::error("Node Busy (Locked)");
                else { context_.release_occupy(ctx.requester_uid); return ExecutionResult::ok(); }
            } else {
                static std::mutex mtx_locks;
                static std::map<std::string, std::string> named_locks;

                std::lock_guard<std::mutex> lk(mtx_locks);
                if (mode == "ACQUIRE") {
                    if (named_locks.count(resource) && named_locks[resource] != ctx.requester_uid) {
                        return ExecutionResult::error("Resource '" + resource + "' locked by " + named_locks[resource]);
                    }
                    named_locks[resource] = ctx.requester_uid;
                    return ExecutionResult::ok();
                } else {
                    if (named_locks.count(resource) && named_locks[resource] == ctx.requester_uid) {
                        named_locks.erase(resource);
                    }
                    return ExecutionResult::ok();
                }
            }
        }

        // Check if Python is the primitive (all go to the worker process pool) and avoid being misleading
        // "Primitive not found" warning.
        std::shared_ptr<IPrimitive> prim = nullptr;
        bool is_python_multiprocess = false;

        {
            // catalog contains a directory of the primitive of the entire environment, using the is_python checklist,
            // Avoids missing only the original Python language in the named environment when checking the global directory.
            if (catalog_ && catalog_->is_python(prim_id)) {
                is_python_multiprocess = true;
            } else if (!catalog_) {
                // catalog unplugged (unit testing, etc.): return order document inspection (old behaviour).
                std::string module_name = prim_id;
                std::replace(module_name.begin(), module_name.end(), '.', '_');
                std::filesystem::path script_path =
                    std::filesystem::path(context_.config().python_primitive_dir) / (module_name + ".py");
                if (std::filesystem::exists(script_path)) is_python_multiprocess = true;
            }
            spdlog::debug("[Scheduler] {} is_python_multiprocess={}", prim_id, is_python_multiprocess);
        }

        // If not Python Multi Process Original, try to get it from the registry
        const bool native_backend = catalog_ && catalog_->environment_of(prim_id).rfind("@native:", 0) == 0;
        if (!is_python_multiprocess && !native_backend) {
            prim = context_.registry().get_primitive(prim_id.find('@')==std::string::npos?prim_id:r2r::core::primitive_base_id(prim_id));
        }

        // Process Python Multi Process Original
        if (is_python_multiprocess || native_backend) {
            // Both backends share supervision and the node-wide process budget.
            auto& pool = PythonProcessPool::instance();

            if (!pool.is_initialized()) {
                return ExecutionResult::error("Python process pool not initialized");
            }

            spdlog::debug("[Scheduler] Routing Python primitive '{}' to process pool", prim_id);

            // Injecting port map information into parameters
            nlohmann::json params_with_mappings;
            try {
                params_with_mappings = nlohmann::json::parse(params_json);
            } catch (...) {
                params_with_mappings = nlohmann::json::object();
            }

            PythonTaskRequest req;
            req.primitive_id = prim_id;
            req.params_json = params_with_mappings.dump();  // Parameters after mapping using injection port
            // A cold/expanded Worker must initialize the same resource configuration
            // under this step's CPU policy, even if another Worker was preloaded.
            if (params_with_mappings.contains("__preload"))
                req.init_config = params_with_mappings["__preload"];
            // For process pool orientation cancellation: this leads to the Worker that carries this step
            req.session_id = ctx.task_id;
            req.step_id = ctx.step_id;
            // Named Environment: Read from the primitive spec which version of Python + venv,
            // The process pool then links the task to a worker barrel in the environment. Empty = default barrel.
            req.environment = primitive_environment(prim_id);
            // Participation in blob is sent down to Worker with a pipe frame.
            req.input_blobs = input_blobs;
            // CPU Paternity Configuration
            req.cpu_cores = ctx.cpu_cores;
            req.cpu_exclude = ctx.cpu_exclude;

            // Build sstream_context
            nlohmann::json stream_ctx = nlohmann::json::object();
            stream_ctx["session_id"] = ctx.task_id;
            stream_ctx["step_id"] = ctx.step_id;

            // Extract port name from params_json __tunnels -> topic, two tables in direction
            try {
                auto params = nlohmann::json::parse(params_json);
                const auto replica_policy = params.value("__replica_policy", nlohmann::json::object());
                const auto replica_scheduling = replica_policy.value("scheduling", nlohmann::json::object());
                const bool dynamic_stream_replica = replica_scheduling.contains("stream") &&
                    replica_scheduling["stream"].is_object();
                const bool stage_owner=params.contains("__replica_stage") && !params.value("__replica_stage_only",false);
                stream_ctx["defer_endpoints"] = dynamic_stream_replica && !stage_owner;
                if (params.contains("__tunnels") && params["__tunnels"].is_object()) {
                    // Separated the port name from -> topic by direction.
                    //
                    // Unable to synthesize a dictionary: port name is only unique in the direction, arrayed by output and
                    // The port names entered were "0", "1"... and together they covered each other -- that's exactly what happened.
                    // __tunnels plus "in:"/"out:" prefix to solve the problem, if added here
                    // A dictionary, where conflicts will recur.
                    // C++'s side of the outputs_/inputs_ is two separate forms, so the same name doesn't conflict.
                    nlohmann::json output_topics = nlohmann::json::object();
                    nlohmann::json input_topics = nlohmann::json::object();

                    // Two additional tables with port name -> "shm"/"zenoh" are available for transtask.
                    // Instead of changing the value of *_topics to object: Python side with to_py_dict
                    // All are processed by a 'value is string ' , changing shapes will affect the entire chain.
                    nlohmann::json output_transports = nlohmann::json::object();
                    nlohmann::json input_transports = nlohmann::json::object();
                    nlohmann::json output_ready_ids = nlohmann::json::object();
                    nlohmann::json input_ready_ids = nlohmann::json::object();
                    int shm_count = 0;

                    for (auto& [tunnel_key, tunnel_cfg] : params["__tunnels"].items()) {
                        if (!tunnel_cfg.contains("topic")) {
                            continue;
                        }

                        std::string topic = tunnel_cfg["topic"];
                        std::string direction = tunnel_cfg.value("direction", "output");

                        // Port name refers to the primitive_port field (the reference to get_*_stream on the primitive).
                        // map key with "in:"/"out:" prefix cannot be used directly as port name.
                        // Removes the field from the prefix of key to fit historical params when it is missing.
                        std::string port = tunnel_cfg.value("primitive_port", "");
                        if (port.empty()) {
                            auto colon = tunnel_key.find(':');
                            port = (colon == std::string::npos) ? tunnel_key
                                                                : tunnel_key.substr(colon + 1);
                        }

                        // The compilation period (Pass 3) is marked as SHARED_MEMORY's tunnel using shared memory bypasses.
                        // If both ends are divided into different nodes, recover_step will take the type.
                        // It's downgraded back to WEBSOCKET, and what you read here is downgraded values.
                        bool use_shm = !dynamic_stream_replica && tunnel_cfg.value("type", "") == "shm";
                        std::string transport = use_shm ? "shm" : "zenoh";
                        if (use_shm) shm_count++;

                        if (direction == "output") {
                            output_topics[port] = topic;
                            output_transports[port] = transport;
                            if (tunnel_cfg.contains("__expected_consumers"))
                                output_ready_ids[port] = tunnel_cfg["__expected_consumers"];
                        } else if (direction == "input") {
                            input_topics[port] = topic;
                            input_transports[port] = transport;
                            if (tunnel_cfg.contains("__consumer_id"))
                                input_ready_ids[port] = tunnel_cfg["__consumer_id"];
                        }
                    }

                    if (!output_topics.empty() || !input_topics.empty()) {
                        stream_ctx["output_topics"] = output_topics;
                        stream_ctx["input_topics"] = input_topics;
                        stream_ctx["output_transports"] = output_transports;
                        stream_ctx["input_transports"] = input_transports;
                        stream_ctx["output_ready_ids"] = output_ready_ids;
                        stream_ctx["input_ready_ids"] = input_ready_ids;

                        spdlog::debug(
                            "[Scheduler] Built stream_context for step {}: {} out, {} in, {} 走 SHM",
                            ctx.step_id, output_topics.size(), input_topics.size(), shm_count);
                    }
                }
            } catch (const std::exception& e) {
                spdlog::warn("[Scheduler] Failed to parse tunnels for stream context: {}", e.what());
            }

            req.stream_context = stream_ctx;

            // (b) The session / step eliminates the collaborative path (the upper limit will be imposed upon the exit of the primitive);
            // RPC closes the hard path (the caller has given up and is killed by force after short width).
            req.cancelled = [this, task_cancel_flag] {
                return cancel_token_.load() || (task_cancel_flag && task_cancel_flag->load());
            };
            req.hard_stop = rpc_cancelled;
            // Observe finite invocations only. Resident service command loops are
            // lifetime durations and must not become per-request inference samples.
            const auto request_params=nlohmann::json::parse(req.params_json);
            std::string profile_key;
            r2r::scheduling::Features profile_features;
            const auto channel=request_params.value("channel",std::string());
            if(catalog_ && channel!="task_services" && channel!="task_goal" &&
               !request_params.value("__operation_service",false)) {
                if(auto declared=catalog_->describe(prim_id); declared && !declared->scheduling.is_null())
                    profile_key=context_.scheduling_profiles().begin(
                        primitive_reference(declared->id,declared->version), req.environment,
                        declared->to_json(),context_.get_resource_status(),profile_features);
            }
            struct ProfileCompletion {
                r2r::scheduling::RuntimeProfiles& profiles;
                const std::string& key;
                const r2r::scheduling::Features& features;
                double execution_ms=0;
                bool success=false;
                ~ProfileCompletion() {
                    if(!key.empty())try { profiles.finish(key,features,execution_ms,success); } catch(...) {}
                }
            } profile_completion{context_.scheduling_profiles(),profile_key,profile_features};
            std::shared_ptr<void> replica_memory;
            if(request_params.contains("__replica_policy")) {
                req.acquisition_timeout_ms=1000;
                req.keep_idle_workers=request_params.value("__replica_enabled",false)?0:1;
                const auto& policy=request_params["__replica_policy"];
                const auto declared=catalog_?catalog_->describe(prim_id):std::nullopt;
                if(!declared || primitive_capability_contract(declared->to_json())!=primitive_capability_contract(policy.at("contract"))) {
                    auto out=ExecutionResult::error("Replica primitive contract changed before loading");out.not_started=true;return out;
                }
                const auto contract=r2r::core::SchedulingContract::from_json(policy.at("scheduling"));
                auto resource=context_.get_resource_status();
                for(int i=0;i<20 && !resource.ram_measured;++i) {
                    if(req.cancelled())break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));resource=context_.get_resource_status();
                }
                if(!resource.ram_measured || (contract.vram_mb>0 && !resource.vram_measured)) {
                    auto out=ExecutionResult::error("Replica admission needs measured RAM and requested VRAM capacity");out.not_started=true;return out;
                }
                auto& ledger=context_.replica_capacity();
                const auto node=context_.manifest().uuid,allocation=ctx.task_id+"/"+ctx.step_id;
                try {
                    // Conservative admission subtracts declared active reservations
                    // from measured free memory. Loading and draining stay reserved.
                    ledger.configure(node,{double(resource.available_ram_mb),
                        resource.vram_measured ? double(resource.available_vram_mb) : 0.0},{0,0});
                    if(!ledger.reserve(allocation,node,{contract.ram_mb,contract.vram_mb},ledger.revision()))
                        throw std::runtime_error("Replica memory reservation rejected");
                } catch(const std::exception& error) {auto out=ExecutionResult::error(error.what());out.not_started=true;return out;}
                replica_memory=std::shared_ptr<void>(nullptr,[&ledger,allocation](void*){ledger.release(allocation);});
            }
            PythonTaskResult result = pool.execute(req);
            profile_completion.execution_ms=result.execution_ms;

            // Convert Result
            ExecutionResult exec_result;
            exec_result.success = result.success;
            exec_result.message = result.message;
            exec_result.error_code = result.killed ? PythonTaskResult::kKilledExitCode : result.exit_code;
            exec_result.data = result.data;
            exec_result.checkpoint = result.checkpoint;
            exec_result.not_started = result.not_started;
            // The original blob output comes back with the frame of the result and goes straight into the ExecutionResult.
            // The cross-node transfer (BlobOutbox + caller back) is ready to return to its direction.
            // So when you fill this in, the Python original output can go back across the node to the caller.
            exec_result.blobs = std::move(result.blobs);

            auto validated=validate_result(std::move(exec_result));
            profile_completion.success=validated.success;
            return validated;
        }

        // If prim is empty, the primitive does not exist.
        if (!prim) {
            return ExecutionResult::error("Primitive not found: " + prim_id);
        }

        // C++ primitive (direct execution within the daemon process; Python primitive is above route to process pool)
        auto checker = [this, task_cancel_flag, rpc_cancelled]() { return cancel_token_.load() || (task_cancel_flag && task_cancel_flag->load()) || rpc_cancelled(); };
        return validate_result(prim->generic_execute(params_json, input_blobs, checker).get());
    }
}

nlohmann::json TaskScheduler::resource_snapshot(const nlohmann::json& filters) {
    if (!filters.is_object()) throw std::invalid_argument("resource filters must be an object");
    for (const auto* key : {"node_uid", "session_id", "step_id"})
        if (filters.contains(key) && (!filters[key].is_string() || filters[key].get<std::string>().size() > 256))
            throw std::invalid_argument(std::string(key) + " must be a string of at most 256 bytes");
    const auto node_uid = filters.value("node_uid", std::string());
    if (node_uid.find_first_of("*/?#\\\r\n") != std::string::npos) throw std::invalid_argument("node_uid must identify one node");
    for (const auto* key : {"offset", "limit"})
        if (filters.contains(key) && (!filters[key].is_number_integer() || filters[key].get<int64_t>() < 0 || filters[key].get<int64_t>() > 1000000))
            throw std::invalid_argument(std::string(key) + " is outside 0..1000000");
    const auto offset = filters.value("offset", size_t(0));
    const auto limit = filters.value("limit", size_t(256));
    if (limit < 1 || limit > 1000) throw std::invalid_argument("limit must be 1..1000");
    const auto local = context_.manifest().uuid;
    if (!node_uid.empty() && node_uid != local) {
        if (!transport_) throw std::runtime_error("transport unavailable");
        auto remote_filters = filters; remote_filters.erase("node_uid"); remote_filters.erase("__token");
        auto response = transport_->call_remote_primitive(node_uid, "__resource_snapshot_v1__", remote_filters.dump(), local);
        if (!response.success) throw std::runtime_error(response.message);
        return response.data;
    }
    auto result = r2r::core::RuntimeResources::instance().snapshot([&] {
        return nlohmann::json{{"node_uid", local}, {"workers", r2r::core::PythonProcessPool::instance().resource_workers()},
            {"steps", nlohmann::json::array()}};
    });
    struct Row { std::string session, step, action, node, state; bool background; };
    std::vector<Row> rows;
    const auto sid_filter = filters.value("session_id", std::string());
    const auto step_filter = filters.value("step_id", std::string());
    size_t total = 0;
    rows.reserve(limit);
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        auto begin = sid_filter.empty() ? active_sessions_.begin() : active_sessions_.find(sid_filter);
        for (auto it = begin; it != active_sessions_.end(); ++it) {
            const auto& sid = it->first; const auto& session = it->second;
            if (!sid_filter.empty() && sid != sid_filter) break;
            const auto count = step_filter.empty() ? session.steps.size() : session.steps.count(step_filter);
            if (total + count <= offset || rows.size() == limit) { total += count; continue; }
            const auto skip = offset > total ? offset - total : 0;
            auto step_it = step_filter.empty() ? session.steps.begin() : session.steps.find(step_filter);
            std::advance(step_it, skip);
            for (; step_it != session.steps.end() && rows.size() < limit; ++step_it) {
                const auto& id = step_it->first; const auto& info = step_it->second;
                if (!step_filter.empty() && id != step_filter) break;
                auto running = running_tasks_.find(sid + "/" + id);
                std::string state = info.skipped ? "SKIPPED" : info.result_committed ? (info.result_failed ? "FAILED" : "COMPLETED") :
                    running != running_tasks_.end() ? "RUNNING" : info.launched ? "DISPATCHED" : "PENDING";
                rows.push_back({sid, id, info.last_unit.primitive_name(), info.current_node_uid, state, info.is_background});
            }
            total += count;
        }
    }
    auto steps = nlohmann::json::array();
    for (const auto& row : rows) steps.push_back({{"session_id", row.session}, {"step_id", row.step},
        {"action", row.action}, {"node_uid", row.node}, {"state", row.state}, {"background", row.background}});
    auto& workers = result["workers"];
    workers.erase(std::remove_if(workers.begin(), workers.end(), [&](const auto& worker) {
        return (!sid_filter.empty() && worker["session_id"] != sid_filter) ||
            (!step_filter.empty() && worker["step_id"] != step_filter);
    }), workers.end());
    result["steps"] = std::move(steps); result["steps_total"] = total;
    result["steps_offset"] = offset; result["steps_limit"] = limit;
    result["steps_truncated"] = offset + rows.size() < total;
    r2r::core::attribute_step_resources(result);
    return result;
}
}
