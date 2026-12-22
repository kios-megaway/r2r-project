// The former test used the removed PlanValidator/DistributedTaskUnit API.
// Exercise the actual JSON + PrimitiveCatalog validation boundary used by daemon.
#include "catch.hpp"
#include "r2r/collab/plan_validator.hpp"
#include "r2r/collab/task_authoring.hpp"
#include "r2r/collab/task_arbitration.hpp"
#include <filesystem>
#include <fstream>
#include <map>
#include <unistd.h>
using nlohmann::json;
using namespace r2r::collab;
using namespace r2r::core;
namespace {
struct Fixture {
    std::filesystem::path dir;
    PrimitiveCatalog catalog;
    json compatible = json::array();
    Fixture() {
        char path[] = "/tmp/r2r-plan-validator-XXXXXX";
        dir = mkdtemp(path);
        std::ofstream(dir / "R2R_Test_Action.py") << "# never imported by test\n";
        catalog.set_python_resolver([this](const std::string& id, const std::string&, std::string*)
                -> std::optional<json> {
            return json{{"id", id}, {"lang", "python"}, {"version", "1.0.0"}, {"author", "tests"},
                {"summary", "fixture"}, {"compatible", compatible}, {"result_channels", json::array({{{"name", "count"}, {"type", "int"}}})}, {"waits", json::array()}, {"emits", json::array()}, {"args", json::array({
                {{"name", "count"}, {"type", "int"}, {"required", true}},
                {{"name", "mode"}, {"type", "string"}, {"enum", {"fast", "slow"}}}
            })}, {"inputs", json::array()}, {"outputs", json::array()}};
        });
        catalog.build(dir.string());
    }
    ~Fixture() { std::filesystem::remove_all(dir); }
    PlanValidation validate(const json& p) { return validate_plan(p, catalog); }
};
json step(const std::string& id) {
    return {{"step_id", id}, {"action", "R2R.Test.Action"}, {"params", {{"count", 1}}}};
}
bool issue(const PlanValidation& result, const std::string& code) {
    for (const auto& i : result.issues) if (i.code == code) return true;
    return false;
}
}
TEST_CASE("JSON plan validation rejects malformed structure", "[plan]") {
    Fixture f;
    REQUIRE(issue(f.validate(json::array()), "plan-not-object"));
    REQUIRE(issue(f.validate({{"steps", json::array()}}), "no-steps"));
    REQUIRE(issue(f.validate({{"steps", json::array({1})}}), "step-not-object"));
    REQUIRE(issue(f.validate({{"steps", json::array({{{"step_id", "x"}}})}}), "missing-action"));
}
TEST_CASE("JSON plan validation checks capability arguments", "[plan]") {
    Fixture f;
    auto p = json{{"steps", json::array({step("x")})}};
    REQUIRE(f.validate(p).valid);
    SECTION("unknown action") {
        p["steps"][0]["action"] = "R2R.Does.NotExist";
        REQUIRE(issue(f.validate(p), "unknown-action"));
    }
    SECTION("missing required") {
        p["steps"][0]["params"].erase("count");
        REQUIRE(issue(f.validate(p), "missing-required-arg"));
    }
    SECTION("wrong type") {
        p["steps"][0]["params"]["count"] = "one";
        REQUIRE(issue(f.validate(p), "arg-type-mismatch"));
    }
    SECTION("enum") {
        p["steps"][0]["params"]["mode"] = "invalid";
        REQUIRE(issue(f.validate(p), "arg-not-in-enum"));
    }
}
TEST_CASE("JSON plan validation checks DAG dependencies", "[plan]") {
    Fixture f;
    json p = {{"steps", json::array({step("a"), step("b"), step("c")})}};
    p["steps"][1]["depends_on"] = "a";
    p["steps"][2]["depends_on"] = json::array({"a", "b"});
    REQUIRE(f.validate(p).valid);
    SECTION("cycle") {
        p["steps"][0]["depends_on"] = "c";
        REQUIRE(issue(f.validate(p), "dependency-cycle"));
    }
    SECTION("unknown dependency") {
        p["steps"][0]["depends_on"] = "missing";
        REQUIRE(issue(f.validate(p), "unknown-dependency"));
    }
    SECTION("duplicate id") {
        p["steps"][2]["step_id"] = "b";
        REQUIRE(issue(f.validate(p), "duplicate-step-id"));
    }
}

// Port data type verification.
#include "r2r/core/msg_types.hpp"
namespace {
struct TypedFixture {
    std::filesystem::path dir;
    PrimitiveCatalog catalog;
    // Port type for each primitive: id -> { output type , input type }
    std::map<std::string, std::pair<std::string, std::string>> types;
    TypedFixture() {
        char path[] = "/tmp/r2r-plan-types-XXXXXX";
        dir = mkdtemp(path);
        for (const char* n : {"R2R_Cam_A.py", "R2R_Sink_B.py", "R2R_Sink_C.py", "R2R_Raw_D.py"})
            std::ofstream(dir / n) << "# never imported\n";
        types = {{"R2R.Cam.A", {"sensor_msgs/msg/Image", ""}},
                 {"R2R.Sink.B", {"", "sensor_msgs/Image"}},
                 {"R2R.Sink.C", {"", "geometry_msgs/msg/Twist"}},
                 {"R2R.Raw.D", {"", ""}}};
        catalog.set_python_resolver([this](const std::string& id, const std::string&, std::string*)
                -> std::optional<json> {
            const auto& t = types.at(id);
            json outs = json::array(), ins = json::array();
            if (id == "R2R.Cam.A") outs.push_back({{"name", "rgb"}, {"type", t.first}});
            else ins.push_back({{"name", "rgb"}, {"type", t.second}});
            if (id == "R2R.Sink.B")
                ins.push_back({{"name", "mask"}, {"type", "sensor_msgs/msg/Image"}, {"required", false}});
            return json{{"id", id}, {"lang", "python"}, {"version", "1.0.0"}, {"author", "tests"},
                {"summary", "fixture"}, {"waits", json::array()}, {"emits", json::array()}, {"args", json::array()}, {"inputs", ins}, {"outputs", outs}};
        });
        catalog.build(dir.string());
    }
    ~TypedFixture() { std::filesystem::remove_all(dir); }
    PlanValidation wire(const std::string& sink) {
        json p = {{"steps", json::array({
            {{"step_id", "cam"}, {"action", "R2R.Cam.A"}, {"outputs", {{"rgb", "v"}}}},
            {{"step_id", "sink"}, {"action", sink}, {"inputs", {{"rgb", "v"}}}}})}};
        return validate_plan(p, catalog);
    }
};
}
TEST_CASE("Port types: matching types pass, short names normalize", "[plan][types]") {
    set_type_check_mode(TypeCheckMode::Strict);
    TypedFixture f;
    auto r = f.wire("R2R.Sink.B");
    INFO(r.to_json().dump());
    REQUIRE(r.valid);
}
TEST_CASE("Port types: mismatch rejected in strict, warned in warn, skipped in off", "[plan][types]") {
    TypedFixture f;
    set_type_check_mode(TypeCheckMode::Strict);
    auto r = f.wire("R2R.Sink.C");
    REQUIRE_FALSE(r.valid);
    REQUIRE(issue(r, "port-type-mismatch"));
    set_type_check_mode(TypeCheckMode::Warn);
    r = f.wire("R2R.Sink.C");
    REQUIRE(r.valid);
    REQUIRE(issue(r, "port-type-mismatch"));
    set_type_check_mode(TypeCheckMode::Off);
    r = f.wire("R2R.Sink.C");
    REQUIRE(r.valid);
    REQUIRE_FALSE(issue(r, "port-type-mismatch"));
    set_type_check_mode(TypeCheckMode::Strict);
}
TEST_CASE("Port types: undeclared and unknown types rejected", "[plan][types]") {
    set_type_check_mode(TypeCheckMode::Strict);
    TypedFixture f;
    auto r = f.wire("R2R.Raw.D");
    REQUIRE_FALSE(r.valid);
    REQUIRE(issue(r, "invalid-primitive-spec"));
    REQUIRE(r.issues.front().message.find("inputs[0].type") != std::string::npos);
    f.types["R2R.Raw.D"].second = "my_pkg/msg/Nope";
    // describe resulted in a catalog cache, a new catalog
    TypedFixture g;
    g.types["R2R.Raw.D"].second = "my_pkg/msg/Nope";
    r = g.wire("R2R.Raw.D");
    REQUIRE(issue(r, "unknown-port-type"));
}

TEST_CASE("Plans require declared input ports to be bound", "[plan][types]") {
    TypedFixture fixture;
    json plan = {{"steps", json::array({
        {{"step_id", "cam"}, {"action", "R2R.Cam.A"}, {"outputs", {{"rgb", "v"}}}},
        {{"step_id", "sink"}, {"action", "R2R.Sink.B"}}
    })}};
    auto& sink = plan["steps"][1];
    auto result = validate_plan(plan, fixture.catalog);
    REQUIRE_FALSE(result.valid);
    REQUIRE(issue(result, "missing-required-input"));
    REQUIRE(result.issues.front().field == "inputs.rgb");

    sink["inputs"] = {{"rgb", ""}};
    result = validate_plan(plan, fixture.catalog);
    REQUIRE(issue(result, "missing-required-input"));
    REQUIRE(issue(result, "missing-tunnel-var"));

    sink["inputs"] = json::array({{{"port", "rgb"}, {"var", "v"}}});
    REQUIRE(validate_plan(plan, fixture.catalog).valid);
    sink["inputs"] = {{"rgb", "v"}};
    REQUIRE(validate_plan(plan, fixture.catalog).valid);
}

TEST_CASE("CPU affinity fields reject malformed plans before scheduling", "[plan][cpu]") {
    Fixture f;
    for (const auto* field : {"cpu_cores", "cpu_exclude"}) {
        for (auto value : std::vector<json>{"0-3", nullptr, true, 1, json::array({true}),
                json::array({0.5}), json::array({-1}), json::array({1024}), json::array({0, 0}),
                json::array({std::numeric_limits<uint64_t>::max()})}) {
            auto s = step("cpu"); s[field] = value;
            auto checked = f.validate({{"steps", json::array({s})}});
            REQUIRE_FALSE(checked.valid);
            REQUIRE(issue(checked, "invalid-cpu-affinity"));
            bool located = false;
            for (const auto& error : checked.issues)
                if (error.code == "invalid-cpu-affinity" && error.step_id == "cpu" && error.field == field) located = true;
            REQUIRE(located);
        }
    }
    auto s = step("cpu");
    s["cpu_cores"] = json::array(); s["cpu_exclude"] = json::array({1, 2});
    REQUIRE(f.validate({{"steps", json::array({s})}}).valid);
    s["cpu_cores"] = json::array({1023}); // Availability must be checked on the executing node, not here.
    REQUIRE(f.validate({{"steps", json::array({s})}}).valid);
    s["params"]["__cpu_cores"] = "0-3";
    REQUIRE(issue(f.validate({{"steps", json::array({s})}}), "invalid-cpu-affinity"));
}

TEST_CASE("Malformed params remain validation issues with optional call contracts", "[plan][request_contract]") {
    Fixture f;
    for(const auto& value:{json(nullptr),json::array(),json(1),json("bad")}) {
        auto authored=step("invalid");authored["params"]=value;
        CHECK_NOTHROW(f.validate({{"steps",json::array({authored})}}));
        CHECK_FALSE(f.validate({{"steps",json::array({authored})}}).valid);
    }
}

TEST_CASE("Plans pin declarations and reject stale versions and interfaces", "[plan_validator][contracts]") {
    Fixture f;
    auto action=step("locked");
    const auto contract=f.catalog.describe("R2R.Test.Action")->to_json();
    action["requires"]={{"version","1.0.0"},{"contract",contract}};
    REQUIRE(f.validate({{"steps",json::array({action})}}).valid);
    action["requires"]["version"]="2.0.0";
    REQUIRE(issue(f.validate({{"steps",json::array({action})}}),"primitive-version-mismatch"));
    action["requires"]["version"]="1.0.0";
    action["requires"]["contract"]["args"][0]["type"]="string";
    REQUIRE(issue(f.validate({{"steps",json::array({action})}}),"primitive-contract-mismatch"));
    REQUIRE_THROWS(validate_primitive_lock(*f.catalog.describe("R2R.Test.Action"),action["requires"]));
}

TEST_CASE("Port semantics require explicit compatible producer guarantees", "[plan_validator][contracts]") {
    Fixture f;
    auto declaration=f.catalog.describe("R2R.Test.Action")->to_json();
    declaration["outputs"]=json::array({{{"name","packet"},{"type","r2r_msgs/msg/Bytes"},
        {"semantic",{{"unit","m"},{"frame","map"},{"max_age_ms",50},{"rate_hz",60}}}}});
    declaration["inputs"]=json::array({{{"name","packet"},{"type","r2r_msgs/msg/Bytes"},{"required",false},
        {"semantic",{{"unit","m"},{"frame","map"},{"max_age_ms",100},{"rate_hz",30}}}}});
    SECTION("same unit frame and sufficient timing guarantees") {}
    SECTION("unit mismatch") {declaration["inputs"][0]["semantic"]["unit"]="cm";}
    SECTION("missing frame") {declaration["outputs"][0]["semantic"].erase("frame");}
    f.catalog.set_python_resolver([declaration](const std::string&,const std::string&,std::string*){return std::optional<json>(declaration);});
    f.catalog.build(f.dir.string());
    auto producer=step("producer"),consumer=step("consumer");
    producer["outputs"]={{"packet","data"}};consumer["inputs"]={{"packet","data"}};
    const auto result=f.validate({{"steps",json::array({producer,consumer})}});
    if(!declaration["outputs"][0]["semantic"].contains("frame"))REQUIRE(issue(result,"port-semantic-missing"));
    else if(declaration["inputs"][0]["semantic"]["unit"]=="cm")REQUIRE(issue(result,"port-semantic-mismatch"));
    else REQUIRE(result.valid);
}

TEST_CASE("Retry contracts check both authored retry forms", "[plan][contracts]") {
    Fixture f;
    auto declaration = f.catalog.describe("R2R.Test.Action")->to_json();
    declaration["execution"] = {{"retry", "never"}};
    f.catalog.load_offline_contracts(json::array({declaration}));
    auto action = step("retry");
    REQUIRE(f.validate({{"steps", json::array({action})}}).valid);
    for (const auto& retry : {json(1), json{{"count", 2}, {"interval_ms", 100}}}) {
        action["retry"] = retry;
        REQUIRE(issue(f.validate({{"steps", json::array({action})}}), "unsafe-retry"));
    }
    declaration["execution"] = {{"retry", "safe"}, {"idempotent", true}};
    f.catalog.load_offline_contracts(json::array({declaration}));
    REQUIRE(f.validate({{"steps", json::array({action})}}).valid);
}

TEST_CASE("Catalog and plans select coinstalled releases", "[plan_validator][versions]") {
    Fixture f;
    auto first=f.catalog.describe("R2R.Test.Action")->to_json();
    auto second=first;
    second["version"]="2.0.0";
    second["args"]=json::array({{{"name","text"},{"type","string"},{"required",true}}});
    f.catalog.load_offline_contracts(json::array({first,second}));
    REQUIRE(f.catalog.describe("R2R.Test.Action@1.0.0")->version=="1.0.0");
    REQUIRE(f.catalog.describe("R2R.Test.Action@2.0.0")->version=="2.0.0");
    REQUIRE_FALSE(f.catalog.describe("R2R.Test.Action@3.0.0"));
    auto pinned=step("v2");pinned["params"]={{"text","hello"}};pinned["requires"]={{"version","2.0.0"}};
    REQUIRE(f.validate({{"steps",json::array({step("v1"),pinned})}}).valid);
    pinned["action"]="R2R.Test.Action@2.0.0";
    REQUIRE(f.validate({{"steps",json::array({pinned})}}).valid);
    pinned["requires"]["version"]="1.0.0";
    REQUIRE(issue(f.validate({{"steps",json::array({pinned})}}),"primitive-version-mismatch"));
    REQUIRE_THROWS(f.catalog.load_offline_contracts(json::array({first,first})));
}

TEST_CASE("Race and reauction reject repeated business activations", "[plan][admission]") {
    Fixture f;
    for (const auto* feature : {"race", "re_auction"}) {
        auto candidate = step("candidate");
        candidate[feature] = true;
        auto plan = json{{"steps", json::array({candidate})}};
        REQUIRE(f.validate(plan).valid);
        for (const auto* repeated : {"loop", "retry"}) {
            plan["steps"][0] = candidate;
            plan["steps"][0][repeated] = 2;
            const auto result = f.validate(plan);
            REQUIRE_FALSE(result.valid);
            REQUIRE(issue(result, "single-admission-required"));
        }
        plan["steps"][0] = candidate;
        plan["steps"][0]["background"] = true;
        REQUIRE(issue(f.validate(plan), "single-admission-required"));
        plan["steps"][0] = candidate;
        plan["steps"][0][feature] = "true";
        REQUIRE(issue(f.validate(plan), "bad-field-type"));
    }
}

TEST_CASE("Authoring rejects unknown fields at the original source path", "[plan][authoring]") {
    Fixture f;
    json plan = {{"graph_version", 2}, {"steps", json::array({step("first"), step("second")})}};
    SECTION("dependency typo") {
        plan["steps"][1]["depend_on"] = "first";
        const auto result = f.validate(plan);
        REQUIRE_FALSE(result.valid);
        REQUIRE(result.to_json()["issues"][0]["path"] == "/steps/1/depend_on");
        REQUIRE(result.to_json()["issues"][0]["hint"] == "Use depends_on.");
    }
    SECTION("top-level invented mode") {
        plan["execution_mode"] = "sequential";
        REQUIRE(issue(f.validate(plan), "unknown-field"));
    }
    SECTION("obsolete signals spelling") {
        plan["steps"][1]["signals"] = {{"start", "first"}};
        REQUIRE(issue(f.validate(plan), "unknown-field"));
    }
    SECTION("unknown role") {
        plan["steps"][0]["role"] = "n0de";
        REQUIRE(issue(f.validate(plan), "unknown-role"));
        REQUIRE_FALSE(f.validate(plan).valid);
    }
    SECTION("arbiter requires an explicit name") {
        for (const auto value : {true, false}) {
            plan["steps"][0]["arbiter"] = value;
            const auto result = f.validate(plan);
            REQUIRE_FALSE(result.valid);
            REQUIRE(issue(result, "bad-field-type"));
            REQUIRE(result.to_json()["issues"][0]["path"] == "/steps/0/arbiter");
        }
    }
    SECTION("negative execution deadline") {
        plan["steps"][0]["timeout_ms"] = -1;
        REQUIRE(issue(f.validate(plan), "invalid-field-value"));
    }
}

TEST_CASE("Authoring validates result paths and endpoint types before execution", "[plan][authoring]") {
    Fixture f;
    json plan = {{"graph_version", 2}, {"steps", json::array({step("first"), step("second")})}};
    SECTION("compatible integer result") {
        plan["steps"][1]["params"]["count"] = "${steps.first.result.count}";
        REQUIRE(f.validate(plan).valid);
    }
    SECTION("missing result channel") {
        plan["steps"][1]["params"]["count"] = "${steps.first.result.typo}";
        const auto result = f.validate(plan);
        REQUIRE(issue(result, "unknown-result-channel"));
        REQUIRE(result.to_json()["issues"][0]["path"] == "/steps/1/params/count");
    }
    SECTION("integer result used as a string") {
        plan["steps"][1]["params"]["mode"] = {{"from", "steps.first.result.count"}};
        const auto result = f.validate(plan);
        REQUIRE(issue(result, "binding-type-mismatch"));
        REQUIRE(result.to_json()["issues"][0]["expected_type"] == "string");
        REQUIRE(result.to_json()["issues"][0]["actual_type"] == "integer");
    }
    SECTION("runtime inputs are recorded explicitly") {
        plan["steps"][1]["params"]["count"] = "${input.count}";
        const auto result = f.validate(plan);
        REQUIRE(result.valid);
        REQUIRE(result.coverage["contracts_complete"] == true);
        REQUIRE(result.coverage["dynamic_bindings"] == json::array({"/steps/1/params/count"}));
    }
}

TEST_CASE("Strict authoring and review keep the plan and contract identity", "[plan][authoring]") {
    Fixture f;
    json plan = {{"graph_version", 2}, {"steps", json::array({step("first")})}};
    auto initial = validate_plan(plan, f.catalog, true, true);
    REQUIRE(initial.valid);
    REQUIRE(initial.review["steps"][0]["primitive_reference"] == "R2R.Test.Action@1.0.0");
    REQUIRE(initial.review["execution_steps"].is_array());
    const auto locked = reviewed_execution_plan(plan, initial.review);
    REQUIRE(locked["steps"][0]["requires"]["version"] == "1.0.0");
    REQUIRE(locked["steps"][0]["requires"]["contract"]["id"] == "R2R.Test.Action");
    REQUIRE(validate_plan(locked, f.catalog, true).valid);
    REQUIRE(validate_plan(plan, f.catalog, true, true).review["plan_digest"] == initial.review["plan_digest"]);
    SECTION("parameter edits change the reviewed content") {
        plan["steps"][0]["params"]["count"] = 2;
        const auto edited = validate_plan(plan, f.catalog, true, true);
        REQUIRE(edited.valid);
        REQUIRE(edited.review["plan_digest"] != initial.review["plan_digest"]);
        REQUIRE(edited.review["contracts_digest"] == initial.review["contracts_digest"]);
    }
    SECTION("new plans declare graph semantics") {
        plan.erase("graph_version");
        REQUIRE(issue(validate_plan(plan, f.catalog, true), "missing-graph-version"));
    }
    SECTION("unknown primitive arguments are errors in strict mode") {
        plan["steps"][0]["params"]["coutn"] = 2;
        REQUIRE_FALSE(validate_plan(plan, f.catalog, true).valid);
        REQUIRE(f.validate(plan).valid);
    }
}

TEST_CASE("Whole-result requests check the declared object shape", "[plan][authoring]") {
    Fixture f;
    auto worker = step("worker");
    worker["params"]["count"] = "${request.count}";
    json service = {{"request_schema", {{"type", "object"}, {"required", {"count"}}, {"additionalProperties", false},
                          {"properties", {{"count", {{"type", "integer"}}}}}}},
                    {"steps", json::array({worker})}, {"result", {{"count", "${steps.worker.result.count}"}}},
                    {"result_channels", json::array({{{"name", "count"}, {"type", "int"}}})}};
    json plan = {{"graph_version", 2}, {"services", {{"consumer", service}}},
                 {"steps", json::array({step("first"), {{"step_id", "second"}, {"service", "consumer"}, {"request", "${steps.first.result}"}}})}};
    SECTION("matching public shape") {
        REQUIRE(f.validate(plan).valid);
    }
    SECTION("required request field absent from result") {
        plan["services"]["consumer"]["request_schema"]["required"] = {"text"};
        plan["services"]["consumer"]["request_schema"]["properties"]["text"] = {{"type", "string"}};
        REQUIRE(issue(f.validate(plan), "binding-shape-mismatch"));
    }
    SECTION("nested type conflict") {
        plan["services"]["consumer"]["request_schema"]["properties"]["count"]["type"] = "string";
        REQUIRE(issue(f.validate(plan), "binding-type-mismatch"));
    }
}


namespace {
// Default releases use v1 and different args so an unpinned lookup cannot pass as v2.
struct ArbitrationFixture : Fixture {
    ArbitrationFixture() {
        for (const auto* name : {"Pure", "Resident"}) {
            for (const auto* suffix : {"", "@2.0.0"})
                std::ofstream(dir / (std::string("R2R_Test_") + name + suffix + ".py")) << "# resolver fixture\n";
        }
        catalog.set_python_resolver([](const std::string& reference, const std::string&, std::string*)
                -> std::optional<json> {
            const auto id = primitive_base_id(reference);
            const bool selected = reference.find("@2.0.0") != std::string::npos;
            const bool arbitration = id != "R2R.Test.Action";
            const bool service = id == "R2R.Test.Resident";
            return json{{"id", id}, {"lang", "python"}, {"version", selected ? "2.0.0" : "1.0.0"},
                {"author", "tests"}, {"summary", selected ? "locked release" : "default release"},
                {"supports_arbitration", arbitration}, {"arbitration_protocol", selected ? "r2r.arbitration.v2" : "r2r.arbitration.v1"},
                {"supports_service", service}, {"operation_protocol", service ? "r2r.operation.v1" : ""},
                {"args", arbitration ? json::array({{{"name", selected ? "policy" : "legacy"}, {"type", "string"}}})
                                     : json::array({{{"name", "count"}, {"type", "int"}, {"required", true}}})},
                {"inputs", json::array()}, {"outputs", json::array()}, {"waits", json::array()}, {"emits", json::array()}};
        });
        catalog.build(dir.string());
    }
    json lock(const std::string& id) {
        const auto spec = catalog.describe(id + "@2.0.0");
        REQUIRE(spec);
        REQUIRE(spec->spec_declared);
        return {{"version", "2.0.0"}, {"contract", spec->to_json()}};
    }
    json plan(const std::string& id, const std::string& placement) {
        json result = {{"graph_version", 2},
            {"event_sources", {{"speech", {{"kind", "event"}, {"binding", "asr.final"}}}}},
            {"steps", json::array({{{"step_id", "drink"}, {"on_intent", {"drink"}}, {"steps", json::array({step("work")})}}})}};
        const json owner = {{"primitive", id}, {"requires", lock(id)}, {"params", {{"policy", "conservative"}}}};
        if (placement == "named") {
            result["arbitrators"] = {{"rules", owner}};
            result["steps"][0]["arbiter"] = "rules";
        } else if (placement == "local") {
            result["steps"] = json::array({{{"step_id", "phase"}, {"arbitration", owner}, {"steps", result["steps"]}}});
        } else if (placement == "service") {
            result["services"] = {{"brain", owner}};
            result["arbitration"] = {{"service", "brain"}};
        } else {
            result["arbitration"] = owner;
        }
        return result;
    }
    static json& owner_binding(json& plan, const std::string& placement) {
        if (placement == "named") return plan["arbitrators"]["rules"];
        if (placement == "local") return plan["steps"][0]["arbitration"];
        if (placement == "service") return plan["services"]["brain"];
        return plan["arbitration"];
    }
};
}

TEST_CASE("Strict validation accepts the locked v2 arbitration release in every scope",
          "[plan_validator][arbitration][contracts][versions]") {
    ArbitrationFixture f;
    for (const auto* id : {"R2R.Test.Pure", "R2R.Test.Resident"}) {
        for (const auto* placement : {"top", "named", "local", "service"}) {
            DYNAMIC_SECTION(id << " via " << placement) {
                const auto fallback = f.catalog.describe(id);
                REQUIRE(fallback);
                REQUIRE(fallback->version == "1.0.0");
                REQUIRE(fallback->arbitration_protocol == "r2r.arbitration.v1");
                const auto plan = f.plan(id, placement);
                const auto result = validate_plan(plan, f.catalog, true);
                INFO(result.to_json().dump(2));
                REQUIRE(result.valid);
                REQUIRE_FALSE(issue(result, "unknown-arg"));

                const auto bp = arbitration_blueprint(plan, [&](const std::string& reference) {
                    const auto spec = f.catalog.describe(reference);
                    return spec ? spec->to_json() : json();
                });
                REQUIRE(bp["owners"].size() == 1);
                const auto& owner = bp["owners"][0];
                CHECK(owner["requires"] == f.lock(id));
                CHECK(owner["params"]["channel"] == "task_services");
                CHECK(owner["params"]["__arbitration_only"] == (std::string(id) == "R2R.Test.Pure"));
                CHECK(owner["params"]["__arbitration_protocol"] == "r2r.arbitration.v2");
                if (std::string(placement) == "top" || std::string(placement) == "service")
                    CHECK(bp["scopes"]["task"]["arbitration"]["event_sources"] == json::array({"speech"}));
            }
        }
    }
}

TEST_CASE("Strict arbitration validation checks the full resident owner lock",
          "[plan_validator][arbitration][contracts][versions]") {
    ArbitrationFixture f;
    for (const auto* id : {"R2R.Test.Pure", "R2R.Test.Resident"}) {
        for (const auto* placement : {"top", "named", "local", "service"}) {
            DYNAMIC_SECTION(id << " via " << placement) {
                auto plan = f.plan(id, placement);
                REQUIRE(validate_plan(plan, f.catalog, true).valid);
                auto& binding = ArbitrationFixture::owner_binding(plan, placement);
                std::string expected;
                SECTION("contract argument changed at the same version") {
                    binding["requires"]["contract"]["args"][0]["type"] = "int";
                    expected = "primitive-contract-mismatch";
                }
                SECTION("capability changed at the same version") {
                    binding["requires"]["contract"]["supports_arbitration"] = false;
                    expected = "primitive-contract-mismatch";
                }
                SECTION("explicit primitive version conflicts with the lock") {
                    binding["primitive"] = std::string(id) + "@2.0.0";
                    binding["requires"]["version"] = "1.0.0";
                    expected = "primitive-version-mismatch";
                }
                SECTION("uninstalled locked version never falls back to the default") {
                    binding["requires"]["version"] = "9.0.0";
                }
                const auto result = validate_plan(plan, f.catalog, true);
                INFO(result.to_json().dump(2));
                REQUIRE_FALSE(result.valid);
                if (!expected.empty()) REQUIRE(issue(result, expected));
            }
        }
    }
}

TEST_CASE("Strict arbitration channel exemption preserves authored parameter checks",
          "[plan_validator][arbitration][params]") {
    ArbitrationFixture f;
    auto plan = f.plan("R2R.Test.Pure", "top");
    REQUIRE(validate_plan(plan, f.catalog, true).valid);
    SECTION("misspelled ordinary owner argument remains an error") {
        plan["arbitration"]["params"] = {{"polciy", "conservative"}};
        const auto result = validate_plan(plan, f.catalog, true);
        INFO(result.to_json().dump(2));
        REQUIRE_FALSE(result.valid);
        REQUIRE(issue(result, "unknown-arg"));
        bool located = false;
        for (const auto& error : result.issues)
            if (error.code == "unknown-arg" && error.field == "params.polciy") located = true;
        REQUIRE(located);
    }
    SECTION("user cannot supply even the framework channel value") {
        for (const auto* channel : {"task_services", "custom"}) {
            plan["arbitration"]["params"]["channel"] = channel;
            const auto result = validate_plan(plan, f.catalog, true);
            REQUIRE_FALSE(result.valid);
            REQUIRE(issue(result, "invalid-task-operations"));
        }
    }
    SECTION("service declaration cannot supply a user channel") {
        plan = f.plan("R2R.Test.Pure", "service");
        plan["services"]["brain"]["params"]["channel"] = "custom";
        REQUIRE_FALSE(validate_plan(plan, f.catalog, true).valid);
    }
    SECTION("finite invocation of an arbitration capable primitive still rejects channel") {
        plan = {{"graph_version", 2}, {"steps", json::array({{{"step_id", "finite"}, {"action", "R2R.Test.Pure"},
            {"requires", f.lock("R2R.Test.Pure")}, {"params", {{"policy", "conservative"}, {"channel", "task_services"}}}}})}};
        const auto result = validate_plan(plan, f.catalog, true);
        REQUIRE_FALSE(result.valid);
        REQUIRE(issue(result, "unknown-arg"));
        bool located = false;
        for (const auto& error : result.issues)
            if (error.code == "unknown-arg" && error.field == "params.channel") located = true;
        REQUIRE(located);
    }
}

TEST_CASE("Arbitration service references inherit one complete service lock",
          "[plan_validator][arbitration][contracts]") {
    ArbitrationFixture f;
    auto plan = f.plan("R2R.Test.Resident", "service");
    REQUIRE(validate_plan(plan, f.catalog, true).valid);
    // Even an identical duplicate lock belongs on services.brain, never the reference.
    plan["arbitration"]["requires"] = plan["services"]["brain"]["requires"];
    const auto result = validate_plan(plan, f.catalog, true);
    REQUIRE_FALSE(result.valid);
    REQUIRE(issue(result, "invalid-task-operations"));
    REQUIRE(result.issues[0].message.find("arbitration.service inherits requires from its service") != std::string::npos);
}

TEST_CASE("Task model restrictions are validated and visible in review", "[plan][robot]") {
    Fixture f;
    f.compatible = json::array({{{"vendor", "Unitree"}, {"product", "G1"}}});
    auto p = json{{"steps", json::array({step("model")})}};
    SECTION("unrestricted task preserves primitive constraint") {
        auto result = validate_plan(p, f.catalog, false, true);
        REQUIRE(result.valid);
        REQUIRE(result.review["steps"][0]["model_binding"]["effective_robot"] == json::array({{{"vendor", "Unitree"}, {"product", "G1"}}}));
    }
    SECTION("vendor requirement intersects with concrete primitive") {
        p["steps"][0]["requirements"] = {{"robot", "Unitree"}};
        auto result = validate_plan(p, f.catalog, false, true); REQUIRE(result.valid);
        REQUIRE(result.review["steps"][0]["model_binding"]["effective_robot"][0]["product"] == "G1");
    }
    SECTION("task cannot override primitive model") {
        p["steps"][0]["requirements"] = {{"robot", "Unitree/Go2"}};
        REQUIRE(issue(f.validate(p), "robot-model-conflict"));
    }
    SECTION("malformed task model is an error") {
        p["steps"][0]["requirements"] = {{"robot", json::array({{{"product", "G1"}}})}};
        REQUIRE(issue(f.validate(p), "invalid-robot-model"));
    }
}

TEST_CASE("Service owner model constraints are validated and exposed to reviewers", "[plan][robot]") {
    PrimitiveCatalog catalog;
    const auto declaration = json{{"id", "R2R.Test.ModelService"}, {"version", "1.0.0"}, {"author", "tests"},
        {"lang", "python"}, {"summary", "model-bound service"}, {"args", json::array()},
        {"inputs", json::array()}, {"outputs", json::array()}, {"waits", json::array()}, {"emits", json::array()},
        {"compatible", "Unitree/G1"}, {"supports_service", true}, {"operation_protocol", "r2r.operation.v1"},
        {"request_schema", {{"type", "object"}}}};
    catalog.load_offline_contracts(json::array({declaration}));
    auto plan = json{{"graph_version", 2}, {"services", {{"drive", {{"primitive", "R2R.Test.ModelService"},
        {"requirements", {{"robot", "Unitree"}, {"uuid", "robot-one"}}}}}}},
        {"steps", json::array({{{"step_id", "call"}, {"service", "drive"}, {"request", json::object()}}})}};
    SECTION("review includes service-owned placement") {
        const auto result = validate_plan(plan, catalog, true, true);
        REQUIRE(result.valid);
        const auto& binding = result.review["steps"][0]["model_binding"];
        REQUIRE(binding["task_robot"] == json::array({{{"vendor", "Unitree"}}}));
        REQUIRE(binding["effective_robot"][0]["product"] == "G1");
        REQUIRE(binding["target"]["uuid"] == "robot-one");
    }
    SECTION("incompatible service-owned placement fails validation") {
        plan["services"]["drive"]["requirements"]["robot"] = "Unitree/Go2";
        REQUIRE(issue(validate_plan(plan, catalog, true, true), "robot-model-conflict"));
    }
}
