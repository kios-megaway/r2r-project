#include "catch.hpp"
#include <r2r/collab/device_authority.hpp>
#include <r2r/collab/task_control.hpp>
#include <filesystem>
#include <unistd.h>
#include <sys/wait.h>
#include <future>
using namespace r2r::collab;
using Json=nlohmann::json;
namespace {
struct Ledger {
    std::string dir;
    Ledger() {char pattern[]="/tmp/r2r-devices-XXXXXX";dir=mkdtemp(pattern);}
    std::string path() {return dir+"/actions.sqlite3";}
    ~Ledger() {std::filesystem::remove_all(dir);}
};
Json stopped(const std::string& activation,const Json& grants) {
    return {{"schema_version","r2r.stop.v1"},{"activation_id",activation},{"stopped",true},{"grants",grants},
            {"evidence",{{"controller_state","STOPPED"}}}};
}
}
TEST_CASE("Device grants are atomic, exclusive across tasks and monotonic", "[devices]") {
    Ledger ledger;DeviceAuthority authority(ledger.path());
    const auto first=authority.acquire("one","move","Mock",Json::array({"base","arm"}));
    REQUIRE(first.size()==2);CHECK(first[0]["device"]=="arm");
    CHECK_THROWS(authority.acquire("two","move","Mock",Json::array({"arm","camera"})));
    CHECK(authority.held().size()==1);
    const auto camera=authority.acquire("two","scan","Mock",Json::array({"camera"}));
    CHECK(camera[0]["fence"]>first[0]["fence"]);
    CHECK(authority.settle("one/move",first,{{"stop_receipt",stopped("one/move",first)}}));
    const auto next=authority.acquire("three","move","Mock",Json::array({"arm"}));
    CHECK(next[0]["fence"]>camera[0]["fence"]);
    CHECK_THROWS(authority.acquire("one","move","Mock",Json::array({"base"})));
}
TEST_CASE("Unknown device outcomes retain ownership and exact receipts are required", "[devices]") {
    Ledger ledger;DeviceAuthority authority(ledger.path());
    const auto grants=authority.acquire("one","move","Mock",Json::array({"arm"}));
    CHECK_THROWS(authority.reconcile("one/move",stopped("one/move",grants)));
    CHECK_FALSE(authority.settle("one/move",grants,Json::object()));
    CHECK(authority.action("one/move")["state"]=="UNKNOWN");
    auto wrong=stopped("old/move",grants);CHECK_THROWS(authority.reconcile("one/move",wrong));
    wrong=stopped("one/move",grants);wrong["grants"][0]["fence"]=999;CHECK_THROWS(authority.reconcile("one/move",wrong));
    CHECK_THROWS(authority.acquire("two","move","Mock",Json::array({"arm"})));
    const auto receipt=stopped("one/move",grants);
    CHECK(authority.reconcile("one/move",receipt)["state"]=="RELEASED");
    CHECK(authority.held().empty());
    CHECK(authority.reconcile("one/move",receipt)["state"]=="RELEASED");
    wrong=receipt;wrong["evidence"]["controller_state"]="other";CHECK_THROWS(authority.reconcile("one/move",wrong));
}
TEST_CASE("Restart preserves unknown grants, increments generation and never replays", "[devices]") {
    Ledger ledger;Json grants;
    {
        DeviceAuthority authority(ledger.path());
        grants=authority.acquire("one","move","Mock",Json::array({"arm"}));
        CHECK_THROWS(DeviceAuthority(ledger.path()));
    }
    DeviceAuthority authority(ledger.path());
    CHECK(authority.action("one/move")["state"]=="UNKNOWN");
    CHECK(authority.action("one/move")["in_flight"]==false);
    CHECK_THROWS(authority.acquire("two","move","Mock",Json::array({"arm"})));
    authority.reconcile("one/move",stopped("one/move",grants));
    const auto next=authority.acquire("two","move","Mock",Json::array({"arm"}));
    CHECK(next[0]["generation"]>grants[0]["generation"]);
    CHECK(next[0]["fence"]>grants[0]["fence"]);
    CHECK(next[0]["authority_id"]==grants[0]["authority_id"]);
}
TEST_CASE("An abrupt authority crash keeps committed occupancy", "[devices]") {
    Ledger ledger;const auto child=fork();REQUIRE(child>=0);
    if(child==0) {
        try {DeviceAuthority authority(ledger.path());authority.acquire("crash","move","Mock",Json::array({"arm"}));_exit(0);}
        catch(...) {_exit(1);}
    }
    int status=0;waitpid(child,&status,0);REQUIRE(WIFEXITED(status));REQUIRE(WEXITSTATUS(status)==0);
    DeviceAuthority authority(ledger.path());
    CHECK(authority.held().size()==1);CHECK(authority.action("crash/move")["state"]=="UNKNOWN");
}
TEST_CASE("Killed executors retain ownership; a never-submitted invocation can release", "[devices]") {
    Ledger ledger;DeviceAuthority authority(ledger.path());
    auto grants=authority.acquire("one","move","Mock",Json::array({"arm"}));
    CHECK_FALSE(authority.settle("one/move",grants,{{"stop_receipt",stopped("one/move",grants)}},true));
    CHECK(authority.held().size()==1);
    grants=authority.acquire("two","move","Mock",Json::array({"base"}));
    CHECK(authority.settle("two/move",grants,{},false,true));
    CHECK(authority.held().size()==1);
}
TEST_CASE("Concurrent tasks cannot acquire the same device", "[devices]") {
    Ledger ledger;DeviceAuthority authority(ledger.path());
    auto acquire=[&](const std::string& sid) {
        try {authority.acquire(sid,"move","Mock",Json::array({"arm"}));return true;}
        catch(const std::exception&) {return false;}
    };
    auto a=std::async(std::launch::async,[&]{return acquire("one");});
    auto b=std::async(std::launch::async,[&]{return acquire("two");});
    CHECK(static_cast<int>(a.get())+static_cast<int>(b.get())==1);
}
TEST_CASE("Task cancellation retains device ownership until the executor stops", "[devices]") {
    Ledger ledger;DeviceAuthority authority(ledger.path());
    const auto grants=authority.acquire("one","move","Mock",Json::array({"arm"}));
    authority.abandon_session("one");
    CHECK(authority.action("one/move")["state"]=="UNKNOWN");
    CHECK_THROWS(authority.reconcile("one/move",stopped("one/move",grants)));
    CHECK(authority.settle("one/move",grants,{{"stop_receipt",stopped("one/move",grants)}}));
    CHECK(authority.held().empty());
}
TEST_CASE("A returned service waiter does not attest the resident handler returned", "[devices]") {
    Ledger ledger;DeviceAuthority authority(ledger.path());
    const auto grants=authority.acquire("one","request","Mock",Json::array({"arm"}));
    CHECK_FALSE(authority.settle("one/request",grants,{},false,false,false));
    CHECK(authority.action("one/request")["in_flight"]==true);
    CHECK_THROWS(authority.reconcile("one/request",stopped("one/request",grants)));
}

TEST_CASE("A late service return without stop evidence permits reconciliation without restart", "[devices]") {
    Ledger ledger;DeviceAuthority authority(ledger.path());
    const auto grants=authority.acquire("s","move","R2R.Control.ServiceCall",Json::array({"arm"}));
    int terminals=0;
    TaskControl control([](auto&,auto&){},[](auto&){},{},{},
        [&](const auto& sid,const auto& step,const auto& tokens,const auto& terminal) {
            ++terminals;
            CHECK_FALSE(authority.settle(sid+"/"+step,tokens,terminal.value("data",Json::object())));
        });
    Json params={{"service","model"},{"request",Json::object()},{"request_timeout_ms",1},
        {"__stop_timeout_ms",1},{"__devices",Json::array({"arm"})},{"__device_grants",grants}};
    control.register_step("s","model",{});control.register_step("s","move",params);
    Json terminal={{"schema_version","r2r.operation.v1"},{"session_id","s"},{"service_id","model"},
        {"instance_id","original"},{"status","READY"}};
    control.service_event(terminal);
    CHECK_FALSE(control.run("R2R.Control.ServiceCall","s","move",params,std::make_shared<std::atomic<bool>>(false)).success);
    CHECK(control.finish_device_service("s","move").is_null());
    CHECK_FALSE(authority.settle("s/move",grants,Json::object(),false,false,false));
    control.close_session("s");authority.abandon_session("s");
    CHECK_THROWS(authority.reconcile("s/move",stopped("s/move",grants)));
    terminal["status"]="OPERATION_CANCELLED";terminal["request_id"]="move";terminal["operation_id"]="move";
    auto wrong=grants;wrong[0]["fence"]=99;
    terminal["data"]={{"stop_receipt",stopped("s/move",wrong)}};
    control.service_event(terminal);CHECK(terminals==1);
    CHECK(authority.action("s/move")["state"]=="UNKNOWN");
    CHECK(authority.action("s/move")["in_flight"]==false);
    CHECK_THROWS(authority.acquire("other","move","Mock",Json::array({"arm"})));
    CHECK(authority.reconcile("s/move",stopped("s/move",grants))["state"]=="RELEASED");
    CHECK(authority.held().empty());
}
