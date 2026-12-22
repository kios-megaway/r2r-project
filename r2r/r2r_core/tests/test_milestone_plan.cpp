#include <catch.hpp>
#include "r2r/collab/milestone_plan.hpp"
using nlohmann::json;
using namespace r2r::collab;
namespace {
auto lookup = [](const std::string&, const std::string&, bool) { return std::string("stream"); };
json fixture() {
    return json::parse(R"({"steps":[
        {"step_id":"camera","action":"Camera","background":true,"outputs":{"frames":"video"}},
        {"step_id":"grasp","action":"VLA","inputs":{"image":"video"},"waits":{"start":"camera"},
         "milestone":{"inputs":{"image":"video"},"evaluator":{"profile":"local"},"criteria":[{"id":"grasped","description":"cup held"}]}},
        {"step_id":"next","action":"Move","waits":{"start":"grasp"}}
    ]})");
}
}
TEST_CASE("milestone lowering preserves stream fanout and public completion gate", "[milestone]") {
    auto input = fixture(); auto result = expand_milestones(input, lookup);
    REQUIRE(input["steps"].size() == 3);
    REQUIRE(result["steps"].size() == 4);
    REQUIRE(result["steps"][1]["step_id"] == "__ms_action_grasp");
    REQUIRE(result["steps"][2]["step_id"] == "grasp");
    REQUIRE(result["steps"][2]["action"] == "R2R.VLM.Milestone");
    REQUIRE(result["steps"][1]["inputs"] == result["steps"][2]["inputs"]);
    REQUIRE(result["steps"][3]["waits"]["start"] == "grasp");
    REQUIRE(result["steps"][2]["waits"]["start"]["and"][0] == "__ms_action_grasp");
    REQUIRE_FALSE(result["steps"][2].contains("outputs"));
}
TEST_CASE("disabled milestone and ordinary tasks preserve legacy semantics", "[milestone]") {
    auto input = fixture(); input["steps"][1]["milestone"] = {{"enabled",false},{"unused","ignored"}};
    auto expected = input; expected["steps"][1].erase("milestone");
    REQUIRE(expand_milestones(input, {}) == expected);
    REQUIRE(expand_milestones(expected, {}) == expected);
}
TEST_CASE("milestone rejects Blob or missing/ambiguous stream producers", "[milestone]") {
    auto p = fixture();
    REQUIRE_THROWS_AS(expand_milestones(p, [](const std::string&, const std::string&, bool) { return std::string("rpc"); }), MilestonePlanError);
    p["steps"][0].erase("outputs"); REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    p = fixture(); p["steps"].push_back(p["steps"][0]); REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    p = fixture(); p["steps"][0]["background"] = false; REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
}
TEST_CASE("unsupported combinations and malformed policies fail closed", "[milestone]") {
    for (const auto* k : {"background","role","loop","race","emits","signals","retry","max_retries"}) {
        auto p = fixture(); p["steps"][1][k] = true;
        REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    }
    for (const auto& invalid : {json("yes"),json(3),json::array()}) {
        auto p = fixture(); p["steps"][1]["milestone"] = invalid;
        REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    }
    for (const auto* k : {"on_fail","on_error","on_uncertain"}) {
        auto p = fixture(); p["steps"][1]["milestone"][k] = "replan";
        REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    }
    auto p = fixture(); p["steps"][1]["milestone"]["enabled"] = "false";
    REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
}
TEST_CASE("criteria profile and time contracts are validated", "[milestone]") {
    auto p = fixture(); auto& m = p["steps"][1]["milestone"];
    m["evaluator"]["base_url"] = "http://untrusted";
    REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    m["evaluator"].erase("base_url"); m["criteria"].push_back(m["criteria"][0]);
    REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    m["criteria"].erase(1); m["observation"] = {{"timeout_ms",-1}};
    REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    m["observation"] = {{"timeout_ms",3000},{"settle_ms",100},{"selection","first_after_action"}};
    m["on_fail"] = "continue";
    REQUIRE(expand_milestones(p,lookup)["steps"][2]["params"]["milestone"]["on_fail"] == "continue");
}
TEST_CASE("lowered waits cycles and action-success bypass are rejected", "[milestone]") {
    auto p = fixture(); p["steps"][1]["waits"]["start"] = "next";
    REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    p = fixture(); p["steps"][2]["waits"]["start"] = "__ms_action_grasp";
    REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    p = fixture(); p["steps"][2]["waits"]["start"] = "grasp.early";
    REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
}
TEST_CASE("milestone evaluator can use global config without a profile", "[milestone]") {
    auto p = fixture();
    p["steps"][1]["milestone"].erase("evaluator");
    REQUIRE_NOTHROW(expand_milestones(p,lookup));
    p["steps"][1]["milestone"]["evaluator"] = {{"timeout_ms",2000}};
    REQUIRE_NOTHROW(expand_milestones(p,lookup));
    for (const auto& bad : {json(""),json(1),json(nullptr)}) {
        p["steps"][1]["milestone"]["evaluator"]["profile"] = bad;
        REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    }
}
TEST_CASE("goal context lowered to same Stream as action and explicit producer dependency", "[milestone]") {
    auto p=fixture();
    p["steps"].push_back({{"step_id","goal_input"},{"action","R2R.FC.Goal.WebSocket"},{"background",true},{"outputs",{{"goal","target"}}}});
    p["steps"][1]["inputs"]["goal"]="target";
    p["steps"][1]["milestone"]["context_inputs"]={{"goal","target"}};
    auto lowered=expand_milestones(p,lookup);
    REQUIRE(lowered["steps"][2]["inputs"]["goal"]=="target");
    REQUIRE(lowered["steps"][2]["waits"]["start"]["and"][2]=="goal_input");
    SECTION("different target stream") {
        p["steps"][1]["inputs"]["goal"]="other";
        REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    }
    SECTION("context is not arbitrary dynamically updated publisher") {
        p["steps"][3]["action"]="OtherProducer";
        REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    }
    SECTION("RPC goal input") {
        REQUIRE_THROWS_AS(expand_milestones(p,[](const std::string&,const std::string& port,bool){return port=="goal"?"rpc":"stream";}),MilestonePlanError);
    }
    SECTION("missing goal context producer") {
        p["steps"].erase(3);
        REQUIRE_THROWS_AS(expand_milestones(p,lookup),MilestonePlanError);
    }
}

TEST_CASE("milestone retains live Stream outputs on internal action, never gate or Blob", "[milestone]") {
    auto p=fixture();
    p["steps"][1]["outputs"]={{"commands","motion"}};
    p["steps"].push_back({{"step_id","control"},{"action","Controller"},{"background",true},{"inputs",{{"commands","motion"}}}});
    auto out=expand_milestones(p,lookup);
    REQUIRE(out["steps"][1]["outputs"]["commands"]=="motion");
    REQUIRE_FALSE(out["steps"][2].contains("outputs"));
    REQUIRE(out["steps"][3]["waits"]["start"]=="grasp");
    REQUIRE_THROWS(expand_milestones(p,[](const std::string&,const std::string& port,bool){return port=="commands"?"rpc":"stream";}));
    p["steps"][3]["waits"]={{"start","grasp"}};
    REQUIRE_THROWS(expand_milestones(p,lookup));
}

TEST_CASE("Milestone evaluator selection and generated locks survive lowering", "[milestone][contracts]") {
    auto plan = fixture();
    plan["steps"][1]["requires"] = {{"version", "action-v1"}};
    plan["steps"][1]["milestone"]["evaluator"] = {
        {"primitive", "R2R.Test.Evaluator"}, {"profile", "local"}, {"requires", {{"version", "evaluator-v1"}}}};
    const auto lowered = expand_milestones(plan, lookup);
    CHECK(lowered["steps"][1]["requires"]["version"] == "action-v1");
    CHECK(lowered["steps"][2]["action"] == "R2R.Test.Evaluator");
    CHECK(lowered["steps"][2]["requires"]["version"] == "evaluator-v1");
    CHECK_FALSE(lowered["steps"][2]["params"]["milestone"]["evaluator"].contains("requires"));
    CHECK_FALSE(lowered["steps"][2]["params"]["milestone"]["evaluator"].contains("primitive"));
    plan["steps"][1]["action"] = "R2R.Test.Evaluator";
    CHECK_THROWS_AS(expand_milestones(plan, lookup), MilestonePlanError);
}
