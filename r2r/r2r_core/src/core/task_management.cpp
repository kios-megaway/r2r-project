#include "r2r/core/daemon_server.hpp"
#include "r2r/collab/task_registry.hpp"
#include "r2r/collab/task_scheduler.hpp"
#include "r2r/collab/plan_validator.hpp"
#include <array>
#include <random>
#include <sstream>
#include <iomanip>

namespace r2r::core {
namespace {
std::string task_uuid() {
    std::random_device rng;std::array<unsigned char,16> bytes;
    for(auto& byte:bytes)byte=static_cast<unsigned char>(rng());
    bytes[6]=(bytes[6]&0x0f)|0x40;bytes[8]=(bytes[8]&0x3f)|0x80;
    std::ostringstream out;
    for(size_t i=0;i<bytes.size();++i) {if(i==4||i==6||i==8||i==10)out<<'-';out<<std::hex<<std::setw(2)<<std::setfill('0')<<int(bytes[i]);}
    return out.str();
}
}
DaemonResponse DaemonServer::handle_task_management(const DaemonCommand& cmd) {
    if(!task_registry_)return DaemonResponse::error("task registry unavailable",json::object(),"RUNTIME_UNAVAILABLE");
    const auto& p=cmd.params;
    try {
        std::shared_ptr<TaskLaunchLedger> ledger;
        const auto run_id=p.value("run_request_id",std::string());
        if(cmd.command=="task_run_lookup" || p.contains("run_request_id")) {
            if(run_id.empty() || run_id.size()>128 || run_id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos)
                throw std::invalid_argument("invalid run_request_id");
            std::lock_guard<std::mutex> lock(task_launch_mutex_);
            if(!task_launch_ledger_) {
                const auto stats=task_scheduler_->journal().stats();
                if(!stats.value("persistent",false))return DaemonResponse::error("durable launch requires a persistent journal directory",json::object(),"PERSISTENCE_REQUIRED");
                task_launch_ledger_=std::make_shared<TaskLaunchLedger>(stats.at("log_dir").get<std::string>()+"/launches.sqlite3");
            }
            ledger=task_launch_ledger_;
        }
        if(cmd.command=="task_run_lookup") {
            auto receipt=ledger->lookup(run_id);
            return receipt?DaemonResponse::ok("Launch receipt",*receipt):DaemonResponse::error("unknown launch request",json::object(),"RUN_REQUEST_NOT_FOUND");
        }
        if(cmd.command=="task_list")return DaemonResponse::ok("Task definitions",task_registry_->snapshot());
        if(cmd.command=="task_get")return DaemonResponse::ok("Task definition",task_registry_->describe(p.at("task_id").get<std::string>()));
        if(cmd.command=="task_run") {
            if(!task_scheduler_)return DaemonResponse::error("task runtime unavailable",json::object(),"RUNTIME_UNAVAILABLE");
            if(p.contains("expected_revision") && (!p["expected_revision"].is_number_integer() || p["expected_revision"].get<int64_t>()<0))
                return DaemonResponse::error("expected_revision must be a nonnegative integer",json::object(),"INVALID_ARGUMENT");
            const auto id=p.at("task_id").get<std::string>();
            const auto debug=p.value("debug",json());
            if(!debug.is_null())r2r::collab::SessionDebugger::validate(debug);
            const json identity=ledger?json{{"task_id",id},{"params",p.value("params",json::object())},{"debug",debug}}:json();
            if(ledger)if(auto previous=ledger->lookup(run_id)) {
                ledger->reserve(run_id,identity,*previous);
                auto result=*previous;result["duplicate"]=true;return DaemonResponse::ok("Existing launch",result);
            }
            const auto definition=task_registry_->describe(id);
            if(p.contains("expected_revision") && p["expected_revision"]!=definition["revision"])
                return DaemonResponse::error("task registry changed; query task_get before running",definition,"REVISION_CONFLICT");
            const auto& plan=definition["task"]["plan"];
            auto validation=r2r::collab::validate_plan(plan,catalog_);
            if(!validation.valid)return DaemonResponse::error("task validation failed",validation.to_json(),"INVALID_PLAN");
            const auto params=p.value("params",json::object());
            if(!params.is_object())return DaemonResponse::error("params.params must be an object",json::object(),"INVALID_ARGUMENT");
            std::string session=ledger?"sess_"+task_uuid():std::string();
            json receipt={{"session_id",session},{"task_id",id},{"revision",definition["revision"]},{"run_request_id",run_id},{"launch_state","RESERVED"}};
            if(ledger && !ledger->reserve(run_id,identity,receipt))return DaemonResponse::ok("Existing launch",*ledger->lookup(run_id));
            json launch={{"revision",definition["revision"]},{"run_request_id",run_id}};
            if(ledger)launch["session_id"]=session;
            // Capture once; updates/removals affect only future calls.
            if(!task_scheduler_->execute_named_plan(plan,id,params,&session,debug,launch)) {
                receipt["session_id"]=session;receipt["launch_state"]="FAILED";if(ledger)ledger->complete(run_id,receipt);
                auto summary = task_scheduler_->journal().get_session(session);
                return DaemonResponse::error("task failed to start",{{"session_id",session},{"task_id",id},
                    {"detail",summary ? summary->first_error_detail : std::string()}},"TASK_START_FAILED");
            }
            receipt["session_id"]=session;receipt["launch_state"]="STARTED";if(ledger)ledger->complete(run_id,receipt);
            return DaemonResponse::ok("Task started",receipt);
        }
        if(!p.contains("expected_revision") || !p["expected_revision"].is_number_integer() || p["expected_revision"].get<int64_t>()<0)
            return DaemonResponse::error("expected_revision is required; query task_list first",json::object(),"INVALID_ARGUMENT");
        const auto revision=p["expected_revision"].get<uint64_t>();
        if(cmd.command=="task_reload")return DaemonResponse::ok("Task definitions reloaded; running sessions unchanged",task_registry_->reload(revision));
        if(cmd.command=="task_load") {
            const auto source=p.at("source").get<std::string>();
            return DaemonResponse::ok("Task definitions loaded",task_registry_->load_sources({source},false,revision));
        }
        if(cmd.command=="task_remove")return DaemonResponse::ok("Task definition removed; running sessions unchanged",
            task_registry_->remove(p.at("task_id").get<std::string>(),revision));
        if(cmd.command=="task_register") {
            auto plan=p.at("plan");
            if(!plan.is_object() || plan.dump().size()>4*1024*1024)
                return DaemonResponse::error("plan must be an object up to 4 MiB",json::object(),"INVALID_ARGUMENT");
            if(!plan.contains("id"))plan["id"]=task_uuid();
            auto validation=r2r::collab::validate_plan(plan,catalog_);
            if(!validation.valid)return DaemonResponse::error("task validation failed",validation.to_json(),"INVALID_PLAN");
            return DaemonResponse::ok("Task definition registered",task_registry_->put(plan,revision));
        }
        return DaemonResponse::error("unknown task command",json::object(),"UNKNOWN_COMMAND");
    } catch(const r2r::collab::TaskRegistryError& error) {
        auto details=error.code=="REVISION_CONFLICT"?task_registry_->snapshot():json::object();
        return DaemonResponse::error(error.what(),details,error.code);
    } catch(const std::exception& error) {
        return DaemonResponse::error(error.what(),json::object(),std::string(error.what())=="RUN_REQUEST_CONFLICT"?"RUN_REQUEST_CONFLICT":"INVALID_ARGUMENT");
    }
}
}
