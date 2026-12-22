#include "catch.hpp"
#include <r2r/core/request_contract.hpp>
#include <r2r/core/primitive_catalog.hpp>
#include <r2r/collab/task_control.hpp>
#include <future>
#include <fstream>
#include <filesystem>
#include <thread>
using namespace r2r::collab;
using Json = nlohmann::json;
using namespace std::chrono_literals;

static auto cancel_flag() { return std::make_shared<std::atomic<bool>>(false); }
static Json gate_params(Json rule, Json sources, int timeout=40) {
    return {{"rule",rule},{"sources",sources},{"timeout_ms",timeout}};
}
TEST_CASE("Task service lowering has one owner and separate request options", "[task_control]") {
    Json plan={{"steps",Json::array({{{"step_id","vlm"},{"action","R2R.Test.VLM"},{"params",{{"weights","v1"}}}},
        {{"step_id","arrival"},{"service","vlm"},{"request",{{"prompt","arrived?"}}}},
        {{"step_id","departure"},{"service","vlm"},{"request",{{"prompt","left?"}}}}})}};
    auto result=expand_task_control(plan);
    CHECK(result["steps"][0]["background"] == true);
    CHECK(result["steps"][0]["params"]["weights"] == "v1");
    CHECK_FALSE(result["steps"][0]["params"].contains("prompt"));
    CHECK(result["steps"][1]["action"] == "R2R.Control.ServiceCall");
    plan["steps"][1]["service"]="missing"; CHECK_THROWS(expand_task_control(plan));
    plan["steps"][1]["service"]="vlm";plan["steps"][0]["retry"]=1;CHECK_THROWS(expand_task_control(plan));
}
TEST_CASE("Task service declarations bind primitives outside the step graph", "[task_control]") {
    Json plan={{"services",{{"vla",{{"primitive","R2R.Test.VLA"},{"params",{{"weights","v3"}}}}}}},
        {"steps",Json::array({
            {{"step_id","snapshot"},{"action","R2R.Test.Snapshot"}},
            {{"step_id","infer"},{"service","vla"},{"request",{{"$ref","steps.snapshot.result.observation"}}}}
        })}};
    auto expanded=expand_task_control(plan);
    REQUIRE(expanded["steps"].size()==3);
    CHECK(expanded["steps"][0]["step_id"]=="vla");
    CHECK(expanded["steps"][0]["action"]=="R2R.Test.VLA");
    CHECK(expanded["steps"][0]["background"]==true);
    CHECK(expanded["steps"][0]["params"]["weights"]=="v3");
    CHECK(expanded["steps"][0]["params"]["__requires_serve"]==true);
    CHECK(expanded["steps"][2]["params"]["request"]==Json{{"$ref","steps.snapshot.result.observation"}});
    CHECK_THROWS(expand_task_control(Json{{"services",{{"unused",{{"primitive","R2R.Test.P"}}}}},
        {"steps",Json::array({{{"step_id","only"},{"action","R2R.Test.A"}}})}}));
    CHECK(expand_task_control(expanded)==expanded);
    CHECK_THROWS(validate_task_services(expand_task_control(Json{{"steps",Json::array({
        {{"step_id","owner"},{"action","R2R.Test.Finite"}},
        {{"step_id","call"},{"service","owner"},{"request",Json::object()}}
    })}}),[](const auto&) { return Json{{"lang","python"},{"spec_declared",true},
        {"supports_service",false},{"operation_protocol",""}}; }));
    Json spec={{"lang","python"},{"spec_declared",true},{"supports_service",true},{"operation_protocol","r2r.operation.v1"}};
    CHECK_NOTHROW(validate_task_services(expanded,[&](const auto&) { return spec; }));
    spec["supports_service"]=false;
    CHECK_THROWS(validate_task_services(expanded,[&](const auto&) { return spec; }));
    spec["spec_declared"]=false;
    CHECK_NOTHROW(validate_task_services(expanded,[&](const auto&) { return spec; }));
    CHECK_THROWS(validate_task_services(expanded,[](const auto&) { return Json(); }));
    auto bad=plan;bad["services"]["snapshot"]=bad["services"]["vla"];
    CHECK_THROWS(expand_task_control(bad));
    bad=plan;bad["services"]["vla"]["retry"]=1;CHECK_THROWS(expand_task_control(bad));
    bad=plan;bad["services"]["vla"]["params"]["channel"]="custom";CHECK_THROWS(expand_task_control(bad));
    bad=plan;bad["operations"]={{"steps",Json::array({"infer"})}};CHECK_THROWS(expand_task_control(bad));
    bad=plan;bad["steps"][1]["requirements"]={{"uuid","another-node"}};CHECK_THROWS(expand_task_control(bad));
}
TEST_CASE("Explicit operation pipelines promote optional serve actors on their own channel", "[task_control]") {
    Json plan={{"steps",Json::array({
        {{"step_id","actor"},{"action","R2R.Test.VLA"},{"background",true},{"params",{{"channel","custom"}}}},
        {{"step_id","finite"},{"action","R2R.Test.VLA"},{"params",{{"channel","camera3"}}}},
        {{"step_id","pipeline"},{"action","R2R.Core.OperationPipeline"},{"background",true},
         {"params",{{"channel","custom"},{"steps",Json::array({"actor"})}}}}
    })}};
    const auto expanded=expand_task_control(plan);
    CHECK(expanded["steps"][0]["params"]["__operation_service"]==true);
    CHECK_FALSE(expanded["steps"][1]["params"].contains("__operation_service"));
    CHECK(expand_task_control(expanded)==expanded);
}
TEST_CASE("Signal aliases fan out within one session and retain local ports", "[task_control]") {
    std::vector<std::string> delivered;
    TaskControl control([](auto&,auto&){},[&](auto& key){delivered.push_back(key);});
    control.register_step("a","camera",{{"__port_mappings__",{{"emits",{{"person","visitor"}}}}}});
    control.signal("wrong","camera","person",{{"present",true}}); CHECK(delivered.empty());
    control.signal("a","unknown","person",{}); CHECK(delivered.empty());
    control.signal("a","camera","person",{{"present",true}});
    CHECK(delivered==std::vector<std::string>{task_signal_key("a","camera.person"),task_signal_key("a","visitor")});
    control.close_session("a");control.signal("a","camera","person",{});CHECK(delivered.size()==2);
}
TEST_CASE("State gates distinguish false, unknown, TTL and reset", "[task_control]") {
    TaskControl control([](auto&,auto&){},[](auto&){});
    control.register_step("a","camera",{});control.register_step("a","reset",{});
    auto sources=Json{{"person",{{"signal","camera.result"},{"field","verdict"}}}};
    auto p=gate_params({{"not","person"}},sources);
    auto missing=control.run("R2R.Control.SignalGate","a","gate",p,cancel_flag());
    CHECK(missing.success);CHECK(missing.data["verdict"]=="unknown");
    control.signal("a","camera","result",{{"verdict","no_match"}});
    CHECK(control.run("R2R.Control.SignalGate","a","gate",p,cancel_flag()).data["verdict"]=="passed");
    p["max_age_ms"]=1; std::this_thread::sleep_for(3ms);
    CHECK(control.run("R2R.Control.SignalGate","a","gate",p,cancel_flag()).data["verdict"]=="unknown");
    control.signal("a","camera","result",{{"verdict","no_match"}});
    control.signal("a","reset","now",{});p.erase("max_age_ms");p["reset"]="reset.now";
    CHECK(control.run("R2R.Control.SignalGate","a","gate",p,cancel_flag()).data["verdict"]=="unknown");
}
TEST_CASE("Gates observe independent snapshots and require continuous stability", "[task_control]") {
    TaskControl control([](auto&,auto&){},[](auto&){});control.register_step("a","sensor",{});
    auto p=gate_params("safe",{{"safe",{{"signal","sensor.state"},{"field","safe"}}}},100);p["stable_ms"]=25;
    auto f1=std::async(std::launch::async,[&]{return control.run("R2R.Control.SignalGate","a","g1",p,cancel_flag());});
    auto f2=std::async(std::launch::async,[&]{return control.run("R2R.Control.SignalGate","a","g2",p,cancel_flag());});
    control.signal("a","sensor","state",{{"safe",true}});std::this_thread::sleep_for(5ms);
    control.signal("a","sensor","state",{{"safe",false}});std::this_thread::sleep_for(5ms);
    CHECK(f1.wait_for(0ms)!=std::future_status::ready);
    control.signal("a","sensor","state",{{"safe",true}});
    CHECK(f1.get().data["verdict"]=="passed");CHECK(f2.get().data["verdict"]=="passed");
}
TEST_CASE("Resident calls are serialized, correlated and never replayed after timeout", "[task_control]") {
    std::mutex mutex;std::vector<Json> commands;
    TaskControl control([&](const auto& topic,const auto& data){std::lock_guard<std::mutex> lock(mutex);commands.push_back({{"topic",topic},{"data",data}});},[](auto&){});
    control.register_step("a","vlm",{});control.register_step("a","first",{});control.register_step("a","second",{});
    Json ready={{"schema_version","r2r.operation.v1"},{"session_id","a"},{"service_id","vlm"},{"instance_id","epoch"},{"status","READY"}};
    control.service_event(ready);
    Json p={{"service","vlm"},{"request",{{"prompt","arrived?"}}},{"request_timeout_ms",200}};
    auto f=std::async(std::launch::async,[&]{return control.run("R2R.Control.ServiceCall","a","first",p,cancel_flag());});
    for(int i=0;i<100;++i){{std::lock_guard<std::mutex> lock(mutex);if(!commands.empty())break;}std::this_thread::sleep_for(1ms);}
    auto wrong=ready;wrong["status"]="OPERATION_COMPLETED";wrong["request_id"]="second";wrong["operation_id"]="first";
    control.service_event(wrong);CHECK(f.wait_for(1ms)!=std::future_status::ready);
    auto terminal=wrong;terminal["request_id"]="first";terminal["data"]={{"verdict","match"}};
    control.service_event(terminal);CHECK(f.get().data["verdict"]=="match");
    p["request_timeout_ms"]=10;
    CHECK_FALSE(control.run("R2R.Control.ServiceCall","a","second",p,cancel_flag()).success);
    const auto sent=commands.size();
    CHECK_FALSE(control.run("R2R.Control.ServiceCall","a","third",p,cancel_flag()).success);
    CHECK(commands.size()==sent);
    CHECK(commands.back()["data"]["command"]=="cancel");
}

TEST_CASE("Signal duplicates do not refresh facts and fast pulses reset stability", "[task_control]") {
    TaskControl control([](auto&,auto&){},[](auto&){});control.register_step("a","sensor",{});
    auto p=gate_params("safe",{{"safe",{{"signal","sensor.state"},{"field","safe"}}}},30);
    p["max_age_ms"]=2;
    control.signal("a","sensor","state",{{"safe",true}},"same_event");
    std::this_thread::sleep_for(4ms);
    control.signal("a","sensor","state",{{"safe",true}},"same_event");
    CHECK(control.run("R2R.Control.SignalGate","a","g",p,cancel_flag()).data["verdict"]=="unknown");
    p.erase("max_age_ms");p["stable_ms"]=50;p["timeout_ms"]=300;
    control.signal("a","sensor","state",{{"safe",true}});
    auto future=std::async(std::launch::async,[&]{return control.run("R2R.Control.SignalGate","a","g",p,cancel_flag());});
    std::this_thread::sleep_for(30ms);
    control.signal("a","sensor","state",{{"safe",false}});
    control.signal("a","sensor","state",{{"safe",true}});
    CHECK(future.wait_for(30ms)!=std::future_status::ready);
    CHECK(future.get().data["verdict"]=="passed");
}

TEST_CASE("Event dependencies and state gates share explicit unknown logic", "[task_control]") {
    std::map<std::string,int> values={{"seen",1},{"excluded",0},{"missing",-1}};
    auto evaluate=[&](const Json& rule){return task_truth(rule,[&](const auto& key){return values.at(key);});};
    CHECK(evaluate({{"not","missing"}})==-1);
    CHECK(evaluate({{"not","excluded"}})==1);
    CHECK(evaluate({{"and",Json::array({"seen",{{"not","missing"}}})}})==-1);
    CHECK(evaluate({{"or",Json::array({"seen","missing"})}})==1);
    CHECK(evaluate({{"and",Json::array({"excluded","missing"})}})==0);
}
TEST_CASE("Dynamic bindings preserve JSON types and resolve immutable activation snapshots", "[task_control]") {
    TaskControl control([](auto&,auto&){},[](auto&){});
    control.register_step("s","detect",{});control.register_step("s","call",{});
    control.record_result("s","detect",{{"visitor",{{"id","alice"}}},{"objects",Json::array({1,2})}});
    control.record_result("s","detect",{{"visitor",{{"id","late-old-result"}}}});
    Json params={{"__task_input",{{"location","door"}}},{"__task_context",{{"locale","zh"}}},
        {"__activation",{{"round",2}}},{"request",{
            {"visitor",{{"$ref","steps.detect.result.visitor.id"},{"type","string"}}},
            {"count",{{"$ref","steps.detect.result.objects.1"},{"type","integer"}}},
            {"location",{{"$ref","input.location"}}},{"locale",{{"$ref","context.locale"}}},
            {"round",{{"$ref","activation.round"}}},{"fallback",{{"$ref","input.optional"},{"default",false}}}}}};
    auto bound=control.bind("s","call",params);
    CHECK(bound["request"]["visitor"]=="alice");CHECK(bound["request"]["count"]==2);
    CHECK(bound["request"]["round"]==2);CHECK(bound["request"]["fallback"]==false);
    CHECK(bound["__activation"]["activation_id"]=="s/call");
    params["request"]["front"]={{"from","steps.detect.result.visitor.id"}};
    params["request"]["whole"]={{"from","steps.detect.result"}};
    bound=control.bind("s","call",params);
    CHECK(bound["request"]["front"]=="alice");
    CHECK(bound["request"]["whole"]["visitor"]["id"]=="alice");
    params["request"]["visitor"]["type"]="integer";CHECK_THROWS(control.bind("s","call",params));
    CHECK_THROWS(bind_task_value({{"$ref","steps.missing.result"}},Json::object()));
    CHECK(bind_task_value({{"from","input.value"}},{{"input",{{"value",17}}}})==17);
    CHECK_THROWS(bind_task_value({{"from","input.value"},{"$ref","input.value"}},Json::object()));
    CHECK_THROWS(bind_task_value({{"$ref","input.x"},{"eval","bad"}},Json::object()));
    CHECK_THROWS(bind_task_value({{"$ref","input..x"}},Json::object()));
    control.close_session("s");CHECK_THROWS(control.bind("s","call",params));
}
TEST_CASE("Result bindings add ordering and reject missing producers or cycles", "[task_control]") {
    Json plan={{"input",{{"prompt","hello"}}},{"steps",Json::array({
        {{"step_id","owner"},{"action","R2R.Test.Model"}},
        {{"step_id","first"},{"service","owner"},{"request",{{"prompt",{{"$ref","input.prompt"}}}}}},
        {{"step_id","second"},{"service","owner"},{"request",{{"visitor",{{"$ref","steps.first.result.visitor"}}}}}}
    })}};
    const auto expanded=expand_task_control(plan);
    CHECK(expanded["steps"][2]["depends_on"]=="first");
    CHECK(expand_task_control(expanded)==expanded);
    plan["steps"][1]["request"]["other"]={{"$ref","steps.second.result"}};
    CHECK_THROWS(expand_task_control(plan));
    plan["steps"][1]["request"].erase("other");plan["steps"][2]["request"]["visitor"]["$ref"]="steps.absent.result";
    CHECK_THROWS(expand_task_control(plan));
}
TEST_CASE("from bindings create dependencies and are renamed when phases expand", "[task_control]") {
    Json plan={{"input",{{"instruction","look"}}},{"steps",Json::array({
        {{"step_id","phase"},{"repeat",2},{"steps",Json::array({
            {{"step_id","capture"},{"action","R2R.Test.Capture"}},
            {{"step_id","consume"},{"action","R2R.Test.Consume"},
             {"params",{{"image",{{"from","steps.capture.result.front_image"}}},
                         {"instruction",{{"from","input.instruction"}}}}}}
        })}}
    })}};
    const auto expanded=expand_task_control(plan);
    CHECK(expanded["steps"][2]["params"]["image"]["from"]=="steps.phase__1__capture.result.front_image");
    const auto& dependencies=expanded["steps"][2]["depends_on"];
    bool depends_on_capture=dependencies=="phase__1__capture";
    if(dependencies.is_object() && dependencies.contains("and") && dependencies["and"].is_array())
        depends_on_capture=std::find(dependencies["and"].begin(),dependencies["and"].end(),"phase__1__capture")!=dependencies["and"].end();
    CHECK(depends_on_capture);
}
TEST_CASE("Generic branch contracts select one port and mark other paths impossible", "[task_control]") {
    std::vector<std::string> delivered;
    TaskControl control([](auto&,auto&){},[&](const auto& key){delivered.push_back(key);});
    Json contract={{"field","drink.kind"},{"cases",{{"coffee","coffee"},{"water","water"},{"none","none"}}}};
    Json params={{"__branches",contract},{"__port_mappings__",{{"emits",{{"water","get_water"}}}}}};
    control.register_step("s","ask",params);
    control.signal("s","ask","coffee",{});CHECK(delivered.empty());
    Json result={{"drink",{{"kind","water"}}}};
    control.record_result("s","ask",result);
    control.signal("s","ask","__selection__",result);
    CHECK(std::find(delivered.begin(),delivered.end(),task_signal_key("s","ask.coffee#UNSELECTED"))!=delivered.end());
    CHECK(std::find(delivered.begin(),delivered.end(),task_signal_key("s","ask.none#UNSELECTED"))!=delivered.end());
    CHECK(selected_task_branch(contract,result)=="water");
    CHECK_THROWS(selected_task_branch(contract,{{"drink",{{"kind","tea"}}}}));
    Json plan={{"steps",Json::array({{{"step_id","ask"},{"action","R2R.Test.Ask"},{"branches",contract}}})}};
    CHECK(expand_task_control(plan)["steps"][0]["params"]["__branches"]==contract);
    plan["steps"][0]["branches"]["cases"]["coffee"]="water";CHECK_THROWS(expand_task_control(plan));
}
TEST_CASE("Finite phase rounds isolate local signals, context and result references", "[task_control]") {
    Json phase={{"step_id","reception"},{"repeat",2},{"context",{{"location","frontdesk"}}},{"steps",Json::array({
        {{"step_id","ask"},{"service","vlm"},{"request",{{"round",{{"$ref","activation.round"}}}}}},
        {{"step_id","followup"},{"service","vlm"},{"waits",{{"start","ask.match"}}},
         {"request",{{"answer",{{"$ref","steps.ask.result.verdict"}}}}}}
    })}};
    Json plan={{"steps",Json::array({{{"step_id","vlm"},{"action","R2R.Test.VLM"}},phase})}};
    const auto expanded=expand_task_control(plan);
    CHECK(expanded["steps"].size()==9);
    CHECK(expanded["steps"][0]["background"]==true);
    CHECK(expanded["steps"][2]["step_id"]=="reception__1__ask");
    CHECK(expanded["steps"][6]["step_id"]=="reception__2__ask");
    CHECK(expanded["steps"][7]["waits"]["start"]=="reception__2__ask.match");
    CHECK(expanded["steps"][7]["request"]["answer"]["$ref"]=="steps.reception__2__ask.result.verdict");
    CHECK(expanded["steps"][7]["params"]["__task_context"]["location"]=="frontdesk");
    CHECK(expanded["steps"][5]["depends_on"]=="reception__1__end");
    CHECK(expanded["steps"].back()["step_id"]=="reception");
    CHECK(expand_task_control(expanded)==expanded);
    plan["steps"][1]["repeat"]=0;CHECK_THROWS(expand_task_control(plan));
}
TEST_CASE("Phase observers emit only stable state changes and stop at phase exit", "[task_control]") {
    std::mutex mutex;std::vector<Json> published;
    TaskControl control([&](const auto& topic,const auto& data){std::lock_guard<std::mutex> lock(mutex);published.push_back({{"topic",topic},{"data",data}});},
                        [](const auto&){});
    control.register_step("s","sensor",{});control.register_step("s","watch",{});control.register_step("s","phase_end",{});
    Json p={{"until","phase_end.__settled__"},{"sources",{{"visitor",{{"signal","sensor.state"},{"field","present"},{"max_age_ms",60}}}}},
        {"rule","visitor"},{"mode","state"},{"stable_ms",5},{"timeout_ms",500},{"emit_initial",true}};
    auto future=std::async(std::launch::async,[&]{return control.run("R2R.Control.SignalWatch","s","watch",p,cancel_flag());});
    auto count_state=[&]{std::lock_guard<std::mutex> lock(mutex);return std::count_if(published.begin(),published.end(),[](const Json& item){const auto topic=item["topic"].get<std::string>();return topic=="r2r/signal/s/watch/state";});};
    for(int i=0;i<100 && count_state()<1;++i)std::this_thread::sleep_for(2ms);
    CHECK(count_state()==1); // Initial unknown.
    control.signal("s","sensor","state",{{"present",true}});
    for(int i=0;i<100 && count_state()<2;++i)std::this_thread::sleep_for(2ms);
    CHECK(count_state()==2);
    control.signal("s","sensor","state",{{"present",true}});
    std::this_thread::sleep_for(15ms);CHECK(count_state()==2);
    control.signal("s","sensor","state",{{"present",false}});
    for(int i=0;i<100 && count_state()<3;++i)std::this_thread::sleep_for(2ms);
    CHECK(count_state()==3);
    for(int i=0;i<100 && count_state()<4;++i)std::this_thread::sleep_for(2ms);
    CHECK(count_state()==4); // Source expiry emits unknown once.
    control.emit("s","phase_end","__settled__",{{"status","COMPLETED"}});
    auto result=future.get();CHECK(result.success);CHECK(result.data["status"]=="STOPPED");
    const auto count=count_state();control.signal("s","sensor","state",{{"present",true}});
    std::this_thread::sleep_for(10ms);CHECK(count_state()==count);
}
TEST_CASE("Phase observer declarations lower to bounded, scoped background steps", "[task_control]") {
    Json phase={{"step_id","reception"},{"steps",Json::array({{{"step_id","work"},{"action","R2R.Test.Work"}}})},
        {"observe",Json::array({{{"step_id","visitor_watch"},{"sources",{{"visitor",{{"signal","camera.state"},{"field","present"}}}}},
            {"rule","visitor"},{"timeout_ms",5000}}})}};
    Json plan={{"steps",Json::array({{{"step_id","camera"},{"action","R2R.Test.Camera"},{"background",true}},phase})}};
    const auto expanded=expand_task_control(plan);
    REQUIRE(expanded["steps"].size()==6);
    const auto& observer=expanded["steps"][3];
    CHECK(observer["action"]=="R2R.Control.SignalWatch");CHECK(observer["background"]==true);
    CHECK(observer["params"]["until"]=="reception__1__exit.__settled__");
    CHECK(observer["params"]["sources"]["visitor"]["signal"]=="camera.state");
    CHECK(observer["waits"]["start"]=="reception__1__enter");
    CHECK(expanded["steps"][4]["depends_on"]["and"][0]=="reception__1__work.__settled__");
    auto invalid=phase;invalid["observe"][0]["step_id"]="work";
    plan["steps"][1]=invalid;CHECK_THROWS(expand_task_control(plan));
}
TEST_CASE("Continuous watches honor stability across fast pulses and invalidate on timeout", "[task_control]") {
    std::mutex mutex;std::vector<Json> states;std::vector<std::string> closed_ports;
    TaskControl control([&](const auto& topic,const auto& wire) {
        if(topic=="r2r/signal/s/watch/state") {std::lock_guard<std::mutex> lock(mutex);states.push_back(wire.at("data"));}
    },[&](const auto& key){std::lock_guard<std::mutex> lock(mutex);closed_ports.push_back(key);});
    control.register_step("s","sensor",{});control.register_step("s","end",{});
    control.register_step("s","watch",{{"__control_action","R2R.Control.SignalWatch"}});
    control.signal("s","sensor","state",true);
    Json p={{"until","end.done"},{"sources",{{"safe",{{"signal","sensor.state"}}}}},
            {"rule","safe"},{"stable_ms",80},{"timeout_ms",500}};
    auto count=[&]{std::lock_guard<std::mutex> lock(mutex);return states.size();};
    auto future=std::async(std::launch::async,[&]{return control.run("R2R.Control.SignalWatch","s","watch",p,cancel_flag());});
    std::this_thread::sleep_for(40ms);CHECK(count()==0); // Initial known state still requires stability.
    control.signal("s","sensor","state",false);control.signal("s","sensor","state",true);
    std::this_thread::sleep_for(50ms);CHECK(count()==0);
    for(int i=0;i<100 && count()<1;++i)std::this_thread::sleep_for(2ms);
    CHECK(count()==1);
    control.emit("s","end","done",{});
    CHECK(future.get().data["status"]=="STOPPED");
    {
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(states.front()["verdict"]=="match");
        CHECK(std::find(closed_ports.begin(),closed_ports.end(),task_signal_key("s","watch.no_match#UNSELECTED"))!=closed_ports.end());
    }
    // A completed observer cannot be reopened by a late conditional delivery.
    const auto before=count();control.emit("s","watch","no_match",{{"verdict","no_match"}});CHECK(count()==before);
    control.register_step("s","timeout_watch",{{"__control_action","R2R.Control.SignalWatch"}});
    p["timeout_ms"]=5;p["stable_ms"]=100;
    auto timed=control.run("R2R.Control.SignalWatch","s","timeout_watch",p,cancel_flag());
    // The previous exit signal is already present: until wins over elapsed time.
    CHECK(timed.data["status"]=="STOPPED");
    p["until"]="end.other";
    timed=control.run("R2R.Control.SignalWatch","s","timeout_watch",p,cancel_flag());
    CHECK(timed.success);CHECK(timed.data["status"]=="TIMEOUT");
}
TEST_CASE("Watch admission rejects unsupported options and unsafe lifetimes", "[task_control]") {
    auto plan=Json{{"steps",Json::array({{{"step_id","sensor"},{"action","R2R.Test.Sensor"}},
        {{"step_id","end"},{"action","R2R.Control.Barrier"},{"params",Json::object()}},
        {{"step_id","watch"},{"action","R2R.Control.SignalWatch"},{"background",true},
            {"params",{{"sources",{{"safe",{{"signal","sensor.state"}}}}},{"rule","safe"},{"until","end.done"}}}}})}};
    CHECK_NOTHROW(expand_task_control(plan));
    auto bad=plan;bad["steps"][2]["params"]["stable_ms"]=-1;CHECK_THROWS(expand_task_control(bad));
    bad=plan;bad["steps"][2]["params"]["timeout_ms"]=3600001;CHECK_THROWS(expand_task_control(bad));
    bad=plan;bad["steps"][2]["params"]["emit_initial"]="false";CHECK_THROWS(expand_task_control(bad));
    bad=plan;bad["steps"][2]["params"]["until"]="watch.match";CHECK_THROWS(expand_task_control(bad));
    bad=plan;bad["steps"][2]["params"]["interval_ms"]=10;CHECK_THROWS(expand_task_control(bad));
    bad=plan;bad["steps"][2]["background"]=false;CHECK_THROWS(expand_task_control(bad));
}
TEST_CASE("Watch cancellation closes promptly without manufacturing a state", "[task_control]") {
    TaskControl control([](const auto&,const auto&){},[](const auto&){});
    control.register_step("s","sensor",{});control.register_step("s","watch",{});
    Json p={{"until","end.done"},{"sources",{{"safe",{{"signal","sensor.state"}}}}},
            {"rule","safe"},{"timeout_ms",10000},{"emit_initial",false}};
    auto cancelled=cancel_flag();
    auto future=std::async(std::launch::async,[&]{return control.run("R2R.Control.SignalWatch","s","watch",p,cancelled);});
    cancelled->store(true);
    CHECK(future.wait_for(100ms)==std::future_status::ready);
    CHECK_FALSE(future.get().success);
    cancelled=cancel_flag();
    future=std::async(std::launch::async,[&]{return control.run("R2R.Control.SignalWatch","s","watch",p,cancelled);});
    control.close_session("s");
    CHECK(future.wait_for(100ms)==std::future_status::ready);
    CHECK_FALSE(future.get().success);
}

static Json interrupt_plan() {
    return {{"steps",Json::array({
        {{"step_id","sensor"},{"action","R2R.Test.Sensor"}},
        {{"step_id","phase"},{"interrupt",{{"when","sensor.left"},{"timeout_ms",70}}},
         {"steps",Json::array({{{"step_id","move"},{"action","R2R.Test.Move"}},
                              {{"step_id","later"},{"action","R2R.Test.Move"},{"depends_on","move"}}})}}
    })}};
}
static void register_scope(TaskControl& control,const Json& plan) {
    for(const auto& s:plan["steps"]) {
        control.register_step("s",s["step_id"],s["params"]);
        control.register_execution("s",s["step_id"],cancel_flag());
    }
    const auto& enter=plan["steps"][1];
    control.run("R2R.Control.Barrier","s",enter["step_id"],enter["params"],cancel_flag());
}
static Json stopped_data(const std::string& activation="s/phase__1__move") {
    return {{"stop_receipt",{{"schema_version","r2r.stop.v1"},{"activation_id",activation},{"stopped",true}}}};
}
TEST_CASE("Phase interruption lowers to a guarded join and exclusive outcomes", "[task_control][scope]") {
    auto p=interrupt_plan();
    auto expanded=expand_task_control(p);
    REQUIRE(expanded["steps"].size()==5);
    CHECK(expanded["steps"].back()["action"]=="R2R.Control.ScopeExit");
    CHECK(expanded["steps"][2]["params"]["__scope"]=="phase");
    CHECK(expanded["steps"].back()["params"]["when"]=="sensor.left");
    CHECK(expand_task_control(expanded)==expanded);
    p["steps"][1]["interrupt"]["timeout_ms"]=0;CHECK_THROWS(expand_task_control(p));
    p=interrupt_plan();p["steps"][1]["steps"][0]["stop_confirmation"]="guess";CHECK_THROWS(expand_task_control(p));
    p=interrupt_plan();p["steps"][1]["steps"][0]["timeout_ms"]=100;CHECK_THROWS(expand_task_control(p));
    p=interrupt_plan();p["steps"][1]["interrupt"]["when"]="missing.left";CHECK_THROWS(expand_task_control(p));
}
TEST_CASE("Scope cancellation prevents admission and waits for both receipt and publication", "[task_control][scope]") {
    std::vector<std::string> cancelled;
    TaskControl control([](auto&,auto&){},[](auto&){},{},[&](auto&,const auto& members){cancelled=members;});
    auto p=expand_task_control(interrupt_plan());register_scope(control,p);
    REQUIRE(control.begin_execution("s","phase__1__move"));
    control.signal("s","sensor","left",{});
    CHECK(cancelled.size()==2);CHECK_FALSE(control.begin_execution("s","phase__1__later"));
    auto run=std::async(std::launch::async,[&]{return control.run("R2R.Control.ScopeExit","s","phase",p["steps"].back()["params"],cancel_flag());});
    control.complete_execution("s","phase__1__later",{});control.publish_execution("s","phase__1__later");
    CHECK(control.complete_execution("s","phase__1__move",stopped_data()));
    CHECK(run.wait_for(10ms)!=std::future_status::ready);
    control.publish_execution("s","phase__1__move");
    const auto out=run.get();CHECK(out.success);CHECK(out.data["outcome"]=="INTERRUPTED");
}
TEST_CASE("Uncorrelated or absent stop receipts keep phase outcome unknown", "[task_control][scope]") {
    for(const auto& receipt:{Json::object(),stopped_data("old/phase__1__move"),Json{{"stop_receipt",{{"stopped",true}}}}}) {
        auto p=expand_task_control(interrupt_plan());TaskControl control([](auto&,auto&){},[](auto&){});
        register_scope(control,p);REQUIRE(control.begin_execution("s","phase__1__move"));
        control.signal("s","sensor","left",{});
        control.complete_execution("s","phase__1__later",{});control.publish_execution("s","phase__1__later");
        control.complete_execution("s","phase__1__move",receipt);control.publish_execution("s","phase__1__move");
        auto result=control.run("R2R.Control.ScopeExit","s","phase",p["steps"].back()["params"],cancel_flag());
        CHECK_FALSE(result.success);CHECK(result.data["outcome"]=="UNKNOWN");
        CHECK(result.data["unconfirmed_steps"]==Json::array({"phase__1__move"}));
    }
}
TEST_CASE("Old events cannot interrupt a new activation and a closed phase ignores later signals", "[task_control][scope]") {
    auto p=expand_task_control(interrupt_plan());TaskControl control([](auto&,auto&){},[](auto&){});
    for(const auto& s:p["steps"])control.register_step("s",s["step_id"],s["params"]);
    control.signal("s","sensor","left",{},"old");
    register_scope(control,p);
    control.signal("s","sensor","other",{});
    CHECK_FALSE(control.scope_cancelled("s","phase__1__move"));
    for(const auto& id:{"phase__1__move","phase__1__later"}) {
        REQUIRE(control.begin_execution("s",id));control.complete_execution("s",id,{});control.publish_execution("s",id);
    }
    auto result=control.run("R2R.Control.ScopeExit","s","phase",p["steps"].back()["params"],cancel_flag());
    CHECK(result.success);CHECK(result.data["outcome"]=="COMPLETED");
    control.signal("s","sensor","left",{},"new");CHECK_FALSE(control.scope_cancelled("s","phase__1__move"));
}
TEST_CASE("Pure computation may confirm by return but killed invocations never attest a stop", "[task_control][scope]") {
    for(const bool killed:{false,true}) {
        auto p=interrupt_plan();p["steps"][1]["steps"][0]["stop_confirmation"]="return";p=expand_task_control(p);
        TaskControl control([](auto&,auto&){},[](auto&){});register_scope(control,p);
        REQUIRE(control.begin_execution("s","phase__1__move"));control.signal("s","sensor","left",{});
        control.complete_execution("s","phase__1__later",{});control.publish_execution("s","phase__1__later");
        control.complete_execution("s","phase__1__move",stopped_data(),killed);control.publish_execution("s","phase__1__move");
        const auto result=control.run("R2R.Control.ScopeExit","s","phase",p["steps"].back()["params"],cancel_flag());
        CHECK(result.success==!killed);
    }
}
TEST_CASE("Scoped service cancellation waits for an epoch-correlated terminal receipt", "[task_control][scope]") {
    std::promise<void> command, cancellation;
    TaskControl control([&](const auto& topic,const auto&) {
        if(topic.find("/command/")!=std::string::npos)command.set_value();
        if(topic.find("/control/")!=std::string::npos)cancellation.set_value();
    },[](auto&){});
    auto flag=cancel_flag();
    Json params={{"service","vlm"},{"request",Json::object()},{"request_timeout_ms",1000},
        {"__scope","guard"},{"__stop_timeout_ms",200},{"__stop_confirmation","receipt"}};
    control.register_step("s","vlm",{});control.register_step("s","request",params);
    control.register_execution("s","request",flag);REQUIRE(control.begin_execution("s","request"));
    Json ready={{"schema_version","r2r.operation.v1"},{"session_id","s"},{"service_id","vlm"},{"instance_id","epoch"},{"status","READY"}};
    control.service_event(ready);
    auto run=std::async(std::launch::async,[&]{return control.run("R2R.Control.ServiceCall","s","request",params,flag);});
    REQUIRE(command.get_future().wait_for(200ms)==std::future_status::ready);
    flag->store(true);REQUIRE(cancellation.get_future().wait_for(200ms)==std::future_status::ready);
    CHECK(run.wait_for(10ms)!=std::future_status::ready);
    auto result=ready;result["request_id"]="request";result["operation_id"]="request";
    result["status"]="OPERATION_CANCELLED";result["data"]=stopped_data("s/request");
    result["instance_id"]="old_epoch";control.service_event(result);
    CHECK(run.wait_for(10ms)!=std::future_status::ready);
    result["instance_id"]="epoch";control.service_event(result);
    const auto out=run.get();CHECK_FALSE(out.success);CHECK(out.data==stopped_data("s/request"));
}
TEST_CASE("An interrupted service queue entry has no external effect", "[task_control][scope]") {
    TaskControl control([](auto&,auto&){},[](auto&){});
    Json params={{"service","vlm"},{"request",Json::object()},{"request_timeout_ms",100},
        {"__scope","guard"},{"__stop_timeout_ms",20}};
    control.register_step("s","vlm",{});control.register_step("s","request",params);
    const auto flag=cancel_flag();flag->store(true);
    const auto out=control.run("R2R.Control.ServiceCall","s","request",params,flag);
    CHECK_FALSE(out.success);CHECK(out.not_started);
}
TEST_CASE("A completed phase action needs no cancellation receipt but an earlier failure blocks continuation", "[task_control][scope]") {
    for(const bool succeeded:{true,false}) {
        auto p=expand_task_control(interrupt_plan());TaskControl control([](auto&,auto&){},[](auto&){});
        register_scope(control,p);REQUIRE(control.begin_execution("s","phase__1__move"));
        control.complete_execution("s","phase__1__move",{},false,false,succeeded);
        control.publish_execution("s","phase__1__move");
        control.signal("s","sensor","left",{});
        control.complete_execution("s","phase__1__later",{});control.publish_execution("s","phase__1__later");
        auto out=control.run("R2R.Control.ScopeExit","s","phase",p["steps"].back()["params"],cancel_flag());
        CHECK(out.success==succeeded);
        if(succeeded)CHECK(out.data["outcome"]=="INTERRUPTED");
    }
}
TEST_CASE("A service cancellation without a stop receipt keeps device-call admission closed", "[task_control][scope]") {
    std::promise<void> command,cancellation;
    std::atomic<int> submitted{0};
    TaskControl control([&](const auto& topic,const auto&) {
        if(topic.find("/command/")!=std::string::npos && ++submitted==1)command.set_value();
        if(topic.find("/control/")!=std::string::npos)cancellation.set_value();
    },[](auto&){});
    Json params={{"service","vlm"},{"request",Json::object()},{"request_timeout_ms",1000},
        {"__scope","guard"},{"__stop_timeout_ms",100},{"__stop_confirmation","receipt"}};
    control.register_step("s","vlm",{});control.register_step("s","request",params);control.register_step("s","next",{});
    Json ready={{"schema_version","r2r.operation.v1"},{"session_id","s"},{"service_id","vlm"},{"instance_id","epoch"},{"status","READY"}};
    control.service_event(ready);auto flag=cancel_flag();
    auto run=std::async(std::launch::async,[&]{return control.run("R2R.Control.ServiceCall","s","request",params,flag);});
    REQUIRE(command.get_future().wait_for(200ms)==std::future_status::ready);flag->store(true);
    REQUIRE(cancellation.get_future().wait_for(200ms)==std::future_status::ready);
    auto result=ready;result["status"]="OPERATION_CANCELLED";result["operation_id"]="request";result["request_id"]="request";result["data"]=Json::object();
    control.service_event(result);CHECK_FALSE(run.get().success);
    params["request_timeout_ms"]=10;
    CHECK_FALSE(control.run("R2R.Control.ServiceCall","s","next",params,cancel_flag()).success);
    CHECK(submitted.load()==1);
}
TEST_CASE("Wire signals cannot forge execution completion or release a stopped phase", "[task_control][scope]") {
    auto p=expand_task_control(interrupt_plan());TaskControl control([](auto&,auto&){},[](auto&){});
    register_scope(control,p);REQUIRE(control.begin_execution("s","phase__1__move"));
    control.signal("s","sensor","left",{});
    for(const auto& member:{"phase__1__move","phase__1__later"})control.signal("s",member,"__settled__",{{"status","COMPLETED"}});
    const auto result=control.run("R2R.Control.ScopeExit","s","phase",p["steps"].back()["params"],cancel_flag());
    CHECK_FALSE(result.success);CHECK(result.data["outcome"]=="UNKNOWN");
}
TEST_CASE("A late completion during cancel delivery cannot convert a request timeout to success", "[task_control][scope]") {
    for(const bool scoped:{false,true}) {
        TaskControl* instance=nullptr;
        std::atomic<int> submitted{0};
        const Json ready={{"schema_version","r2r.operation.v1"},{"session_id","s"},{"service_id","vlm"},{"instance_id","epoch"},{"status","READY"}};
        TaskControl control([&](const auto& topic,const auto&) {
            if(topic.find("/command/")!=std::string::npos)++submitted;
            if(topic.find("/control/")!=std::string::npos) {
                auto terminal=ready;terminal["status"]="OPERATION_COMPLETED";
                terminal["operation_id"]="request";terminal["request_id"]="request";
                terminal["data"]={{"late",true}};instance->service_event(terminal);
            }
        },[](auto&){});
        instance=&control;
        control.register_step("s","vlm",{});control.register_step("s","request",{});control.register_step("s","next",{});
        control.service_event(ready);
        Json params={{"service","vlm"},{"request",Json::object()},{"request_timeout_ms",5}};
        if(scoped) {params["__scope"]="guard";params["__stop_timeout_ms"]=20;}
        const auto result=control.run("R2R.Control.ServiceCall","s","request",params,cancel_flag());
        CHECK_FALSE(result.success);
        if(scoped)CHECK(result.data["late"]==true);
        CHECK_FALSE(control.run("R2R.Control.ServiceCall","s","next",params,cancel_flag()).success);
        CHECK(submitted.load()==1);
    }
}
TEST_CASE("Stop receipt validation rejects malformed and nonstandard evidence", "[task_control][scope]") {
    CHECK(TaskControl::confirmed_stop(stopped_data(),"s/phase__1__move"));
    for(const auto& invalid:{Json("yes"),Json(1),Json(),Json::array()}) {
        auto receipt=stopped_data();receipt["stop_receipt"]["stopped"]=invalid;
        CHECK_FALSE(TaskControl::confirmed_stop(receipt,"s/phase__1__move"));
    }
    auto receipt=stopped_data();receipt["stop_receipt"]["evidence"]="STOPPED";
    CHECK_FALSE(TaskControl::confirmed_stop(receipt,"s/phase__1__move"));
    receipt=stopped_data();receipt["stop_receipt"]["unknown"]=true;
    CHECK_FALSE(TaskControl::confirmed_stop(receipt,"s/phase__1__move"));
}
TEST_CASE("A stop receipt published after the phase deadline cannot reopen continuation", "[task_control][scope]") {
    auto original=interrupt_plan();original["steps"][1]["interrupt"]["timeout_ms"]=10;
    auto p=expand_task_control(original);TaskControl control([](auto&,auto&){},[](auto&){});
    register_scope(control,p);REQUIRE(control.begin_execution("s","phase__1__move"));
    control.signal("s","sensor","left",{});
    control.complete_execution("s","phase__1__later",{});control.publish_execution("s","phase__1__later");
    std::this_thread::sleep_for(20ms);
    control.complete_execution("s","phase__1__move",stopped_data());control.publish_execution("s","phase__1__move");
    const auto result=control.run("R2R.Control.ScopeExit","s","phase",p["steps"].back()["params"],cancel_flag());
    CHECK_FALSE(result.success);CHECK(result.data["outcome"]=="UNKNOWN");
}
TEST_CASE("Guarded join validation includes member dependencies and preserves ordinary recovery admission", "[task_control][scope]") {
    auto p=interrupt_plan();p["steps"][1]["steps"][0]["depends_on"]="phase";
    CHECK_THROWS(expand_task_control(p));
    TaskControl control([](auto&,auto&){},[](auto&){});control.register_step("s","ordinary",{});
    CHECK(control.begin_execution("s","ordinary"));control.complete_execution("s","ordinary",{},false,false,false);
    CHECK(control.begin_execution("s","ordinary"));
}

TEST_CASE("Device declarations lower once, stay local and reject replay or ambiguous execution", "[task_control][devices]") {
    Json plan={{"steps",Json::array({{{"step_id","move"},{"action","R2R.Test.Move"},{"devices",Json::array({"robot.arm","robot.base"})}}})}};
    const auto lowered=expand_task_control(plan);
    CHECK(lowered["steps"][0]["params"]["__devices"]==Json::array({"robot.arm","robot.base"}));
    CHECK(lowered["steps"][0]["params"]["__dynamic_task"]==true);
    CHECK(expand_task_control(lowered)==lowered);
    for(const auto& bad:{Json::array(),Json::array({"arm","arm"}),Json("arm"),Json::array({"bad name"})}) {
        auto invalid=plan;invalid["steps"][0]["devices"]=bad;CHECK_THROWS(expand_task_control(invalid));
    }
    for(const auto& field:{"retry","loop","timeout_ms","operations","race"}) {
        auto invalid=plan;invalid["steps"][0][field]=1;CHECK_THROWS(expand_task_control(invalid));
    }
    auto invalid=plan;invalid["steps"][0]["background"]=true;CHECK_THROWS(expand_task_control(invalid));
    invalid=plan;invalid["steps"][0]["action"]="R2R.Control.Barrier";CHECK_THROWS(expand_task_control(invalid));
    invalid=plan;invalid["steps"][0]["role"]="REMOTE";CHECK_THROWS(expand_task_control(invalid));
}
TEST_CASE("Device execution metadata cannot replace the public declaration", "[task_control][devices]") {
    Json plan={{"steps",Json::array({{{"step_id","move"},{"action","R2R.Test.Move"},
        {"params",{{"__devices",Json::array({"arm"})}}}}})}};
    CHECK_THROWS(expand_task_control(plan));
    plan["steps"][0]["devices"]=Json::array({"arm"});
    plan["steps"][0]["params"]["__device_grants"]=Json::array();
    CHECK_THROWS(expand_task_control(plan));
    auto shared=plan;shared["steps"][0]["params"].erase("__device_grants");
    shared["steps"].push_back({{"step_id","call"},{"service","move"},{"request",Json::object()}});
    CHECK_THROWS(expand_task_control(shared));
}
TEST_CASE("A device primitive cannot publish completion before the scheduler validates its result", "[task_control][devices]") {
    std::vector<std::string> signals;
    TaskControl control([](auto&,auto&){},[&](const auto& signal){signals.push_back(signal);});
    control.register_step("s","move",{{"__devices",Json::array({"arm"})},
        {"__port_mappings__",{{"emits",{{"__success__","done"}}}}}});
    control.register_execution("s","move",cancel_flag());
    REQUIRE(control.begin_execution("s","move"));
    for(const auto* port:{"__success__","done","__settled__","result"})control.signal("s","move",port,{});
    CHECK(signals.empty());
    control.complete_execution("s","move",stopped_data("s/move"));
    control.record_result("s","move",{{"value",1}});
    control.signal("s","move","__success__",{{"value",1}});
    CHECK(signals==std::vector<std::string>{task_signal_key("s","move.__success__"),task_signal_key("s","done")});
}
TEST_CASE("A device service request rejected before submission attests it never started", "[task_control][devices]") {
    TaskControl control([](auto&,auto&){},[](auto&){});
    Json params={{"service","model"},{"request",Json::object()},{"__devices",Json::array({"arm"})},{"request_timeout_ms",5}};
    control.register_step("s","model",{});control.register_step("s","call",params);
    auto result=control.run("R2R.Control.ServiceCall","s","call",params,cancel_flag());
    CHECK_FALSE(result.success);CHECK(result.not_started);CHECK_FALSE(control.service_pending("s","call"));
}

namespace {
Json device_call_params() {
    return {{"service","model"},{"request",Json::object()},{"request_timeout_ms",5},
        {"__stop_timeout_ms",1},{"__devices",Json::array({"arm"})},
        {"__device_grants",Json::array({{{"device","arm"},{"activation_id","s/move"},
            {"authority_id",std::string(32,'a')},{"generation",1},{"fence",1}}})}};
}
Json device_service_ready() {
    return {{"schema_version","r2r.operation.v1"},{"session_id","s"},{"service_id","model"},
        {"instance_id","original"},{"status","READY"}};
}
Json device_service_terminal() {
    auto result=device_service_ready();
    result["status"]="OPERATION_CANCELLED";result["request_id"]="move";result["operation_id"]="move";
    result["data"]={{"stop_receipt",{{"schema_version","r2r.stop.v1"},{"activation_id","s/move"},
        {"stopped",true},{"grants",device_call_params()["__device_grants"]}}}};
    return result;
}
void prepare_device_call(TaskControl& control) {
    control.register_step("s","model",Json::object());
    control.register_step("s","move",device_call_params());
    control.service_event(device_service_ready());
}
}
TEST_CASE("Late device service terminals survive session closure with exact correlation", "[task_control][devices]") {
    int deliveries=0;std::vector<Json> queries;
    TaskControl* current=nullptr;
    TaskControl control([&](const auto&,const auto& data){queries.push_back(data);},[](auto&){},{},{},
        [&](const auto& sid,const auto& step,const auto& grants,const auto& terminal){
            ++deliveries;CHECK(sid=="s");CHECK(step=="move");
            CHECK(grants==device_call_params()["__device_grants"]);CHECK(terminal==device_service_terminal());
            current->register_step("other","reentrant",{}); // callback is outside the control lock
        });
    current=&control;prepare_device_call(control);
    CHECK_FALSE(control.run("R2R.Control.ServiceCall","s","move",device_call_params(),cancel_flag()).success);
    CHECK(control.finish_device_service("s","move").is_null());
    control.close_session("s");
    const auto sent=queries.size();
    CHECK(control.query_device_service("s","move"));REQUIRE(queries.size()==sent+1);
    CHECK(queries.back()["command"]=="query");CHECK_FALSE(queries.back().contains("payload"));
    CHECK(queries.back()["instance_id"]=="original");
    for(const auto* field:{"schema_version","session_id","service_id","instance_id","request_id","operation_id"}) {
        auto wrong=device_service_terminal();wrong[field]="other";control.service_event(wrong);
        CHECK(deliveries==0);
    }
    auto heartbeat=device_service_terminal();heartbeat["status"]="READY";control.service_event(heartbeat);
    CHECK(deliveries==0);
    control.service_event(device_service_terminal());CHECK(deliveries==1);
    control.service_event(device_service_terminal());CHECK(deliveries==1);
    CHECK_FALSE(control.query_device_service("s","move"));
}
TEST_CASE("Device service terminal handoff consumes the first terminal before detachment", "[task_control][devices]") {
    int deliveries=0;
    TaskControl control([](auto&,auto&){},[](auto&){},{},{},[&](auto&,auto&,auto&,auto&){++deliveries;});
    prepare_device_call(control);
    CHECK_FALSE(control.run("R2R.Control.ServiceCall","s","move",device_call_params(),cancel_flag()).success);
    SECTION("terminal before session close") {
        control.service_event(device_service_terminal());control.close_session("s");
    }
    SECTION("terminal after session close") {
        control.close_session("s");control.service_event(device_service_terminal());
    }
    auto conflict=device_service_terminal();conflict["data"]={{"conflicting",true}};
    control.service_event(conflict);
    CHECK(control.finish_device_service("s","move")==device_service_terminal());
    CHECK(deliveries==0);CHECK_FALSE(control.query_device_service("s","move"));
    control.service_event(conflict);CHECK(deliveries==0);
}
TEST_CASE("A late device ledger failure can retry its immutable terminal without replay", "[task_control][devices]") {
    int attempts=0;
    TaskControl control([](auto&,auto&){},[](auto&){},{},{},[&](auto&,auto&,auto&,const auto& terminal){
        CHECK(terminal==device_service_terminal());
        if(++attempts==1)throw std::runtime_error("ledger unavailable");
    });
    prepare_device_call(control);
    CHECK_FALSE(control.run("R2R.Control.ServiceCall","s","move",device_call_params(),cancel_flag()).success);
    CHECK(control.finish_device_service("s","move").is_null());control.close_session("s");
    CHECK_THROWS(control.service_event(device_service_terminal()));CHECK(attempts==1);
    CHECK(control.query_device_service("s","move"));
    auto conflict=device_service_terminal();conflict["data"]={{"bad",true}};
    control.service_event(conflict);CHECK(attempts==2);
    CHECK_FALSE(control.query_device_service("s","move"));
}
TEST_CASE("Unresolved device service tracking is bounded before invocation", "[task_control][devices]") {
    int commands=0;
    TaskControl control([&](const auto& topic,auto&){if(topic.find("/command/")!=std::string::npos)++commands;},[](auto&){});
    auto params=device_call_params();params["request_timeout_ms"]=1;
    for(int n=0;n<256;++n) {
        const auto sid="session"+std::to_string(n);
        control.register_step(sid,"model",{});control.register_step(sid,"move",params);
        auto ready=device_service_ready();ready["session_id"]=sid;control.service_event(ready);
        const auto result=control.run("R2R.Control.ServiceCall",sid,"move",params,cancel_flag());
        CHECK_FALSE(result.success);CHECK_FALSE(result.not_started);
        control.finish_device_service(sid,"move");control.close_session(sid);
    }
    prepare_device_call(control);
    const auto result=control.run("R2R.Control.ServiceCall","s","move",device_call_params(),cancel_flag());
    CHECK_FALSE(result.success);CHECK(result.not_started);CHECK(commands==256);
}

TEST_CASE("A racing service terminal has exactly one device settlement owner", "[task_control][devices]") {
    for(int n=0;n<32;++n) {
        std::atomic<int> deliveries{0};
        TaskControl control([](auto&,auto&){},[](auto&){},{},{},[&](auto&,auto&,auto&,auto&){++deliveries;});
        prepare_device_call(control);
        CHECK_FALSE(control.run("R2R.Control.ServiceCall","s","move",device_call_params(),cancel_flag()).success);
        control.close_session("s");
        std::atomic<bool> go{false};
        auto delivery=std::async(std::launch::async,[&]{while(!go.load())std::this_thread::yield();
            control.service_event(device_service_terminal());});
        go=true;
        const auto terminal=control.finish_device_service("s","move");delivery.get();
        CHECK(deliveries.load()+(terminal.is_null()?0:1)==1);
        CHECK_FALSE(control.query_device_service("s","move"));
    }
}

TEST_CASE("Service placement belongs to its owner and device ownership stays on each call", "[task_control][devices]") {
    Json plan={{"steps",Json::array({
        {{"step_id","model"},{"action","R2R.Test.Model"},{"requirements",{{"uuid","robot-node"}}}},
        {{"step_id","move"},{"service","model"},{"devices",Json::array({"robot.arm"})},{"request",Json::object()}}
    })}};
    const auto result=expand_task_control(plan);
    CHECK(result["steps"][0]["requirements"]["uuid"]=="robot-node");
    CHECK_FALSE(result["steps"][0]["params"].contains("__devices"));
    CHECK(result["steps"][1]["params"]["__devices"]==Json::array({"robot.arm"}));
    plan["steps"][1]["requirements"]={{"uuid","other"}};
    CHECK_THROWS(expand_task_control(plan));
    plan["steps"][1].erase("requirements");plan["steps"][1]["target"]="other";
    CHECK_THROWS(expand_task_control(plan));
}

#include <r2r/collab/task_arbitration.hpp>
static Json arbitration_spec(const std::string& name) {
    return {{"id",name},{"lang","python"},{"supports_arbitration",true},{"arbitration_protocol","r2r.arbitration.v1"},
        {"supports_service",true},{"operation_protocol","r2r.operation.v1"},{"spec_declared",true},
        {"resumption",{{"checkpoint_version","1"},{"restartable",true}}}};
}
static Json arbitration_task() {
    return {{"arbitration",{{"primitive","R2R.Test.Rule"},{"event_sources",{"speech"}}}},
        {"event_sources",{{"speech",{{"kind","event"},{"binding","asr.final"}}}}},
        {"steps",Json::array({{{"step_id","drink"},{"on_intent",{"drink"}},
            {"steps",Json::array({{{"step_id","ask"},{"action","R2R.Test.Action"}}})}}})}};
}
TEST_CASE("Arbitration validation preserves the Task model and discovers optional capability", "[arbitration]") {
    auto task=arbitration_task();CHECK(has_arbitration(task));
    auto bp=arbitration_blueprint(task,arbitration_spec);
    CHECK(bp["scopes"]["task"]["groups"].contains("drink"));
    CHECK(bp["owners"][0]["params"]["__requires_arbitrate"]==true);
    CHECK_NOTHROW(expand_task_control(arbitration_validation_plan(bp)));
    SECTION("display name does not change intent identifiers or routing") {
        task["steps"][0]["name"]="饮品服务";
        auto named=arbitration_blueprint(task,arbitration_spec);
        CHECK(named["source"]["steps"][0]["name"]=="饮品服务");
        CHECK(named["scopes"]==bp["scopes"]);
        CHECK_NOTHROW(expand_task_control(arbitration_validation_plan(named)));
        task["steps"][0]["name"]=42;
        CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));
    }
    SECTION("boolean arbiter is rejected before normalization") {
        for (const auto value : {true, false}) {
            task["steps"][0]["arbiter"]=value;
            CHECK_THROWS_WITH(arbitration_blueprint(task,arbitration_spec),
                Catch::Matchers::Contains("arbiter must name a declared arbitrator"));
        }
    }
    SECTION("duplicate Intent binding") {task["steps"].push_back(task["steps"][0]);task["steps"][1]["step_id"]="second";CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));}
    SECTION("framework lifecycle source is reserved") {task["event_sources"]["__lifecycle"]={{"kind","event"},{"binding","forged"}};CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));}
    SECTION("unsupported source") {task["arbitration"]["event_sources"]={"missing"};CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));}
    SECTION("dual owner binding") {task["arbitration"]["service"]="brain";CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));}
    SECTION("metadata cannot masquerade as capability") {CHECK_THROWS(arbitration_blueprint(task,[](const auto&){return Json{{"lang","python"}};}));}
    SECTION("empty limits") {task["arbitration_limits"]={{"pending_events",0}};CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));}
    SECTION("misspelled configuration") {task["steps"][0]["resumme"]={{"mode","checkpoint"}};CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));}
    SECTION("bounded repeat") {task["steps"][0]["repeat"]={{"until",{{"from","steps.ask.result.ready"}}},{"wait_for","speech"},{"max_iterations",0}};CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));}
}
TEST_CASE("Resident arbitration retains ordinary primitive ports", "[arbitration][ports]") {
    auto binding=Json{{"primitive","R2R.Test.Rule"},{"params",{{"config",{{"threshold",2}}}}},
        {"inputs",{{"sensor","sensor_bus"}}},{"outputs",Json::array({{{"port","telemetry"},{"var","telemetry_bus"}}})},
        {"waits",{{"start","sensor.ready"}}},{"emits",{{"changed","brain.changed"}}}};
    auto plain=task_service_owner("brain",binding);
    auto task=arbitration_task();
    task["arbitration"]={{"service","brain"},{"event_sources",{"speech"}},
                         {"inputs",{{"text",{{"from","event.data.text"}}}}}};
    task["services"]={{"brain",binding}};
    for(const auto& language:{"python","cpp"}) {
        const auto bp=arbitration_blueprint(task,[&](const std::string& name){
            auto spec=arbitration_spec(name);spec["lang"]=language;return spec;
        });
        REQUIRE(bp["owners"].size()==1);
        const auto owner=bp["owners"][0];
        for(const auto* field:{"inputs","outputs","waits","emits"})CHECK(owner[field]==plain[field]);
        CHECK(owner["params"]["config"]==plain["params"]["config"]);
        CHECK(owner["params"]["__requires_serve"]==true);
        CHECK(owner["params"]["__requires_arbitrate"]==true);
        CHECK(bp["scopes"]["task"]["arbitration"]["inputs"]==task["arbitration"]["inputs"]);
    }
    auto ordinary=Json{{"services",task["services"]},{"steps",Json::array({
        {{"step_id","call"},{"service","brain"},{"request",Json::object()}}})}};
    const auto expanded=expand_task_control(ordinary);
    CHECK(expanded["steps"][0]["inputs"]==plain["inputs"]);
    CHECK(expanded["steps"][0]["outputs"]==plain["outputs"]);
    CHECK(expanded["steps"][0]["emits"]==plain["emits"]);
    SECTION("invalid port mapping is rejected by both entry points") {
        for(const auto& invalid:Json::array({12,{{"sensor",3}},Json::array({{{"port","sensor"}}})})) {
            auto bad=binding;bad["inputs"]=invalid;
            CHECK_THROWS(task_service_owner("brain",bad));
            task["services"]["brain"]=bad;
            CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));
        }
    }
    SECTION("unknown settings and private runtime parameters remain forbidden") {
        auto bad=binding;bad["private_route"]=true;CHECK_THROWS(task_service_owner("brain",bad));
        bad=binding;bad["params"]["__tunnels"]=Json::object();CHECK_THROWS(task_service_owner("brain",bad));
    }
}

TEST_CASE("Arbitrator monitoring is a bounded internal event source", "[arbitration][monitor]") {
    auto lookup=[](const std::string& name) {
        auto spec=arbitration_spec(name.substr(0,name.find('@')));
        spec["version"]="1.0.0";
        spec["arbitration_protocol"]="r2r.arbitration.v2";
        spec["arbitration"]={{"monitor_protocol","r2r.arbitration.monitor.v1"}};
        return spec;
    };
    auto task=arbitration_task();
    task["arbitration"]["monitor"]={
        {"inputs",{{"front",{{"topic","camera/{session}/front"},{"type","sensor_msgs/msg/CompressedImage"}}}}},
        {"conditions",{{"visitor","A visitor is present"}}}};
    SECTION("generates one source and injects runtime configuration") {
        const auto bp=arbitration_blueprint(task,lookup);
        CHECK(bp["monitor_sources"]==Json::array({"monitor_task"}));
        CHECK(bp["sources"]["monitor_task"]["max_age_ms"]==2000);
        CHECK(bp["owners"][0]["params"]["__arbitration_monitor"]["source"]=="monitor_task");
        CHECK(bp["scopes"]["task"]["arbitration"]["event_sources"]==Json::array({"speech","monitor_task"}));
    }
    SECTION("requires a declared monitor implementation") {CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));}
    SECTION("rejects wildcard input") {
        task["arbitration"]["monitor"]["inputs"]["front"]["topic"]="camera/*";
        CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
    SECTION("rejects duplicate input topics") {
        task["arbitration"]["monitor"]["inputs"]["rear"]=task["arbitration"]["monitor"]["inputs"]["front"];
        CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
    SECTION("rejects invalid timing") {
        task["arbitration"]["monitor"]["interval_ms"]=0;
        CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
    SECTION("rejects unbounded input count") {
        for(int i=0;i<8;++i)task["arbitration"]["monitor"]["inputs"]["extra"+std::to_string(i)]=
            {{"topic","extra"+std::to_string(i)},{"type","std_msgs/msg/Bool"}};
        CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
    SECTION("rejects collision with a user event source") {
        task["event_sources"]["monitor_task"]={{"kind","event"},{"binding","forged"}};
        CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
    SECTION("internal sources count toward the total event source limit") {
        for(int i=0;i<63;++i)task["event_sources"]["extra"+std::to_string(i)]=
            {{"kind","event"},{"binding","extra"+std::to_string(i)}};
        CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
}
TEST_CASE("Arbitration decisions have a closed contract", "[arbitration]") {
    CHECK_NOTHROW(validate_arbitration_decision({{"kind","intent"},{"intent","drink"},{"slots",{{"beverage","water"}}}}));
    CHECK_NOTHROW(validate_arbitration_decision({{"kind","cancel"},{"target","activity_2"}}));
    CHECK_THROWS(validate_arbitration_decision({{"kind","intent"},{"intent","../wrong"}}));
    CHECK_THROWS(validate_arbitration_decision({{"kind","update"}}));
    CHECK_THROWS(validate_arbitration_decision({{"kind","unhandled"},{"action","move"}}));
}
TEST_CASE("Checkpoint and restart modes require actual recovery declarations", "[arbitration]") {
    auto task=arbitration_task();task["steps"][0]["resume"]={{"mode","checkpoint"}};
    CHECK_NOTHROW(arbitration_blueprint(task,arbitration_spec));
    CHECK_THROWS(arbitration_blueprint(task,[](const auto& name){auto spec=arbitration_spec(name);spec.erase("resumption");return spec;}));
    task["steps"][0]["resume"]["mode"]="restart_step";task["steps"][0]["steps"][0]["devices"]={"robot.arm"};
    CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));
}

#include <r2r/collab/task_composition.hpp>
#include <r2r/collab/task_data.hpp>
TEST_CASE("Composite services lower calls and preserve public result channels", "[task_control][composition]") {
    Json services={{"model",{{"primitive","R2R.Test.Model"}}},
        {"asr",{{"steps",Json::array({{{"step_id","infer"},{"service","model"},{"request",{{"audio",{{"from","request.audio"}}}}}}})},
            {"result",{{"text",{{"from","steps.infer.result.text"}}}}}}}};
    Json plan={{"services",services},{"steps",Json::array({{{"step_id","listen"},{"service","asr"},{"request",{{"audio","blob://test"}}}}})}};
    auto lowered=expand_task_control(plan);
    CHECK(lowered["steps"].size()==2);
    CHECK(lowered["steps"][1]["action"]=="R2R.Control.CompositeCall");
    CHECK(lowered["steps"][1]["params"]["__composition_id"]=="asr");
    CHECK(lowered["steps"][1]["params"]["request"]["audio"]=="blob://test");
    CHECK(lowered["steps"][0]["background"]==true);
    CHECK(expand_task_control(lowered)==lowered);
    CHECK(bind_task_value(Json{{"from","request.audio"}},Json{{"request",{{"audio",17}}}})==17);
    auto bad=plan;bad["services"]["asr"]["steps"][0]["service"]="asr";CHECK_THROWS(validate_task_compositions(bad));
    bad=plan;bad["services"]["asr"]["steps"][0]["service"]="missing";CHECK_THROWS(validate_task_compositions(bad));
    bad=plan;bad["steps"][0]["devices"]=Json::array({"robot.arm"});CHECK_THROWS(expand_task_control(bad));
    bad=plan;bad["services"]["asr"]["primitive"]="R2R.Test.Model";CHECK_THROWS(expand_task_control(bad));
}
TEST_CASE("Typed data sources normalize local components and reject invalid envelopes", "[task_control][composition]") {
    Json schema={{"type","object"},{"required",Json::array({"text"})},{"properties",{{"text",{{"type","string"}}}}},{"additionalProperties",false}};
    CHECK_NOTHROW(validate_data_schema(schema));
    CHECK_NOTHROW(validate_data_value(Json{{"text","hello"}},schema));
    CHECK_THROWS(validate_data_value(Json{{"text",4}},schema));
    CHECK_THROWS(validate_data_value(Json::object(),schema));
    CHECK_THROWS(validate_data_value(Json{{"text","hi"},{"other",1}},schema));
    CHECK_THROWS(validate_data_schema(Json{{"type","invalid"}}));
    CHECK_THROWS(validate_data_schema(Json{{"minimum",0}}));
    Json plan={{"data_sources",{{"speech",{{"schema",schema},{"delivery","event"}}}}},
        {"arbitration",{{"data_sources",{{"frame",{{"delivery","snapshot"},{"max_skew_ms",50}}}}},
            {"inputs",{{"image",{{"from","sources.frame.data.image"}}},{"text",{{"from","sources.speech.data.text"}}}}}}}};
    auto result=normalize_task_data(plan);
    CHECK(result["event_sources"].contains("speech"));
    CHECK(result["event_sources"].contains("arbitration_frame"));
    CHECK(result["arbitration"]["inputs"]["image"]["from"]=="sources.arbitration_frame.data.image");
    CHECK(result["arbitration"]["inputs"]["text"]["from"]=="sources.speech.data.text");
    CHECK(normalize_task_data(result)==result);
    auto bad=plan;bad["data_sources"]["speech"]["delivery"]="competing_queue";CHECK_THROWS(normalize_task_data(bad));
    bad=plan;bad["data_sources"]["speech"]["capacity"]=0;CHECK_THROWS(normalize_task_data(bad));
    plan["arbitration"]["data_sources"]["speech"]={{"delivery","latest"}};
    auto shadow=normalize_task_data(plan);
    CHECK(shadow["arbitration"]["inputs"]["text"]["from"]=="sources.arbitration_speech.data.text");
}
TEST_CASE("Event publications cannot create unbounded trigger cycles", "[task_control][composition]") {
    Json service={{"steps",Json::array({{{"step_id","s"},{"action","R2R.Test.Finite"}}})},{"result",Json::object()},
        {"on_event",{{"trigger","audio"},{"request",Json::object()}}},{"publish",{{"source","text"}}}};
    Json plan={{"event_sources",{{"audio",Json::object()},{"text",Json::object()}}},{"services",{{"a",service}}}};
    CHECK_NOTHROW(validate_task_compositions(plan));
    plan["services"]["b"]=service;plan["services"]["b"]["on_event"]["trigger"]="text";plan["services"]["b"]["publish"]["source"]="audio";
    CHECK_THROWS(validate_task_compositions(plan));
}

TEST_CASE("Composite input contracts validate before lowering and fill defaults", "[task_control][composition][request_contract]") {
    using namespace r2r::collab;
    auto plan=Json::parse(R"({"services":{"asr":{"request_schema":{"type":"object","required":["audio"],"additionalProperties":false,"properties":{"audio":{"type":"object"},"language":{"type":"string","default":"zh"}}},"steps":[{"step_id":"recognize","action":"R2R.Test.ASR","params":{"audio":{"from":"request.audio"}}}],"result":{"text":{"from":"steps.recognize.result.text"}}}},"steps":[{"step_id":"call","service":"asr","request":{"audio":{}}}]})");
    auto lowered=expand_task_composition(plan);
    CHECK(lowered["steps"][0]["params"]["request"]["language"]=="zh");
    auto bad=plan;bad["steps"][0]["request"]=Json::object();CHECK_THROWS(expand_task_composition(bad));
    bad=plan;bad["steps"][0]["request"]["audio"]=4;CHECK_THROWS(expand_task_composition(bad));
    bad=plan;bad["services"]["asr"]["request_schema"]["oneOf"]=Json::array();CHECK_THROWS(validate_task_compositions(bad));
    auto dynamic=plan;dynamic["steps"][0]["request"]["audio"]={{"from","steps.capture.result.audio"}};
    CHECK_NOTHROW(expand_task_composition(dynamic));
}

TEST_CASE("Graph migration materializes only legacy arbitration barriers", "[arbitration][graph_v2]") {
    auto source=arbitration_task();
    source["steps"][0]["steps"]=Json::parse(R"([
        {"step_id":"a","action":"R2R.Test.Action"},
        {"step_id":"b","action":"R2R.Test.Action"},
        {"step_id":"group","steps":[{"step_id":"inside","action":"R2R.Test.Action"}]},
        {"step_id":"after","action":"R2R.Test.Action","depends_on":{"or":["a","b"]}}
    ])");
    auto migrated=migrate_task_graph(source);
    CHECK_FALSE(source.contains("graph_version"));
    CHECK(migrated["graph_version"]==2);
    const auto& body=migrated["steps"][0]["steps"];
    CHECK_FALSE(body[0].contains("depends_on"));CHECK_FALSE(body[1].contains("depends_on"));
    CHECK(body[2]["depends_on"]==Json::array({"a.__settled__","b.__settled__"}));
    CHECK(body[3]["depends_on"]["and"][1]==Json::array({"group.__settled__"}));
    CHECK(migrate_task_graph(migrated)==migrated);
    CHECK_NOTHROW(arbitration_blueprint(migrated,arbitration_spec));
    for(const auto& version:{Json(0),Json(3),Json(true),Json("2")}) {
        auto bad=source;bad["graph_version"]=version;CHECK_THROWS(arbitration_blueprint(bad,arbitration_spec));CHECK_THROWS(migrate_task_graph(bad));
    }
}
TEST_CASE("Nested arbitration groups retain data and control contracts", "[arbitration][graph_v2]") {
    auto source=arbitration_task();source["graph_version"]=2;
    source["steps"][0]["steps"]=Json::parse(R"([
        {"step_id":"group","depends_on":"prepare","context":{"value":{"from":"steps.prepare.result.value"}},"result":{"value":{"from":"steps.inside.result.value"}},"steps":[{"step_id":"inside","action":"R2R.Test.Action"}]},
        {"step_id":"prepare","action":"R2R.Test.Action"}
    ])");
    const auto bp=arbitration_blueprint(source,arbitration_spec);
    const auto& proxy=bp["scopes"]["scope_1"]["body"][0];
    CHECK(proxy["depends_on"]=="prepare");
    CHECK(proxy["params"]["__projection"]["value"]["from"]=="steps.prepare.result.value");
    const auto plan=arbitration_validation_plan(bp);
    auto group=std::find_if(plan["steps"].begin(),plan["steps"].end(),[](const auto& step){return step.value("step_id",std::string())=="v_scope_1_group";});
    REQUIRE(group!=plan["steps"].end());CHECK((*group)["depends_on"]=="v_scope_1_prepare");
    CHECK_NOTHROW(expand_task_control(plan));
}
TEST_CASE("Finite graph v2 groups recursively share named result projections", "[task_control][graph_v2]") {
    const auto source=Json::parse(R"({"graph_version":2,"steps":[
        {"step_id":"outer","result":{"text":{"from":"steps.inner.result.text"}},"steps":[
          {"step_id":"inner","result":{"text":{"from":"steps.work.result.text"}},"steps":[{"step_id":"work","action":"R2R.Test.Action","params":{"text":"hello"}}]}
        ]},
        {"step_id":"after","action":"R2R.Test.Action","params":{"text":{"from":"steps.outer.result.text"}}}
    ]})");
    auto expanded=expand_dynamic_task(source);
    CHECK(expanded["steps"].size()==6);
    auto outer=std::find_if(expanded["steps"].begin(),expanded["steps"].end(),[](const auto& s){return s.value("step_id",std::string())=="outer";});
    REQUIRE(outer!=expanded["steps"].end());
    CHECK((*outer)["params"]["__projection"]["text"]["from"]=="steps.outer__1__inner.result.text");
    auto invalid=source;invalid["graph_version"]=true;CHECK_THROWS(expand_dynamic_task(invalid));
}

TEST_CASE("Core migration matches the shared Python and Studio corpus", "[arbitration][graph_v2]") {
    std::ifstream stream(std::filesystem::path(__FILE__).parent_path()/"fixtures/graph-migration.json");
    Json cases;stream>>cases;
    for(const auto& item:cases) {
        INFO(item["name"]);
        CHECK(migrate_task_graph(item["input"])==item["expected"]);
    }
}

TEST_CASE("Composite internal instances are isolated and initialized from args", "[task_control][composition]") {
    const auto lookup=[](const std::string& name)->Json {
        if(name=="R2R.Test.Finite")return {{"lang","python"},{"supports_service",false}};
        return {{"lang","python"},{"supports_service",true},{"request_schema",{{"type","object"}}},{"args",Json::array({{{"name","weights"}}})}};
    };
    auto plan=Json::parse(R"({"services":{"pipeline":{"steps":[
      {"step_id":"a","action":"R2R.Test.Model","params":{"weights":"v1","prompt":{"from":"request.text"}}},
      {"step_id":"group","steps":[{"step_id":"b","action":"R2R.Test.Model","params":{"weights":"v1"}},
        {"step_id":"once","action":"R2R.Test.Finite"}]}],"result":{}},
      "public_model":{"primitive":"R2R.Test.Model","params":{"weights":"v2"}}},
      "steps":[{"step_id":"call","service":"pipeline","request":{}}]})");
    plan["services"]["pipeline"]["steps"][0]["requires"] = {{"version", "1.0.0"}};
    const auto prepared=prepare_composition_instances(plan,lookup);
    CHECK(prepared["services"].size()==4);
    const auto& steps=prepared["services"]["pipeline"]["steps"];
    const auto a=steps[0]["service"].get<std::string>();
    const auto b=steps[1]["steps"][0]["service"].get<std::string>();
    CHECK(a!=b);
    CHECK(prepared["services"][a]["requires"] == Json{{"version", "1.0.0"}});
    CHECK_FALSE(steps[0].contains("requires"));
    CHECK_NOTHROW(validate_task_compositions(prepared));
    CHECK(prepared["services"][a]["params"]==Json{{"weights","v1"}});
    CHECK(steps[0]["request"]==Json{{"prompt",{{"from","request.text"}}}});
    CHECK(steps[1]["steps"][1]["action"]=="R2R.Test.Finite");
    CHECK(prepared["services"]["public_model"]==plan["services"]["public_model"]);
    CHECK(prepare_composition_instances(prepared,lookup)==prepared);
    CHECK(plan["services"].size()==2);
    auto bad=plan;bad["services"]["pipeline"]["steps"][0]["params"]["weights"]={{"from","request.weights"}};
    CHECK_THROWS(prepare_composition_instances(bad,lookup));
    bad=plan;bad["services"]["pipeline"]["steps"][0]["retry"]=2;
    CHECK_THROWS(prepare_composition_instances(bad,lookup));
    bad=plan;bad["services"][a]={{"primitive","R2R.Test.Model"}};
    CHECK_THROWS(prepare_composition_instances(bad,lookup));
    auto ordinary=Json{{"steps",plan["services"]["pipeline"]["steps"]}};
    CHECK(prepare_composition_instances(ordinary,lookup)==ordinary);
    // Legacy args have ambiguous meaning; leave their finite path intact.
    CHECK(prepare_composition_instances(plan,[](const std::string&)->Json {
        return {{"lang","python"},{"supports_service",true}};
    })==plan);
    bad=plan;bad["services"]["pipeline"]["steps"][0]["inputs"]={{"audio","wire"}};
    CHECK_THROWS(prepare_composition_instances(bad,lookup));
    bad=plan;bad["services"]["pipeline"]["steps"][0]["params"]["weights"]={{"from","input.weights"}};
    CHECK_NOTHROW(prepare_composition_instances(bad,lookup));

}
TEST_CASE("Invocation identity binds each leaf and preserves a parent batch", "[task_control][composition]") {
    TaskControl control([](auto&,auto&){},[](auto&){});
    control.register_step("s","a",Json::object());
    auto a=control.bind("s","a",{{"value",{{"from","invocation.batch_id"}}}});
    CHECK(a["value"]=="s/task");
    CHECK(a["__invocation"]["invocation_id"]=="s/a");
    auto b=control.bind("s","a",{{"__invocation",{{"parent_id","s/parent"},{"batch_id","s/batch"}}}});
    CHECK(b["__invocation"]==Json{{"invocation_id","s/a"},{"parent_id","s/parent"},{"batch_id","s/batch"}});
}


TEST_CASE("Finite group names leave execution and result bindings unchanged", "[task_control][graph_v2]") {
    Json task={{"graph_version",2},{"steps",Json::array({
        {{"step_id","phase"},{"steps",Json::array({{{"step_id","work"},{"action","R2R.Test.Action"}}})}}
    })}};
    const auto original=expand_dynamic_task(task);
    task["steps"][0]["name"]="处理访客请求";
    CHECK(expand_dynamic_task(task)==original);
    task["steps"][0]["name"]=42;
    CHECK_THROWS(expand_dynamic_task(task));
}

TEST_CASE("Display names survive service and source lowering without changing identifiers", "[task_control][composition][arbitration][identity]") {
    auto plan=arbitration_task();
    plan["arbitration"]["name"]="意图判断";
    plan["event_sources"]["speech"]["name"]="访客语音";
    plan["services"]={{"voice",{{"name","语音服务"},{"primitive","R2R.Test.Voice"}}}};
    plan["steps"][0]["steps"][0]={{"step_id","ask"},{"name","询问访客"},{"service","voice"},{"request",Json::object()}};
    auto bp=arbitration_blueprint(plan,arbitration_spec);
    CHECK(bp["scopes"]["task"]["groups"].contains("drink"));
    CHECK(bp["sources"]["speech"]["name"]=="访客语音");
    CHECK_NOTHROW(expand_task_control(arbitration_validation_plan(bp)));
    auto direct=Json{{"services",plan["services"]},{"steps",plan["steps"][0]["steps"]}};
    CHECK(expand_task_control(direct)["steps"][0]["name"]=="语音服务");
    auto bad=direct;bad["services"]["voice"]["name"]=42;CHECK_THROWS(expand_task_control(bad));
    auto composite=direct;composite["services"]["voice"]={{"name","语音处理流程"},{"steps",Json::array({{{"step_id","recognize"},{"action","R2R.Test.ASR"}}})},{"result",Json::object()}};
    CHECK_NOTHROW(expand_task_composition(composite));
    composite["services"]["voice"]["name"]=42;CHECK_THROWS(validate_task_compositions(composite));
    auto local=Json{{"data_sources",{{"audio",{{"name","音频输入"}}}}}};
    CHECK(normalize_task_data(local)["event_sources"]["audio"]["name"]=="音频输入");
    local["data_sources"]["audio"]["name"]=42;CHECK_THROWS(normalize_task_data(local));
    plan["arbitration"]["name"]=42;CHECK_THROWS(arbitration_blueprint(plan,arbitration_spec));
}
TEST_CASE("UUID-named nested data sources normalize to bounded stable identities", "[task_control][composition][identity]") {
    const std::string group="step_01234567-0123-4123-8123-012345678901";
    const std::string source="source_01234567-0123-4123-8123-012345678901";
    Json plan={{"steps",Json::array({{{"step_id",group},{"data_sources",{{source,{{"name","相机图像"}}}}},{"context",{{"image",{{"from","sources."+source+".data.image"}}}}},{"steps",Json::array()}}})}};
    const auto normalized=normalize_task_data(plan);
    REQUIRE(normalized["event_sources"].size()==1);
    const auto id=normalized["event_sources"].begin().key();
    CHECK(id.size()<=80);
    CHECK(normalized["steps"][0]["context"]["image"]["from"]=="sources."+id+".data.image");
    CHECK(normalize_task_data(plan)==normalized);
    CHECK(normalize_task_data(normalized)==normalized);
}

TEST_CASE("Resource restart withdraws service readiness until setup completes", "[task_control][restart]") {
    std::promise<void> dispatched;
    TaskControl control([&](const auto& topic,const auto&) {
        if(topic.find("/command/")!=std::string::npos)dispatched.set_value();
    },[](auto&){});
    Json params={{"service","microphone"},{"request",Json::object()},{"request_timeout_ms",1000}};
    control.register_step("s","microphone",{});control.register_step("s","inspect",params);
    Json ready={{"schema_version","r2r.operation.v1"},{"session_id","s"},{"service_id","microphone"},
                {"instance_id","same_epoch"},{"status","READY"}};
    control.service_event(ready);
    auto initializing=ready;initializing["status"]="INITIALIZING";control.service_event(initializing);
    auto observed=dispatched.get_future();
    auto run=std::async(std::launch::async,[&]{return control.run("R2R.Control.ServiceCall","s","inspect",params,cancel_flag());});
    CHECK(observed.wait_for(20ms)!=std::future_status::ready);
    control.service_event(ready);
    REQUIRE(observed.wait_for(200ms)==std::future_status::ready);
    auto result=ready;result["status"]="OPERATION_COMPLETED";result["request_id"]="inspect";
    result["operation_id"]="inspect";result["data"]={{"sample_rate",48000}};
    control.service_event(result);
    const auto outcome=run.get();CHECK(outcome.success);CHECK(outcome.data==Json{{"sample_rate",48000}});
}

TEST_CASE("Composite configuration stays in the owner initialization contract", "[task_control][composition][restart]") {
    const auto plan=Json::parse(R"({"services":{"audio":{"steps":[
        {"step_id":"capture","action":"R2R.Test.Capture","params":{"config":{"device_name":"usb:001"},"text":{"from":"request.text"}}}],
        "result":{}}},"steps":[{"step_id":"call","service":"audio","request":{"text":"hello"}}]})");
    auto prepared=prepare_composition_instances(plan,[](const std::string&)->Json {
        return {{"lang","python"},{"supports_service",true},{"args",Json::array()},
            {"config_schema",{{"type","object"}}},{"request_schema",{{"type","object"}}}};
    });
    const auto call=prepared["services"]["audio"]["steps"][0];
    const auto owner=call["service"].get<std::string>();
    CHECK(prepared["services"][owner]["params"]==Json{{"config",{{"device_name","usb:001"}}}});
    CHECK(call["request"]==Json{{"text",{{"from","request.text"}}}});
    CHECK_FALSE(call["request"].contains("config"));
}

TEST_CASE("Recursive flow boundaries use primitive input and result contracts", "[task_control][composition][graph_v2][flow_contract]") {
    const auto input=Json::parse(R"({"type":"object","required":["text"],"additionalProperties":false,"properties":{"text":{"type":"string"},"locale":{"type":"string","default":"zh"}}})");
    const auto channels=Json::parse(R"([{"name":"text","type":"string"}])");
    auto plan=Json::parse(R"({"graph_version":2,"steps":[{"step_id":"outer","context":{"text":"hello"},"steps":[{"step_id":"inner","context":{"text":{"from":"context.text"}},"steps":[{"step_id":"leaf","action":"R2R.Test.Action","params":{"text":{"from":"context.text"}}}],"result":{"text":{"from":"steps.leaf.result.text"}}}],"result":{"text":{"from":"steps.inner.result.text"}}}]})");
    plan["steps"][0]["request_schema"]=input;plan["steps"][0]["result_channels"]=channels;
    plan["steps"][0]["steps"][0]["request_schema"]=input;plan["steps"][0]["steps"][0]["result_channels"]=channels;
    auto expanded=expand_dynamic_task(plan);
    CHECK(expanded["steps"][0]["params"]["__projection"]["locale"]=="zh");
    auto endpoint=expanded["steps"].back()["params"];
    CHECK(endpoint["__result_channels"]==channels);
    CHECK(endpoint["__flow_members"].back()=="outer__1__inner");
    auto invalid=plan;invalid["steps"][0]["request_schema"]["properties"]["__private"]={{"type","string"}};CHECK_THROWS(expand_dynamic_task(invalid));
    invalid=plan;invalid["steps"][0]["context"]["text"]=17;CHECK_THROWS(expand_dynamic_task(invalid));
    invalid=plan;invalid["steps"][0]["context"].erase("text");CHECK_THROWS(expand_dynamic_task(invalid));
    invalid=plan;invalid["steps"][0]["result"]["extra"]=true;CHECK_THROWS(expand_dynamic_task(invalid));
    invalid=plan;invalid["steps"][0]["result"]=Json::object();CHECK_THROWS(expand_dynamic_task(invalid));

    TaskControl control([](auto&,auto&){},[](auto&){});control.register_step("s","source",{});
    control.record_result("s","source",{{"text",17}});
    Json dynamic={{"__projection",{{"text",{{"from","steps.source.result.text"}}}}},{"__projection_schema",input}};
    CHECK_THROWS(control.bind("s","entry",dynamic));
    dynamic.erase("__projection_schema");dynamic["__result_channels"]=channels;
    CHECK_THROWS(control.bind("s","exit",dynamic));
    dynamic["__projection"]["text"]="hello";
    CHECK(control.bind("s","exit",dynamic)["__projection"]==Json{{"text","hello"}});
}

TEST_CASE("Composite output contracts reject mismatched projection channels", "[task_control][composition][flow_contract]") {
    auto plan=Json::parse(R"({"graph_version":2,"services":{"normalize":{"request_schema":{"type":"object","properties":{"text":{"type":"string"}},"required":["text"]},"result_channels":[{"name":"text","type":"string"}],"steps":[{"step_id":"leaf","action":"R2R.Test.Action","params":{"text":{"from":"request.text"}}}],"result":{"text":{"from":"steps.leaf.result.text"}}}},"steps":[{"step_id":"call","service":"normalize","request":{"text":"hello"}}]})");
    auto lowered=expand_task_composition(plan);
    CHECK(lowered["steps"][0]["params"]["__flow_interface"]["kind"]=="composition");
    CHECK(lowered["steps"][0]["params"]["__flow_interface"]["result_channels"]==plan["services"]["normalize"]["result_channels"]);
    auto bad=plan;bad["services"]["normalize"]["result"]["unexpected"]=true;CHECK_THROWS(expand_task_composition(bad));
    bad=plan;bad["services"]["normalize"]["result_channels"][0]["type"]="imaginary";CHECK_THROWS(expand_task_composition(bad));
}

TEST_CASE("Group public result can forward a normalized input", "[task_control][graph_v2][flow_contract]") {
    const auto source=Json::parse(R"({"graph_version":2,"steps":[{"step_id":"group","request_schema":{"type":"object","properties":{"text":{"type":"string","default":"hello"}}},"context":{},"steps":[{"step_id":"work","action":"R2R.Test.Action"}],"result":{"text":{"from":"context.text"}},"result_channels":[{"name":"text","type":"string"}]}]})");
    const auto expanded=expand_dynamic_task(source);
    CHECK(expanded["steps"].back()["params"]["__projection"]["text"]["from"]=="steps.group__1__enter.result.text");
}

TEST_CASE("Arbitration contracts expose normalized slots and stable definition paths", "[arbitration]") {
    auto task=arbitration_task();
    task["steps"][0]["description"]="准备饮品";
    task["steps"][0]["slots"]["beverage"]={{"type","string"},{"description","饮品类型"}};
    task["steps"][0]["slots"]["beverage"]["default"]="water";
    auto bp=arbitration_blueprint(task,arbitration_spec);
    const auto contract=bp["contracts"]["task"];
    CHECK(contract["scope_path"]=="/task");
    CHECK(contract["parent_scope_path"].is_null());
    CHECK(contract["intents"]["drink"]["description"]=="准备饮品");
    auto schema=contract["intents"]["drink"]["slots_schema"];
    CHECK(schema["properties"]["beverage"]["default"]=="water");
    CHECK(r2r::core::normalize_request_value(Json::object(),schema)["beverage"]=="water");
    auto payload=contract;payload.erase("contract_sha256");
    CHECK(arbitration_contract_digest(payload)==contract["contract_sha256"]);
    auto changed=task;changed["steps"][0]["slots"]["beverage"]["schema"]={{"type","number"}};
    CHECK_THROWS(arbitration_blueprint(changed,arbitration_spec));
    changed=task;changed["steps"][0]["slots"]["beverage"]["default"]=false;
    CHECK_THROWS(arbitration_blueprint(changed,arbitration_spec));
    changed=task;changed["steps"][0]["slots"]["count"]={{"type","integer"},{"schema",{{"minimum",1}}}};
    auto constrained=arbitration_blueprint(changed,arbitration_spec)["contracts"]["task"]["intents"]["drink"]["slots_schema"];
    CHECK_THROWS(r2r::core::normalize_request_value(Json{{"count",0}},constrained));
    changed["steps"].insert(changed["steps"].begin(),Json{{"step_id","ordinary"},{"action","R2R.Test.Action"}});
    auto reordered=arbitration_blueprint(changed,arbitration_spec);
    CHECK(reordered["contracts"]["task"]["intents"]["drink"]["scope_path"]==contract["intents"]["drink"]["scope_path"]);
}
TEST_CASE("Arbitration contract binding identifies exact releases and nested service dependencies", "[arbitration]") {
    auto task=arbitration_task();
    auto lookup=[](const std::string& name) {
        auto spec=arbitration_spec(name);spec["version"]="2.3.4";
        spec["summary"]="public capability";spec["execution"]={{"idempotent",false}};
        spec["script_path"]="/private/local/path";return spec;
    };
    auto contract=arbitration_blueprint(task,lookup)["contracts"]["task"];
    const auto binding=contract["intents"]["drink"]["bindings"][0];
    CHECK(binding["primitive_reference"]=="R2R.Test.Action@2.3.4");
    CHECK(binding["resolved"]==true);
    CHECK(binding["execution"]["idempotent"]==false);
    CHECK_FALSE(binding.contains("script_path"));
    CHECK(arbitration_contract_digest(Json{{"a",1},{"中","文"}})=="0ef39b2cbdb80147e050ece2cf1c46c8ba7926128fa5027842617c9f1cd5ea15");
}

TEST_CASE("Arbitration canonical digest agrees across Python and Native numeric encodings", "[arbitration]") {
    std::ifstream input(std::filesystem::path(__FILE__).parent_path()/"fixtures/arbitration-digests.json");
    REQUIRE(input.good());auto fixtures=Json::parse(input);
    for(const auto& item:fixtures)CHECK(arbitration_contract_digest(item["value"])==item["sha256"]);
}

TEST_CASE("Task inline model selects and configures the standard arbitrator", "[arbitration][model]") {
    auto task=arbitration_task();
    task["arbitration"].erase("primitive");
    task["arbitration"]["model"]={{"endpoint","http://localhost/v1/chat/completions"},
        {"model","test-vlm"},{"api_key_env","MODEL_SECRET"},{"stream",true}};
    auto lookup=[](const std::string& name) {
        auto spec=arbitration_spec(name.substr(0,name.find('@')));spec["version"]="0.1.0";
        spec["arbitration_protocol"]="r2r.arbitration.v2";return spec;
    };
    const auto bp=arbitration_blueprint(task,lookup);
    CHECK(bp["owners"][0]["action"]=="R2R.Core.ConversationalArbiter@0.1.0");
    CHECK(bp["owners"][0]["params"]["model"]==task["arbitration"]["model"]);
    CHECK(bp["contracts"].dump().find("MODEL_SECRET")==std::string::npos);
    auto bad=task;bad["arbitration"]["model"]["api_key"]="must-not-be-inline";
    CHECK_THROWS(arbitration_blueprint(bad,lookup));
    bad=task;bad["arbitration"]["params"]["profile"]="legacy";
    CHECK_THROWS(arbitration_blueprint(bad,lookup));
    bad=task;bad["arbitration"]["service"]="brain";
    CHECK_THROWS(arbitration_blueprint(bad,lookup));
    bad=task;bad["arbitration"]["primitive"]="R2R.Test.Rule";
    CHECK_THROWS(arbitration_blueprint(bad,lookup));
}

TEST_CASE("Compact arbitration configuration preserves explicit routing", "[arbitration][authoring]") {
    auto lookup=[](const std::string& name) {
        auto spec=arbitration_spec(name.substr(0,name.find('@')));
        spec["version"]="1.0.0";spec["arbitration_protocol"]="r2r.arbitration.v2";
        return spec;
    };
    auto task=arbitration_task();
    task["event_sources"]["speech"]=Json::object();
    task["arbitration"].erase("event_sources");
    task["steps"][0]["on_intent"]=true;
    const auto bp=arbitration_blueprint(task,lookup);
    CHECK(bp["sources"]["speech"]["kind"]=="event");
    CHECK(bp["sources"]["speech"]["binding"]=="speech");
    CHECK(bp["scopes"]["task"]["arbitration"]["event_sources"]==Json::array({"speech"}));
    CHECK(bp["contracts"]["task"]["intents"].contains("drink"));
    CHECK_FALSE(bp["scopes"]["task"]["arbitration"].contains("inputs"));
    SECTION("explicit empty list disables external events") {
        task["arbitration"]["event_sources"]=Json::array();
        CHECK(arbitration_blueprint(task,lookup)["scopes"]["task"]["arbitration"]["event_sources"].empty());
    }
    SECTION("snapshots are not inferred as event triggers") {
        task["event_sources"]["camera"]={{"delivery","latest"}};
        CHECK(arbitration_blueprint(task,lookup)["scopes"]["task"]["arbitration"]["event_sources"]==Json::array({"speech"}));
    }
    SECTION("multiple arbiters keep explicit per-scope routing") {
        task["steps"][0]["arbitration"]={{"primitive","R2R.Test.Rule"},{"event_sources",{"speech"}}};
        auto multi=arbitration_blueprint(task,lookup);
        CHECK(multi["scopes"]["task"]["arbitration"].value("event_sources",Json::array()).empty());
        CHECK(multi["scopes"]["scope_1"]["arbitration"]["event_sources"]==Json::array({"speech"}));
    }
    SECTION("legacy v1 routing is unchanged") {
        CHECK(arbitration_blueprint(task,arbitration_spec)["scopes"]["task"]["arbitration"].value("event_sources",Json::array()).empty());
    }
    SECTION("transport bindings are not inferred for streams") {
        task["event_sources"]["speech"]={{"kind","pubsub"}};
        CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
}

TEST_CASE("Model settings stay in arbitration when binding an existing service", "[arbitration][authoring]") {
    auto lookup=[](const std::string& name) {
        auto spec=arbitration_spec(name.substr(0,name.find('@')));
        spec["version"]="1.0.0";spec["arbitration_protocol"]="r2r.arbitration.v2";
        spec["arbitration"]={{"model_config",true}};return spec;
    };
    auto task=arbitration_task();
    task["services"]={{"brain",{{"primitive","R2R.Test.Model"},{"outputs",{{"telemetry","bus"}}}}}};
    const Json model={{"endpoint","http://localhost/v1/chat/completions"},{"model","test"}};
    task["arbitration"]={{"service","brain"},{"model",model}};
    auto bp=arbitration_blueprint(task,lookup);
    REQUIRE(bp["owners"].size()==1);
    CHECK(bp["owners"][0]["params"]["model"]==model);
    CHECK(bp["owners"][0]["outputs"]==task["services"]["brain"]["outputs"]);
    CHECK_FALSE(task["services"]["brain"].contains("params"));
    SECTION("conflicting legacy model settings are rejected") {
        task["services"]["brain"]["params"]["profile"]="old";
        CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
    SECTION("shared scopes can use the same model but not different models") {
        task["steps"][0]["arbitration"]={{"service","brain"},{"model",model}};
        CHECK_NOTHROW(arbitration_blueprint(task,lookup));
        task["steps"][0]["arbitration"]["model"]["model"]="other";
        CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
    SECTION("capability is checked before dispatch") {
        CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));
    }
}

TEST_CASE("Legacy arbitration preparation has actionable diagnostics", "[arbitration][authoring]") {
    auto task=arbitration_task();
    CHECK(arbitration_authoring_issues(task).empty());
    task["arbitration"]["inputs"]={{"text",{{"from","event.data.text"}}}};
    task["steps"][0]["arbitration"]={{"steps",Json::array()}};
    const auto before=task;
    const auto issues=arbitration_authoring_issues(task);
    REQUIRE(issues.size()==2);
    CHECK(issues[0]["code"]=="legacy-arbitration-preparation");
    CHECK(issues[0]["field"]=="arbitration.inputs");
    CHECK(issues[1]["field"]=="steps[0].arbitration.steps");
    CHECK(task==before);
}

TEST_CASE("Peer arbitrators own disjoint Intent contracts in one execution scope", "[arbitration][peers]") {
    auto lookup=[](const std::string& ref) {
        auto spec=arbitration_spec(ref.substr(0,ref.find('@')));
        spec["version"]="1.0.0";spec["arbitration_protocol"]="r2r.arbitration.v2";
        spec["arbitration"]={{"model_config",true}};return spec;
    };
    auto task=arbitration_task();task["graph_version"]=2;
    const auto binding=task["arbitration"];task.erase("arbitration");
    task["event_sources"]["operator"]={{"kind","event"},{"binding","operator"}};
    task["arbitrators"]={{"reception",binding},{"operator",{{"primitive","R2R.Test.Rule"},{"event_sources",{"operator"}}}}};
    task["steps"][0]["arbiter"]="reception";
    auto other=task["steps"][0];other["step_id"]="inspect";other["on_intent"]={"inspect"};other["arbiter"]="operator";task["steps"].push_back(other);
    auto before=task;
    const auto bp=arbitration_blueprint(task,lookup);
    const auto a=bp["scopes"]["task"]["arbiters"]["reception"].get<std::string>();
    const auto b=bp["scopes"]["task"]["arbiters"]["operator"].get<std::string>();
    CHECK(a!=b);
    CHECK(bp["scopes"][a]["execution_scope"]=="task");
    CHECK(bp["scopes"][b]["execution_scope"]=="task");
    CHECK(bp["scopes"][a]["groups"].contains("drink"));
    CHECK_FALSE(bp["scopes"][a]["groups"].contains("inspect"));
    CHECK(bp["contracts"][a]["scope_path"]=="/task/arbitrators/reception");
    CHECK(bp["contracts"][a]["intents"]["drink"]["scope_path"]=="/task/steps/drink");
    CHECK(bp["contracts"][b]["intents"].size()==1);
    CHECK(bp["contracts"]["task"]["intents"].size()==2);
    CHECK(bp["scopes"][bp["scopes"][a]["groups"]["drink"].get<std::string>()]["parent"]=="task");
    CHECK(task==before);
    CHECK(has_arbitration(task));
    SECTION("offline Python stubs defer lifecycle checks") {
        auto offline=[](const std::string& ref) {
            return Json{{"id",ref},{"lang","python"},{"spec_declared",false}};
        };
        CHECK_NOTHROW(arbitration_blueprint(task,offline));
        auto declared=[](const std::string& ref) {
            return Json{{"id",ref},{"lang","python"},{"spec_declared",true}};
        };
        CHECK_THROWS(arbitration_blueprint(task,declared));
        CHECK_THROWS(arbitration_blueprint(task,arbitration_spec));
    }
    SECTION("unknown or missing selector is rejected") {
        task["steps"][0]["arbiter"]="typo";CHECK_THROWS(arbitration_blueprint(task,lookup));
        task["steps"][0].erase("arbiter");CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
    SECTION("singular and plural bindings cannot be mixed") {
        task["arbitration"]=binding;CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
    SECTION("overlapping sources require explicit priorities") {
        task["arbitrators"]["operator"]["event_sources"]={"speech"};
        CHECK_THROWS(arbitration_blueprint(task,lookup));
        task["arbitrators"]["operator"]["priority"]=10;
        CHECK_NOTHROW(arbitration_blueprint(task,lookup));
    }
    SECTION("inline model is lowered in each named binding") {
        task["arbitrators"]["reception"]={{"model",{{"endpoint","http://localhost/chat"},{"model","test"}}},{"event_sources",{"speech"}}};
        CHECK_NOTHROW(arbitration_blueprint(task,lookup));
    }
    SECTION("local peers do not require a dummy root arbitrator") {
        auto local=Json{{"step_id","floor"},{"arbitrators",task["arbitrators"]},{"steps",task["steps"]}};
        task.erase("arbitrators");task["steps"]=Json::array({local});
        const auto nested=arbitration_blueprint(task,lookup);
        CHECK_FALSE(nested["scopes"]["task"].contains("arbitration"));
        CHECK(nested["contracts"]["scope_1_arb_0"]["scope_path"]=="/task/steps/floor/arbitrators/operator");
        CHECK(nested["scopes"]["scope_1_arb_0"]["execution_scope"]=="scope_1");
    }
    SECTION("old graph semantics require explicit migration") {
        task.erase("graph_version");CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
}

TEST_CASE("External IO is declared once on data sources and intent leaves expand", "[task_data][public_io]") {
    Json plan={{"graph_version",2},{"arbitrators",{{"front",Json::object()},{"guide",Json::object()}}},
        {"data_sources",{
            {"speech",{{"type","r2r_msgs/msg/Prompt"},{"external","input"},{"target","arbitrators.front"}}},
            {"output",{{"type","r2r_msgs/msg/Json"},{"external","output"},{"target","arbitration"}}},
            {"samples",{{"kind","stream"},{"type","std_msgs/msg/String"},{"external","duplex"}}}}},
        {"steps",Json::array({{{"step_id","drink"},{"arbiter","front"},{"service","robot"},{"request",{{"drink",{{"from","context.intent.slots.drink"}}}}},{"slots",{{"drink",{{"type","string"},{"required",true}}}}}}})}};
    const auto normalized=normalize_task_data(plan);
    CHECK(normalized["__io"]["inputs"].size()==2);
    CHECK(normalized["__io"]["outputs"].size()==2);
    CHECK(normalized["arbitrators"]["front"]["event_sources"]==Json::array({"speech"}));
    CHECK_FALSE(normalized["arbitrators"]["guide"].contains("event_sources"));
    CHECK(normalized["steps"][0]["on_intent"]==Json::array({"drink"}));
    CHECK(normalized["steps"][0]["steps"][0]["service"]=="robot");
    CHECK(normalized["steps"][0]["steps"][0]["request"]["drink"]["from"]=="context.intent.slots.drink");
    CHECK(normalize_task_data(normalized)==normalized);
    auto bad=plan;bad["data_sources"]["speech"]["target"]="arbitrators.missing";CHECK_THROWS(normalize_task_data(bad));
    bad=plan;bad["data_sources"]["samples"]["external"]="anything";CHECK_THROWS(normalize_task_data(bad));
    bad=plan;bad["data_sources"]["samples"]["target"]="arbitration";CHECK_THROWS(normalize_task_data(bad));
    bad=plan;bad["data_sources"]["speech"].erase("type");CHECK_THROWS(normalize_task_data(bad));
    Json single={{"arbitration",Json::object()},{"steps",Json::array({{{"step_id","say"},{"arbiter",true},{"action","R2R.Test.Say"}}})}};
    CHECK_THROWS(normalize_task_data(single));
    single["arbitrators"]={{"speech",single["arbitration"]}};
    single.erase("arbitration");single["steps"][0]["arbiter"]="speech";
    CHECK(normalize_task_data(single)["steps"][0]["on_intent"]==Json::array({"say"}));
}

TEST_CASE("Compact references preserve payload types and legacy envelope access", "[task_control][compact_reference]") {
    Json roots={{"input",{{"count",7},{"items",Json::array({1,2})}}},
        {"sources",{{"speech",{{"timestamp_ms",123},{"data",{{"text","hello"},{"data","business field"}}}}}}}};
    CHECK(bind_task_value("${input.count}",roots)==7);
    CHECK(bind_task_value("${input.items}",roots)==Json::array({1,2}));
    CHECK(bind_task_value("${data_sources.speech.text}",roots)=="hello");
    CHECK(bind_task_value("${data_sources.speech.data}",roots)=="business field");
    CHECK(bind_task_value("${data_sources.speech}",roots)==roots["sources"]["speech"]["data"]);
    CHECK(bind_task_value("${sources.speech.timestamp_ms}",roots)==123);
    CHECK(bind_task_value(Json{{"from","data_sources.speech.text"}},roots)=="hello");
    CHECK(bind_task_value("$${input.count}",roots)=="${input.count}");
    CHECK(bind_task_value("prefix ${input.count}",roots)=="prefix ${input.count}");
    CHECK_THROWS(bind_task_value("${input.missing}",roots));
    CHECK_THROWS(bind_task_value("${input..count}",roots));
    CHECK_THROWS(bind_task_value("${input.count",roots));
    CHECK_THROWS(bind_task_value("${input.count}suffix",roots));
    CHECK_THROWS(bind_task_value("${unknown.value}",roots));
    const auto compiled=normalize_task_bindings(Json{{"request","${data_sources.speech}"}});
    CHECK(compiled["request"]==Json{{"from","sources.speech.data"}});
    CHECK(normalize_task_bindings(compiled)==compiled);
}
TEST_CASE("Compact references infer dependencies and survive repeated phase namespaces", "[task_control][compact_reference]") {
    Json plan={{"graph_version",2},{"steps",Json::array({
        {{"step_id","phase"},{"repeat",2},{"steps",Json::array({
            {{"step_id","capture"},{"action","R2R.Test.Capture"}},
            {{"step_id","consume"},{"action","R2R.Test.Consume"},
             {"params",{{"image","${steps.capture.result.front_image}"}}}}
        })}}
    })}};
    auto expanded=expand_task_control(plan);
    CHECK(expanded["steps"][2]["params"]["image"]["from"]=="steps.phase__1__capture.result.front_image");
    CHECK(expanded["steps"][6]["params"]["image"]["from"]=="steps.phase__2__capture.result.front_image");
    CHECK(expand_task_control(expanded)==expanded);
    Json call={{"steps",Json::array({{{"step_id","owner"},{"action","R2R.Test.Model"}},
        {{"step_id","call"},{"service","owner"},{"request","${input.command}"}}})}};
    CHECK(expand_task_control(call)["steps"][1]["params"]["request"]==Json{{"from","input.command"}});
}

TEST_CASE("Compact source bindings retain scopes and default event requests", "[task_control][compact_reference]") {
    auto plan=Json::parse(R"({"graph_version":2,"services":{"echo":{"on_event":{"trigger":"command"},"steps":[{"step_id":"call","action":"R2R.Test.Call","params":{"text":"${request.text}"}}],"result":{"text":"${steps.call.result.text}"}}},"data_sources":{"command":{"type":"r2r_msgs/msg/Prompt","external":"input"}},"steps":[{"step_id":"group","data_sources":{"camera":{}},"context":{"image":"${data_sources.camera.image}"},"steps":[{"step_id":"work","action":"R2R.Test.Call"}]}]})");
    plan["arbitration"]={{"primitive","R2R.Test.Arbiter"}};
    const auto normalized=normalize_task_data(plan);
    CHECK(normalized["services"]["echo"]["on_event"]["request"]==Json{{"from","event.data"}});
    CHECK(normalized["steps"][0]["context"]["image"]["from"]=="sources.group_group_camera.data.image");
    CHECK(normalized["services"]["echo"]["steps"][0]["params"]["text"]["from"]=="request.text");
    CHECK(normalize_task_data(normalized)==normalized);
    plan["steps"][0]["context"]["image"]="${data_sources.missing.image}";
    CHECK_THROWS(normalize_task_data(plan));
}
TEST_CASE("Service event source inference requires one event request source", "[task_control][compact_reference]") {
    auto plan=Json::parse(R"({
        "data_sources":{"command":{},"context":{"delivery":"snapshot"},"frames":{"kind":"stream"}},
        "services":{"camera":{"primitive":"R2R.Test.Camera","on_event":{"request":{"present":"${data_sources.command.data}","tag":["${data_sources.command.tag}"]}}}}
    })");
    const auto normalized=normalize_task_data(plan);
    CHECK(normalized["services"]["camera"]["on_event"]["trigger"]=="command");
    CHECK(normalize_task_data(normalized)==normalized);
    validate_task_compositions(normalized);
    auto& trigger=plan["services"]["camera"]["on_event"];
    trigger["request"]["extra"]="${data_sources.context.value}";
    CHECK_THROWS_WITH(normalize_task_data(plan),Catch::Contains("exactly one event data source"));
    trigger["source"]="command";
    CHECK_THROWS_WITH(normalize_task_data(plan),Catch::Contains("use on_event.trigger"));
    trigger.erase("source");
    trigger["trigger"]="command";
    CHECK(normalize_task_data(plan)["services"]["camera"]["on_event"]["trigger"]=="command");
    trigger.erase("trigger");
    trigger["request"]={{"present",true}};
    CHECK_THROWS_WITH(normalize_task_data(plan),Catch::Contains("exactly one event data source"));
    trigger["request"]={{"present","${data_sources.context.value}"}};
    CHECK(normalize_task_data(plan)["services"]["camera"]["on_event"]["trigger"]=="context");
    trigger["request"]={{"present","${data_sources.frames.data}"}};
    CHECK_THROWS_WITH(normalize_task_data(plan),Catch::Contains("cannot infer trigger"));
    plan["data_sources"]["frames"]={{"kind","stream"},{"external","input"},{"type","std_msgs/msg/Bool"}};
    CHECK_THROWS_WITH(normalize_task_data(plan),Catch::Contains("cannot infer trigger"));
    trigger["request"]="${data_sources.command}";
    CHECK(normalize_task_data(plan)["services"]["camera"]["on_event"]["trigger"]=="command");
}
TEST_CASE("Service trigger trees validate sources and preserve request message shapes", "[task_control][compact_reference]") {
    auto plan=Json::parse(R"({
        "data_sources":{"doorbell":{"type":"std_msgs/msg/Bool"},"badge":{"type":"std_msgs/msg/String"},"speech":{"type":"r2r_msgs/msg/Prompt"}},
        "services":{"greet":{"primitive":"R2R.Test.Greet","on_event":{
            "trigger":{"and":["doorbell",{"or":["badge","speech"]}]},
            "request":{"pressed":"${data_sources.doorbell}","label":{"from":"data_sources.badge"},"prompt":"${data_sources.speech}"}
        }}}
    })");
    auto normalized=normalize_task_data(plan);
    CHECK_NOTHROW(validate_task_compositions(normalized));
    const auto& request=normalized["services"]["greet"]["on_event"]["request"];
    CHECK(request==Json::parse(R"({"pressed":{"from":"sources.doorbell.data.data"},"label":{"from":"sources.badge.data.data"},"prompt":{"from":"sources.speech.data"}})"));
    auto& on_event=plan["services"]["greet"]["on_event"];
    on_event["request"]="${data_sources.doorbell}";
    CHECK(normalize_task_data(plan)["services"]["greet"]["on_event"]["request"]==Json{{"from","sources.doorbell.data"}});
    on_event["source"]="doorbell";
    CHECK_THROWS_WITH(normalize_task_data(plan),Catch::Contains("use on_event.trigger"));
    on_event.erase("source");
    plan["services"]["greet"]["publish"]={{"source","badge"}};
    CHECK_THROWS_WITH(validate_task_compositions(normalize_task_data(plan)),Catch::Contains("event publication cycle"));
    plan["services"]["greet"].erase("publish");
    on_event["trigger"]["and"][1]["or"][1]="missing";
    CHECK_THROWS_WITH(validate_task_compositions(normalize_task_data(plan)),Catch::Contains("unknown on_event.trigger source missing"));
    for(const auto& invalid:{Json{{"and",Json::array()}},Json{{"not","doorbell"}},Json::array({"doorbell"}),Json(nullptr)}) {
        on_event["trigger"]=invalid;
        CHECK_THROWS_WITH(validate_task_compositions(normalize_task_data(plan)),Catch::Contains("on_event.trigger"));
    }
}
TEST_CASE("Nested service triggers use scoped source names", "[task_control][compact_reference]") {
    auto plan=Json::parse(R"({"services":{"flow":{"data_sources":{"a":{},"b":{}},"services":{"leaf":{"primitive":"R2R.Test.Leaf","on_event":{"trigger":{"and":["a",{"or":["b","a"]}]}}}},"steps":[{"step_id":"call","service":"leaf"}],"result":{}}},"steps":[]})");
    const auto normalized=normalize_task_data(plan);
    CHECK(normalize_task_data(normalized)==normalized);
    const auto& rule=normalized["services"]["flow"]["services"]["leaf"]["on_event"]["trigger"];
    CHECK(rule==Json::parse(R"({"and":["service_flow_a",{"or":["service_flow_b","service_flow_a"]}]})"));
}
TEST_CASE("Compact whole requests defer schema validation until binding", "[task_control][compact_reference]") {
    const auto plan=Json::parse(R"({"graph_version":2,"services":{"echo":{"request_schema":{"type":"object","properties":{"count":{"type":"integer"}},"required":["count"],"additionalProperties":false},"steps":[{"step_id":"call","action":"R2R.Test.Call","params":{"count":"${request.count}"}}],"result":{"count":"${steps.call.result.count}"}}},"steps":[{"step_id":"invoke","service":"echo","request":"${input.command}"}]})");
    const auto expanded=expand_task_composition(plan);
    const auto binding=expanded["steps"][0]["params"]["request"];
    CHECK(binding==Json{{"from","input.command"}});
    CHECK(bind_task_value(binding,Json{{"input",{{"command",{{"count",2}}}}}})==Json{{"count",2}});
    auto escaped=expand_dynamic_task(Json::parse(R"({"steps":[{"step_id":"literal","action":"R2R.Test.Call","params":{"text":"$${input.name}"}}]})"));
    CHECK(escaped["steps"][0]["params"]["__dynamic_task"]==true);
    CHECK(bind_task_value(escaped["steps"][0]["params"]["text"],Json::object())=="${input.name}");
}

TEST_CASE("Compact service intents inherit the exact request contract", "[arbitration][request_schema]") {
    Json schema={{"type","object"},{"properties",{{"beverage",{{"type","string"},{"enum",{"water","coffee"}}}},
        {"quantity",{{"type","integer"},{"minimum",1},{"maximum",3},{"default",1}}},
        {"note",{{"type","string"},{"maxLength",64}}}}},{"required",{"beverage"}},{"additionalProperties",false}};
    auto lookup=[&](const std::string& name) {
        auto spec=arbitration_spec(name);
        if(name=="R2R.Test.Drinks@1.0.0")spec["request_schema"]=schema;
        return spec;
    };
    auto task=arbitration_task();task["graph_version"]=2;
    task["services"]={{"drinks",{{"primitive","R2R.Test.Drinks@1.0.0"}}}};
    task["steps"]=Json::array({{{"step_id","drink"},{"on_intent",true},{"service","drinks"}}});
    const auto original=task;
    SECTION("inferred schema and whole request binding preserve optional fields") {
        const auto bp=arbitration_blueprint(task,lookup);
        CHECK(task==original);
        CHECK(bp["contracts"]["task"]["intents"]["drink"]["slots_schema"]==schema);
        const auto key=bp["scopes"]["task"]["groups"]["drink"].get<std::string>();
        CHECK(bp["scopes"][key]["slots_schema"]==schema);
        CHECK(bp["scopes"][key]["body"][0]["request"]==Json{{"from","context.intent.slots"}});
        CHECK_FALSE(bp["source"]["steps"][0].contains("slots"));
    }
    SECTION("explicit requests are not inferred or replaced") {
        task["steps"][0]["request"]={{"beverage","water"}};
        const auto bp=arbitration_blueprint(task,lookup);
        CHECK(bp["contracts"]["task"]["intents"]["drink"]["slots_schema"]==Json{{"type","object"}});
        CHECK(bp["source"]["steps"][0]["steps"][0]["request"]["beverage"]=="water");
    }
    SECTION("explicit slots preserve legacy authoring semantics") {
        task["steps"][0]["slots"]={{"beverage",{{"type","string"},{"required",true}}}};
        auto bp=arbitration_blueprint(task,lookup);
        CHECK(bp["contracts"]["task"]["intents"]["drink"]["slots_schema"]==arbitration_slots_schema(task["steps"][0]["slots"]));
    }
    SECTION("open schemas retain their additional field policy") {
        schema["additionalProperties"]=true;
        auto bp=arbitration_blueprint(task,lookup);
        CHECK(bp["contracts"]["task"]["intents"]["drink"]["slots_schema"]==schema);
    }
    SECTION("composed services expose their declared public request contract") {
        task["services"]["drinks"]={{"request_schema",schema},{"result",Json::object()},{"steps",Json::array({{{"step_id","run"},{"action","R2R.Test.Action"}}})}};
        CHECK(arbitration_blueprint(task,lookup)["contracts"]["task"]["intents"]["drink"]["slots_schema"]==schema);
    }
    SECTION("invalid inferred schemas fail at compile time") {
        schema["properties"]["quantity"]["minimum"]="one";
        CHECK_THROWS(arbitration_blueprint(task,lookup));
    }
}

TEST_CASE("Service failures preserve request diagnostics and release admission", "[task_control][request_schema]") {
    TaskControl control([&](const auto& topic,const auto& request) {
        if(topic.find("/command/")==std::string::npos)return;
        auto response=request;
        response["status"]=request["request_id"]=="invalid"?"OPERATION_FAILED":"OPERATION_COMPLETED";
        response["message"]=request["request_id"]=="invalid"?"request.beverage: value outside enum":"OK";
        response["data"]=Json::object();
        control.service_event(response);
    },[](auto&){});
    for(const auto* id:{"drinks","invalid","next"})control.register_step("s",id,{});
    control.service_event({{"schema_version","r2r.operation.v1"},{"session_id","s"},{"service_id","drinks"},{"instance_id","epoch"},{"status","READY"}});
    const Json params={{"service","drinks"},{"request",Json::object()},{"request_timeout_ms",100}};
    const auto failed=control.run("R2R.Control.ServiceCall","s","invalid",params,cancel_flag());
    CHECK_FALSE(failed.success);
    CHECK(failed.message.find("request.beverage: value outside enum")!=std::string::npos);
    CHECK(control.run("R2R.Control.ServiceCall","s","next",params,cancel_flag()).success);
}

TEST_CASE("Harness capability contracts match the SDK fixture", "[task_control][harness]") {
    std::ifstream input(std::filesystem::path(__FILE__).parent_path()/"fixtures/capability_contract.json");
    REQUIRE(input.good());Json fixture;input>>fixture;
    CHECK(primitive_capability_contract(fixture["spec"])==fixture["expected"]);
    auto spec=fixture["spec"];spec["script_path"]="/different/install/path.py";
    CHECK(primitive_capability_contract(spec)==fixture["expected"]);
    spec["execution"]["interruptible"]=false;
    CHECK(primitive_capability_contract(spec)["contract_sha256"]!=fixture["expected"]["contract_sha256"]);
    spec["spec_declared"]=false;CHECK_THROWS(primitive_capability_contract(spec));
}


namespace {
struct LockedArbitrationCatalog {
    r2r::core::PrimitiveCatalog catalog;
    explicit LockedArbitrationCatalog(bool service) {
        auto declarations = Json::array();
        for (const auto* id : {"R2R.Test.Rule", "R2R.Test.Action"}) {
            for (const auto* version : {"1.0.0", "2.0.0"}) {
                auto spec = arbitration_spec(id);
                spec["version"] = version;
                spec["author"] = "tests";
                spec["summary"] = std::string("release ") + version;
                spec["args"] = Json::array();
                spec["inputs"] = Json::array();
                spec["outputs"] = Json::array();
                spec["waits"] = Json::array();
                spec["emits"] = Json::array();
                spec["supports_service"] = service;
                spec["arbitration_protocol"] = std::string(version) == "2.0.0"
                    ? "r2r.arbitration.v2" : "r2r.arbitration.v1";
                declarations.push_back(spec);
            }
        }
        catalog.load_offline_contracts(declarations);
    }
    Json lookup(const std::string& reference) {
        const auto spec = catalog.describe(reference);
        return spec ? spec->to_json() : Json();
    }
    Json lock(const std::string& id) {
        return {{"version", "2.0.0"}, {"contract", lookup(id + "@2.0.0")}};
    }
};
}

TEST_CASE("Arbitration resident owners retain complete primitive and service locks",
          "[task_control][arbitration][contracts][versions]") {
    for (const bool service : {false, true}) {
        DYNAMIC_SECTION("supports_service = " << service) {
            LockedArbitrationCatalog f(service);
            const auto lookup = [&](const std::string& reference) { return f.lookup(reference); };
            const auto required = f.lock("R2R.Test.Rule");
            auto task = arbitration_task();
            task["graph_version"] = 2;
            task["arbitration"]["requires"] = required;

            SECTION("top-level primitive") {}
            SECTION("named primitive") {
                task["arbitrators"] = {{"rules", task["arbitration"]}};
                task.erase("arbitration");
                task["steps"][0]["arbiter"] = "rules";
            }
            SECTION("local primitive without a root arbitrator") {
                task["steps"] = Json::array({{{"step_id", "phase"},
                    {"arbitration", task["arbitration"]}, {"steps", task["steps"]}}});
                task.erase("arbitration");
            }
            SECTION("service binding owns the lock") {
                task["services"] = {{"brain", {{"primitive", "R2R.Test.Rule"}, {"requires", required}}}};
                task["arbitration"] = {{"service", "brain"}, {"event_sources", {"speech"}}};
                CHECK(task_service_owner("brain", task["services"]["brain"])["requires"] == required);
            }

            const auto bp = arbitration_blueprint(task, lookup);
            REQUIRE(bp["owners"].size() == 1);
            const auto& owner = bp["owners"][0];
            REQUIRE(owner.contains("requires"));
            CHECK(owner["requires"] == required);
            CHECK(owner["action"] == "R2R.Test.Rule@2.0.0");
            CHECK(owner["params"]["__requires_arbitrate"] == true);
            CHECK(owner["params"]["__arbitration_protocol"] == "r2r.arbitration.v2");
            CHECK(owner["params"]["__requires_serve"] == service);
            CHECK(owner["params"]["__arbitration_only"] == !service);

            const auto execution = expand_task_control(arbitration_validation_plan(bp));
            REQUIRE(execution["steps"][0]["requires"] == required);
            CHECK_NOTHROW(validate_task_services(execution, lookup));
            const auto selected = f.catalog.describe(owner["action"].get<std::string>());
            REQUIRE(selected);
            CHECK_NOTHROW(r2r::core::validate_primitive_lock(*selected, execution["steps"][0]["requires"]));
            auto stale = execution["steps"][0]["requires"];
            stale["contract"]["summary"] = "obsolete owner contract";
            CHECK_THROWS_WITH(r2r::core::validate_primitive_lock(*selected, stale),
                              Catch::Matchers::Contains("primitive-contract-mismatch"));
            stale = execution["steps"][0]["requires"];
            stale["version"] = "1.0.0";
            CHECK_THROWS_WITH(r2r::core::validate_primitive_lock(*selected, stale),
                              Catch::Matchers::Contains("primitive-version-mismatch"));
        }
    }
}

TEST_CASE("Arbitration intent capabilities select the locked step and service release",
          "[task_control][arbitration][contracts][versions]") {
    LockedArbitrationCatalog f(true);
    const auto lookup = [&](const std::string& reference) { return f.lookup(reference); };
    auto task = arbitration_task();
    task["graph_version"] = 2;
    task["arbitration"]["requires"] = f.lock("R2R.Test.Rule");
    SECTION("v2 discovery selects the pinned contracts") {}
    SECTION("v1 arbitration selects requires without the v2 pinning pass") {
        task["arbitration"]["requires"] = {{"version", "1.0.0"},
            {"contract", f.lookup("R2R.Test.Rule@1.0.0")}};
    }
    const auto required = f.lock("R2R.Test.Action");
    task["steps"][0]["steps"][0]["requires"] = required;
    task["services"] = {{"worker", {{"primitive", "R2R.Test.Action"}, {"requires", required}}}};
    task["steps"][0]["steps"].push_back({{"step_id", "serve"}, {"service", "worker"}, {"request", Json::object()}});

    const auto bp = arbitration_blueprint(task, lookup);
    const auto& bindings = bp["contracts"]["task"]["intents"]["drink"]["bindings"];
    REQUIRE(bindings.size() == 2);
    for (const auto& binding : bindings) {
        CHECK(binding["primitive_reference"] == "R2R.Test.Action@2.0.0");
        CHECK(binding["version"] == "2.0.0");
        CHECK(binding["summary"] == "release 2.0.0");
        CHECK(binding["requires"] == required);
    }
    const auto execution = expand_task_control(arbitration_validation_plan(bp));
    bool found_worker = false;
    for (const auto& owner : execution["steps"]) {
        if (owner["step_id"] != "worker") continue;
        found_worker = true;
        CHECK(owner["requires"] == required);
    }
    REQUIRE(found_worker);
    CHECK_NOTHROW(validate_task_services(execution, lookup));
}

TEST_CASE("Automatic replica admission requires both declarations and compute-only calls", "[task_control][replicas]") {
    Json plan={{"services",{{"compute",{{"primitive","R2R.Test.Replicated"},{"scheduling",{{"enabled",true}}}}}}},
        {"steps",Json::array({{{"step_id","call"},{"service","compute"},{"affinity_key","arm"},{"request",Json::object()}}})}};
    Json spec={{"id","R2R.Test.Replicated"},{"lang","python"},{"spec_declared",true},
        {"supports_service",true},{"execution",{{"side_effects",Json::array()}}},
        {"scheduling",{{"replica_safe",true},{"routing_mode","affinity"},{"ram_mb",32},{"max_replicas",2},
            {"stateful_handoff",true},{"state_format","state.v1"}}}};
    auto prepare=[&](Json input) {
        auto expanded=expand_task_control(input);
        prepare_replica_services(expanded,[&](const auto&){return spec;});
        return expanded;
    };
    auto expanded=prepare(plan);
    CHECK(expanded["steps"][0]["params"]["__replica_policy"]["contract"]==spec);
    SECTION("metadata alone preserves explicit service behavior") {
        plan["services"]["compute"].erase("scheduling");
        CHECK_FALSE(prepare(plan)["steps"][0]["params"].contains("__replica_policy"));
    }
    SECTION("author opt-in is required") {spec["scheduling"]["replica_safe"]=false;CHECK_THROWS(prepare(plan));}
    SECTION("stateful calls require a partition key") {plan["steps"][0].erase("affinity_key");CHECK_THROWS(prepare(plan));}
    SECTION("effects prevent automatic cloning") {spec["execution"]["side_effects"]={"external_write"};CHECK_THROWS(prepare(plan));}
    SECTION("bound Streams need their own ownership") {spec["outputs"]=Json::array({{{"name","image"},{"type","object"}}});CHECK_THROWS(prepare(plan));}
    SECTION("resident footprint and pool size are bounded") {spec["scheduling"]["max_replicas"]=9;CHECK_THROWS(prepare(plan));}
    SECTION("device grants cannot bypass the compute contract") {
        expanded["steps"][1]["params"]["__devices"]=Json::array({"arm"});
        CHECK_THROWS(prepare_replica_services(expanded,[&](const auto&){return spec;}));
    }
}

TEST_CASE("Cycle targets validate scope, Stream boundaries and correlation keys", "[task_control][replicas]") {
    Json plan={{"services",{{"vla",{{"primitive","R2R.Test.StreamVLA"},{"scheduling",{{"enabled",true}}},
        {"inputs",{{"frames","frames_bus"}}},{"outputs",{{"actions","actions_bus"}}}}}}},
        {"steps",Json::array({
            {{"step_id","camera"},{"action","R2R.Test.Camera"},{"outputs",{{"frames","frames_bus"}}}},
            {{"step_id","sink"},{"action","R2R.Test.Sink"},{"inputs",{{"actions","actions_bus"}}}},
            {{"step_id","activate"},{"service","vla"},{"request",Json::object()}}})},
        {"cycle_targets",Json::array({{{"id","loop"},{"steps",{"camera","vla"}},
            {"input","camera.frames"},{"output","vla.actions"},{"correlation_key","json.sample_id"},
            {"period_ms",200},{"target_miss_rate",.05}}})}};
    const Json frame={{"name","frames"},{"method","stream"},{"type","r2r_msgs/msg/Json"}};
    const Json action={{"name","actions"},{"method","stream"},{"type","r2r_msgs/msg/Json"}};
    bool port_processing = false;
    auto lookup=[&](const std::string& name) -> Json {
        if(name=="R2R.Test.Camera")return {{"outputs",Json::array({frame})}};
        if(name=="R2R.Test.Sink")return {{"inputs",Json::array({action})}};
        Json spec={{"id","R2R.Test.StreamVLA"},{"spec_declared",true},{"lang","python"},{"supports_service",true},{"execution",{{"side_effects",Json::array()}}},
            {"inputs",Json::array({frame})},{"outputs",Json::array({action})},
            {"scheduling",{{"replica_safe",true},{"ram_mb",32},{"max_replicas",2},
                {"stream",{{"input_mode","partitioned"},{"partition_key","json.sample_id"},{"output_mode","ordered"}}}}}};
        if (port_processing) spec["scheduling"]["stream"]["processing"] = "one_to_one";
        return spec;
    };
    auto prepare=[&] {
        auto expanded=expand_task_control(plan);
        prepare_replica_services(expanded,lookup);
        return expanded;
    };
    auto& target=plan["cycle_targets"][0];
    SECTION("port processing binds one source even without cycle targets") {
        port_processing = true;
        plan.erase("cycle_targets");
        CHECK_NOTHROW(prepare());
        auto camera = plan["steps"][0];
        camera["step_id"] = "second_camera";
        plan["steps"].push_back(camera);
        CHECK_THROWS_WITH(prepare(), "Stream processing input requires exactly one upstream producer: vla.frames");
        plan["services"]["vla"]["inputs"]["frames"] = "missing_bus";
        CHECK_THROWS_WITH(prepare(), "Stream processing input requires exactly one upstream producer: vla.frames");
    }
    SECTION("task scheduling does not expose primitive method names") {
        plan["services"]["vla"]["scheduling"]["stage"]="infer";
        CHECK_THROWS_WITH(prepare(), "service scheduling must be {enabled: true}; replica placement is managed for the whole primitive");
    }
    SECTION("group target is carried into the selected service policy") {
        auto result=prepare();
        CHECK(result["steps"][0]["params"]["__replica_policy"]["cycle_targets"][0]==target);
    }
    SECTION("single service targets use local timing") {
        target={{"id","local"},{"steps",{"vla"}},{"period_ms",100}};
        CHECK_NOTHROW(prepare());
    }
    SECTION("groups require explicit boundaries") {target.erase("input");CHECK_THROWS(prepare());}
    SECTION("duplicate members are rejected") {target["steps"]={"vla","vla"};CHECK_THROWS(prepare());}
    SECTION("unknown members are rejected") {target["steps"]={"unknown","vla"};CHECK_THROWS(prepare());}
    SECTION("boundaries must be declared Stream outputs") {target["input"]="camera.unknown";CHECK_THROWS(prepare());}
    SECTION("correlation paths are validated") {target["correlation_key"]="json..id";CHECK_THROWS(prepare());}
    SECTION("period must be finite") {target["period_ms"]=std::numeric_limits<double>::infinity();CHECK_THROWS(prepare());}
    SECTION("miss tolerance is bounded") {target["target_miss_rate"]=1.1;CHECK_THROWS(prepare());}
    SECTION("targets require an enabled replica service") {plan["services"]["vla"].erase("scheduling");CHECK_THROWS(prepare());}
}

TEST_CASE("Replica stage admission selects primitive metadata without task method names", "[task_control][replicas]") {
    Json plan={{"services",{{"segment",{{"primitive","R2R.Test.Segment"},{"scheduling",{{"enabled",true}}},
        {"inputs",{{"frames","frames_bus"}}},{"outputs",{{"mask","masks_bus"},{"rendered","rendered_bus"}}}}}}},
        {"steps",Json::array({{{"step_id","call"},{"service","segment"},{"request",Json::object()}}})}};
    Json stage={{"inputs",{"frames"}},{"outputs",{"mask"}},{"correlation_key","json.sample_id"}};
    Json spec={{"id","R2R.Test.Segment"},{"lang","python"},{"spec_declared",true},{"supports_service",true},
        {"execution",{{"side_effects",Json::array()}}},
        {"inputs",Json::array({{{"name","frames"},{"method","stream"},{"type","r2r_msgs/msg/Json"}}})},
        {"outputs",Json::array({{{"name","mask"},{"method","stream"},{"type","r2r_msgs/msg/Json"}},
                               {{"name","rendered"},{"method","stream"},{"type","r2r_msgs/msg/Json"}}})},
        {"scheduling",{{"replica_safe",true},{"ram_mb",32},{"max_replicas",3},
            {"stream",{{"input_mode","partitioned"},{"output_mode","ordered"},{"partition_key","json.sample_id"}}}}},
        {"extensions",{{"r2r.replica_stages",{{"infer",stage}}}}}};
    auto prepare=[&] {
        auto expanded=expand_task_control(plan);
        prepare_replica_services(expanded,[&](const auto&){return spec;});
        return expanded;
    };
    SECTION("one stage is inferred and preserves named completion outputs") {
        const auto expanded=prepare();
        const auto& params=expanded["steps"][0]["params"];
        CHECK(params["__replica_stage"]=="infer");
        CHECK(params["__replica_policy"]["contract"]["outputs"].size()==2);
        CHECK_FALSE(plan["services"]["segment"]["scheduling"].contains("stage"));
    }
    SECTION("ambiguous declarations require an unambiguous primitive contract") {
        spec["extensions"]["r2r.replica_stages"]["other"]=stage;
        CHECK_THROWS_WITH(prepare(),"scheduled stage maps require exactly one declared replica stage");
    }
    SECTION("stage ports must be declared Streams") {
        spec["extensions"]["r2r.replica_stages"]["infer"]["inputs"]={"missing"};
        CHECK_THROWS_WITH(prepare(),"replica stage references an undeclared Stream port");
    }
    SECTION("correlation must match the stream routing identity") {
        spec["extensions"]["r2r.replica_stages"]["infer"]["correlation_key"]="json.other";
        CHECK_THROWS_WITH(prepare(),"replica stage correlation_key must match Stream partition_key");
    }
    SECTION("stage maps require stateless computation") {
        spec["scheduling"]["stateful_handoff"]=true;
        spec["scheduling"]["state_format"]="state.v1";
        spec["scheduling"]["routing_mode"]="affinity";
        CHECK_THROWS_WITH(prepare(),"replica stage maps require stateless computation");
    }
}
