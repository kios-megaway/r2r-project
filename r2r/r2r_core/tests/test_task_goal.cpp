#include <catch.hpp>
#include "r2r/collab/task_goal.hpp"
#include "r2r/collab/operation_observation.hpp"
#include "r2r/core/primitive_catalog.hpp"
#include "r2r/core/daemon_protocol.hpp"
using nlohmann::json;
using namespace r2r::collab;
namespace {
json task(){return json::parse(R"({"id":"simple","operations":{"steps":[{"step_id":"pick","milestone":"verify"},"pack"]},
 "steps":[{"step_id":"camera","action":"Camera","background":true,"outputs":{"frames":"video"}},
 {"step_id":"pick","action":"Pick","inputs":{"image":"video"}},
 {"step_id":"verify","action":"Verify","inputs":{"image":"video"}},
 {"step_id":"pack","action":"Pack"}]})");}
}
TEST_CASE("task operations generates control wiring without touching sensor streams", "[goal]"){
    auto p=task();auto lowered=expand_task_operations(p);
    REQUIRE(p.contains("operations"));REQUIRE_FALSE(lowered.contains("operations"));
    REQUIRE(lowered["steps"].size()==5);REQUIRE(lowered["steps"][0]==p["steps"][0]);
    REQUIRE(lowered["steps"][1]["inputs"]==p["steps"][1]["inputs"]);
    REQUIRE(lowered["steps"][1]["background"]==true);
    REQUIRE(lowered["steps"][1]["params"]["channel"]=="task_goal");
    REQUIRE(lowered["steps"][4]["action"]=="R2R.Core.TaskService");
    REQUIRE_FALSE(lowered["steps"][4].contains("inputs"));
    auto sources=managed_operation_sources(lowered,[](const std::string&){return std::string("r2r.operation.v1");});
    REQUIRE(sources.size()==1);REQUIRE(sources[0]["goal_service"]==true);
    auto old=p;old.erase("operations");REQUIRE(expand_task_operations(old)==old);
}
TEST_CASE("automatic operations rejects ambiguous author/control lifecycle", "[goal]"){
    auto p=task();
    SECTION("missing actor"){p["operations"]["steps"][0]["step_id"]="missing";}
    SECTION("duplicate actor"){p["operations"]["steps"].push_back("pick");}
    SECTION("explicit channel"){p["steps"][1]["params"]={{"channel","custom"}};}
    SECTION("finite actor"){p["steps"][1]["background"]=false;}
    SECTION("DAG wait"){p["steps"][1]["waits"]={{"start","camera"}};}
    SECTION("finite nonparticipant"){p["steps"][0]["background"]=false;}
    SECTION("nested milestone"){p["steps"][1]["milestone"]={{"enabled",false}};}
    SECTION("reserved id"){p["steps"][0]["step_id"]="r2r_task_service";}
    SECTION("loop"){p["steps"][1]["loop"]=2;}
    SECTION("invalid option"){p["operations"]["queue"]=true;}
    SECTION("timeout type"){p["operations"]["ready_timeout_ms"]=true;}
    SECTION("timeout bound"){p["operations"]["operation_timeout_ms"]=0;}
    REQUIRE_THROWS(expand_task_operations(p));
}
TEST_CASE("built-in task service is available without robot manifest registration", "[goal]"){
    r2r::core::PrimitiveCatalog catalog;catalog.build(std::vector<r2r::core::EnvironmentScan>{});
    auto spec=catalog.describe("R2R.Core.TaskService");REQUIRE(spec.has_value());
    REQUIRE(spec->spec_declared);REQUIRE(catalog.is_python("R2R.Core.TaskService"));
    REQUIRE(spec->resident);
    r2r::core::DaemonCommand c;c.command="submit_goal";
    REQUIRE(c.type()==r2r::core::CommandType::SUBMIT_GOAL);
    c.command="start_task";REQUIRE(c.type()==r2r::core::CommandType::START_TASK);
    c.command="goal_status";REQUIRE(c.type()==r2r::core::CommandType::GOAL_STATUS);
    REQUIRE_THROWS(call_task_goal("../unsafe",{}));
}
