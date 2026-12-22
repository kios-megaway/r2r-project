#include "catch.hpp"
#include <limits>
#include <r2r/collab/conversation.hpp>
using namespace r2r::collab;
using Json=nlohmann::json;
namespace {
Json event(const std::string& id="e1",int sequence=1) {return {{"event_id",id},{"sequence",sequence},{"source","speech"},{"data",{{"text","来点喝的"}}}};}
Json contract() {
    auto slots=Json::parse(R"({"type":"object","properties":{"beverage":{"type":"string","enum":["water","coffee"]}},"required":["beverage"],"additionalProperties":false})");
    return {{"scope_path","/task"},{"contract_sha256","digest"},{"intents",{{"drink",{{"slots_schema",slots}}}}}};
}
Json context(Conversation& c,const Json& e=event(),const std::string& id="d1") {return c.freeze({{"scope_instance_id","task"},{"state_version",1}},contract(),e,id);}
}
TEST_CASE("Conversation freezes context and admits clarification without a scheduling action", "[conversation]") {
    Conversation c("runtime","session");auto e=event();c.input(e);auto ctx=context(c);
    auto draft=r2r::arbitration::clarify("drink",Json::object(),"喝水还是咖啡？",{"beverage"},{"e1"});
    auto wire=r2r::arbitration::response(draft,ctx);
    CHECK(wire["base"]["input_revision"]==1);
    auto prepared=c.prepare(wire,ctx["base"],contract(),e);CHECK(c.commit(prepared,e));CHECK_FALSE(c.commit(prepared,e));
    CHECK(c.snapshot()["pending"]["missing_fields"]==Json::array({"beverage"}));
    CHECK(c.snapshot()["outputs"][0]["status"]=="PENDING");
    CHECK(c.snapshot()["unresolved_inputs"]==0);
    CHECK(c.snapshot()["turns"].size()==2);
    SECTION("unknown physical outcomes remain uncertain") {
        c.receipt("d1_output","UNKNOWN");
        CHECK_THROWS(c.receipt("d1_output","COMPLETED"));
        auto reset=c.reset("reset1",1);CHECK(reset["accepted"]==true);
        CHECK(c.snapshot()["pending"].is_null());
        CHECK(c.snapshot()["outputs"][0]["status"]=="UNKNOWN");
        CHECK(c.reset("reset1",1)["duplicate"]==true);
        CHECK_THROWS(c.reset("reset1",2));
        CHECK(c.reset("reset2",1)["accepted"]==false);
    }
    SECTION("followup consumes new evidence and retains clarification") {
        auto next=event("e2",2);next["data"]["text"]="咖啡";c.input(next);
        auto second=context(c,next,"d2");
        CHECK(second["conversation"]["pending"]["intent"]=="drink");
        CHECK(second["base"]["input_revision"]==2);
        CHECK(second["input_events"].size()==1);
        auto answer=r2r::arbitration::response(r2r::arbitration::intent("drink",{{"beverage","coffee"}}),second);
        auto accepted=c.prepare(answer,second["base"],contract(),next);c.commit(accepted,next);
        CHECK(c.snapshot()["pending"].is_null());
    }
}
TEST_CASE("Conversation rejects forged bases, evidence and incomplete interaction forms", "[conversation]") {
    Conversation c("runtime","session");auto e=event();c.input(e);auto ctx=context(c);
    auto draft=r2r::arbitration::clarify("drink",Json::object(),"选择饮品",{"beverage"},{"e1"});
    auto wire=r2r::arbitration::response(draft,ctx);
    SECTION("forged version") {wire["base"]["state_version"]=9;CHECK_THROWS(c.prepare(wire,ctx["base"],contract(),e));}
    SECTION("unknown evidence") {wire["interaction"]["evidence_ids"]={"invented"};CHECK_THROWS(c.prepare(wire,ctx["base"],contract(),e));}
    SECTION("unknown Intent") {wire["draft"]["intent"]="move";CHECK_THROWS(c.prepare(wire,ctx["base"],contract(),e));}
    SECTION("invalid partial") {wire["draft"]["partial_slots"]={{"beverage","poison"}};CHECK_THROWS(c.prepare(wire,ctx["base"],contract(),e));}
    SECTION("unknown slot") {wire["interaction"]["slot_targets"]={"speed"};CHECK_THROWS(c.prepare(wire,ctx["base"],contract(),e));}
    SECTION("scheduling and question cannot coexist") {draft["decision"]={{"kind","intent"},{"intent","drink"}};CHECK_THROWS(r2r::arbitration::response(draft,ctx));}
    SECTION("wait requires a question") {CHECK_THROWS(r2r::arbitration::response(r2r::arbitration::wait("clarification"),ctx));}
    SECTION("new inputs do not rewrite frozen metadata") {c.input(event("e2",2));CHECK(c.input_revision()==2);CHECK(ctx["base"]["input_revision"]==1);}
}
TEST_CASE("Conversation bounds unresolved inputs and exposes retention gaps", "[conversation]") {
    Conversation c("runtime","session");
    for(int i=0;i<64;++i)c.input(event("e"+std::to_string(i),i));
    CHECK_FALSE(c.capacity());
    auto ctx=context(c);CHECK(ctx["input_events"].size()==64);
    c.reset("reset",64);CHECK(c.capacity());
    for(int i=0;i<300;++i) {
        auto e=event("x"+std::to_string(i),i);c.input(e);auto frozen=context(c,e,"d"+std::to_string(i));
        auto prepared=c.prepare(r2r::arbitration::response(r2r::arbitration::wait(),frozen),frozen["base"],contract(),e);c.commit(prepared,e);
    }
    auto page=c.events(0,256);CHECK(page["truncated"]==true);CHECK(page["events"].size()==256);
    CHECK_THROWS(c.events(0,257));
}

TEST_CASE("Clarification expiry uses a monotonic budget and never dispatches a draft", "[conversation]") {
    int64_t time=100;
    Conversation c("runtime","session",[&]{return time;});auto e=event();c.input(e);auto ctx=context(c);
    auto wire=r2r::arbitration::response(r2r::arbitration::clarify("drink",Json::object(),"what drink?",{"beverage"},{"e1"}),ctx);
    auto prepared=c.prepare(wire,ctx["base"],contract(),e);c.commit(prepared,e);
    CHECK(c.snapshot()["pending"]["remaining_ms"]==300000);
    time+=300001;c.tick();
    CHECK(c.snapshot()["pending"].is_null());
    CHECK(c.snapshot()["outputs"].size()==2);
    const auto outputs=c.snapshot()["outputs"];
    CHECK(std::any_of(outputs.begin(),outputs.end(),[](const Json& output) {
        return output.value("template",std::string())=="clarification_expired";
    }));
    CHECK(c.input_revision()==2);
}

TEST_CASE("Native drafts reject nonfinite data before JSON serialization", "[conversation]") {
    auto value=r2r::arbitration::intent("drink",{{"quantity",std::numeric_limits<double>::quiet_NaN()}});
    CHECK_THROWS(r2r::arbitration::validate_draft(value));
}

TEST_CASE("Retained unresolved and clarification evidence survives ledger rotation", "[conversation]") {
    Conversation c("runtime","session");auto original=event();c.input(original);
    SECTION("unresolved input") {}
    SECTION("pending clarification") {
        auto frozen=context(c);
        auto wire=r2r::arbitration::response(r2r::arbitration::clarify("drink",Json::object(),"what drink?",{"beverage"},{"e1"}),frozen);
        c.commit(c.prepare(wire,frozen["base"],contract(),original),original);
    }
    for(int i=0;i<150;++i) {
        auto next=event("other"+std::to_string(i),i+2);c.input(next);auto frozen=context(c,next,"d"+std::to_string(i+2));
        auto wire=r2r::arbitration::response(Json{{"decision",{{"kind","unhandled"}}}},frozen);
        c.commit(c.prepare(wire,frozen["base"],contract(),next),next);
    }
    CHECK(c.events(0,256)["truncated"]==true);
    auto next=event("answer",200);c.input(next);auto frozen=context(c,next,"d200");
    auto wire=r2r::arbitration::response(r2r::arbitration::clarify("drink",Json::object(),"what drink?",{"beverage"},{"e1"}),frozen);
    CHECK_NOTHROW(c.prepare(wire,frozen["base"],contract(),next));
}

TEST_CASE("Legacy decisions settle their input in a mixed-protocol conversation", "[conversation]") {
    Conversation c("runtime","session");auto original=event();auto other=event("e2",2);
    c.input(original);c.input(other);c.consume_legacy(original);
    CHECK(c.snapshot()["unresolved_inputs"]==1);
    auto revision=c.snapshot()["conversation_revision"];
    c.consume_legacy(original);
    CHECK(c.snapshot()["conversation_revision"]==revision);
    c.consume_legacy(other);
    CHECK(c.snapshot()["unresolved_inputs"]==0);
}

TEST_CASE("Public text is provisional until the matching interaction is admitted", "[conversation]") {
    Conversation c("runtime","session");auto e=event();c.input(e);auto ctx=context(c);
    c.stream("d1",1,"水还是");c.stream("d1",2,"咖啡？");
    CHECK_THROWS(c.stream("d1",4,"bad sequence"));
    auto draft=r2r::arbitration::clarify("drink",Json::object(),"水还是咖啡？",{"beverage"},{"e1"});
    auto accepted=c.prepare(r2r::arbitration::response(draft,ctx),ctx["base"],contract(),e);
    c.commit(accepted,e);bool committed=false;
    auto records=c.events(0,100);for(const auto& record:records["events"])if(record["kind"]=="text.commit")committed=true;
    CHECK(committed);CHECK(c.awaiting_input());
    c.stream("d2",1,"下一个问题");c.input(event("e2",2));bool revoked=false;
    records=c.events(0,100);for(const auto& record:records["events"])if(record["kind"]=="text.revoke")revoked=true;
    CHECK(revoked);
}

TEST_CASE("Observation proposal is bounded and cannot announce an execution", "[conversation]") {
    Json draft={{"decision",{{"kind","observe"},{"observation","stock"}}}};
    CHECK_NOTHROW(r2r::arbitration::validate_draft(draft));
    draft["interaction"]={{"kind","inform"},{"template","completed"},{"evidence_ids",{"e1"}}};
    CHECK_THROWS(r2r::arbitration::validate_draft(draft));
}
