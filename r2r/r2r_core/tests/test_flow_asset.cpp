#include <catch.hpp>
#include "r2r/collab/flow_asset.hpp"
#include "r2r/collab/task_goal.hpp"
#include "r2r/collab/task_journal.hpp"
#include "r2r/collab/plan_validator.hpp"
#include "r2r/core/primitive_catalog.hpp"
#include <filesystem>
#include <fstream>
#include <limits>
#include <unistd.h>
using nlohmann::json;
using namespace r2r::collab;
namespace {
json fixture() { std::ifstream f(FLOW_GOLDEN_PATH); json j; f>>j;return j; }
std::string hex(const std::string& raw) {
    std::string out;for(unsigned char c:raw){out+="0123456789abcdef"[c>>4];out+="0123456789abcdef"[c&15];}return out;
}
void resign(json& plan) {
    auto& lock=plan["metadata"]["flow_lock"];auto payload=lock;payload.erase("revision");
    lock["revision"]=flow_digest(payload);plan["metadata"]["flow_ref"]["revision"]=lock["revision"];
}
}
TEST_CASE("Flow canonicalization agrees with Python golden vectors", "[flow]") {
    auto f=fixture();
    for(const auto& v:f["vectors"]) {
        REQUIRE(flow_canonical_bytes(v["value"]).size()*2==v["canonical_hex"].get<std::string>().size());
        REQUIRE(hex(flow_canonical_bytes(v["value"]))==v["canonical_hex"]);
        REQUIRE(flow_digest(v["value"])==v["sha256"]);
    }
    auto lookup=[&](const std::string&){return f["catalog"][0];};
    REQUIRE(verify_flow_plan(f["executable"],lookup)==f["executable"]["metadata"]["flow_ref"]);
}
TEST_CASE("Flow lock rejects tampering and live contract drift", "[flow]") {
    auto f=fixture();auto p=f["executable"];auto spec=f["catalog"][0];
    auto lookup=[&](const std::string&){return spec;};
    SECTION("submitted parameter") {p["steps"][0]["params"]["gain"]=.2;}
    SECTION("reference only") {p["metadata"].erase("flow_lock");}
    SECTION("wrong ref") {p["metadata"]["flow_ref"]["revision"]=std::string(64,'a');}
    SECTION("lock tampered") {p["metadata"]["flow_lock"]["plan"]["steps"][0]["params"]["speed"]=5;}
    SECTION("spec drift") {spec["args"][0]["default"]=2;}
    SECTION("unknown capability") {spec=nullptr;}
    SECTION("unfrozen default with rehashed lock") {
        p["metadata"]["flow_lock"]["plan"]["steps"][0]["params"].erase("speed");resign(p);
    }
    SECTION("bad schema") {p["metadata"]["flow_lock"]["canonicalization"]="unknown";resign(p);}
    SECTION("ref extra field") {p["metadata"]["flow_ref"]["approved"]=true;}
    REQUIRE_THROWS(verify_flow_plan(p,lookup));
}
TEST_CASE("Flow runtime overrides and unsupported control cannot bypass validation", "[flow]") {
    auto f=fixture();auto lookup=[&](const std::string&){return f["catalog"][0];};
    REQUIRE_THROWS(verify_flow_plan(f["executable"],lookup,{{"gain",.3}}));
    for(const auto* field:{"foreach","loop","role","task","race"}) {
        auto p=f["executable"];p["metadata"]["flow_lock"]["plan"]["steps"][0][field]=true;resign(p);
        REQUIRE_THROWS(verify_flow_plan(p,lookup));
    }
    auto p=f["executable"];p["metadata"]["context_id"]="different-run";
    REQUIRE_NOTHROW(verify_flow_plan(p,lookup));
    REQUIRE(verify_flow_plan({{"steps",json::array()}},{}).is_null());
}
TEST_CASE("Flow rejects unsafe payloads without interpreting their contents", "[flow]") {
    REQUIRE_THROWS(flow_digest(std::numeric_limits<double>::infinity()));
    REQUIRE_THROWS(flow_digest(uint64_t(9007199254740992ULL)));
    auto f=fixture();auto lookup=[&](const std::string&){return f["catalog"][0];};
    auto p=f["executable"];auto& body=p["metadata"]["flow_lock"]["plan"];
    body["steps"][0]["params"]["api_key"]="not-a-real-key";resign(p);
    REQUIRE_THROWS(verify_flow_plan(p,lookup));
    json deep=nullptr;for(int i=0;i<50;++i)deep=json::array({deep});
    REQUIRE_THROWS(flow_digest(deep));
    REQUIRE_THROWS(flow_digest(std::string(1024*1024,'x')));
}
TEST_CASE("Flow reference persists only on versioned events and survives journal reload", "[flow]") {
    auto f=fixture();TaskEvent event;event.session_id="flow_session";event.status="COMPILATION_COMPLETED";
    event.flow_ref=f["executable"]["metadata"]["flow_ref"];
    event.execution_binding={{"stage","scheduler_dispatch"},{"source_digest",nullptr}};
    REQUIRE(TaskEvent::from_json(event.to_json()).flow_ref==event.flow_ref);
    REQUIRE_FALSE(TaskEvent{}.to_json().contains("flow_ref"));
    char temp[]="/tmp/r2r-flow-journal-XXXXXX";auto path=std::filesystem::path(mkdtemp(temp));
    {
        TaskJournal journal;journal.set_log_dir(path);journal.append(event);
        REQUIRE(journal.get_session(event.session_id)->flow_ref==event.flow_ref);
        auto running=event;running.status="RUNNING";running.step_id="act";journal.append(running);
        REQUIRE(journal.get_session(event.session_id)->execution_bindings["act"]==event.execution_binding);
        auto state=journal.get_session(event.session_id)->to_json();
        REQUIRE(state["status"]=="RUNNING");
    }
    TaskJournal recovered;recovered.set_log_dir(path);
    REQUIRE(recovered.get_session(event.session_id)->flow_ref==event.flow_ref);
    REQUIRE(recovered.get_session(event.session_id)->execution_bindings["act"]==event.execution_binding);
    std::filesystem::remove_all(path);
}
TEST_CASE("daemon validator returns structured Flow lock errors", "[flow]") {
    auto p=fixture()["executable"];
    r2r::core::PrimitiveCatalog catalog;
    // No catalog means locked capabilities cannot be affirmed.
    auto result=validate_plan(p,catalog);
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.issues[0].code=="invalid-flow-lock");
    p["metadata"].erase("flow_lock");
    REQUIRE(validate_plan(p,catalog).issues[0].code=="invalid-flow-lock");
}

TEST_CASE("Operations Flow lowering matches SDK and is independently versioned", "[flow]") {
    auto path=std::filesystem::path(FLOW_GOLDEN_PATH).parent_path()/"flow-operations-v1.json";
    std::ifstream file(path);json f;file>>f;
    auto p=f["executable"];
    auto lookup=[&](const std::string& action)->json {
        for(const auto& spec:f["catalog"]) if(spec["id"]==action) return spec;
        return nullptr;
    };
    SECTION("shared lowering") {
        REQUIRE(expand_task_operations(f["lock"]["plan"])==f["expanded"]);
        REQUIRE(verify_flow_plan(p,lookup)==p["metadata"]["flow_ref"]);
        p["metadata"]["context_id"]="different-run";
        REQUIRE_NOTHROW(verify_flow_plan(p,lookup));
        REQUIRE_THROWS(verify_flow_plan(p,lookup,{{"override",true}}));
        return;
    }
    SECTION("changed sequence") {p["operations"]["steps"][1]="camera";}
    SECTION("changed criterion") {p["steps"][2]["params"]["milestone"]["criteria"][0]["description"]="changed";}
    SECTION("changed timeout") {p["operations"]["ready_timeout_ms"]=100;}
    SECTION("injected channel") {p["steps"][1]["params"]["channel"]="injected";}
    SECTION("unbound expansion with rehashed content") {p["metadata"]["flow_lock"]["expanded_digest"]=std::string(64,'0');resign(p);}
    SECTION("old compiler") {p["metadata"]["flow_lock"]["compiler_contract"]="r2r.flow-plan.v1";resign(p);}
    SECTION("unknown compiler") {p["metadata"]["flow_lock"]["compiler_contract"]="r2r.task-operations.v2";resign(p);}
    SECTION("builtin contract drift") {f["catalog"][3]["args"][2]["default"]=false;}
    SECTION("reserved generated step with rehashed content") {
        p["metadata"]["flow_lock"]["plan"]["steps"][0]["step_id"]="r2r_task_service";resign(p);
    }
    REQUIRE_THROWS(verify_flow_plan(p,lookup));
}
