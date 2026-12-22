#include "catch.hpp"
#include "r2r/core/scheduling_contract.hpp"
#include "r2r/scheduling/capacity_ledger.hpp"
#include "r2r/scheduling/fast_router.hpp"
#include "r2r/scheduling/runtime_profiles.hpp"
#include "r2r/scheduling/stream_topology.hpp"
#include "r2r/hardware/resource_telemetry.hpp"
#include <future>
#include <thread>
#include <filesystem>
#include <limits>

using namespace r2r::scheduling;
using Json=nlohmann::json;

TEST_CASE("Scheduling metadata preserves legacy absence and validates defaults", "[scheduling]") {
    const auto contract=r2r::core::SchedulingContract::from_json(Json::object());
    CHECK(contract.min_replicas==1);CHECK(contract.max_replicas==3);
    CHECK_THROWS(r2r::core::SchedulingContract::from_json({{"min_replicas",4}}));
    CHECK_THROWS(r2r::core::SchedulingContract::from_json({{"deadline_ms",false}}));
    CHECK_THROWS(r2r::core::SchedulingContract::from_json({{"stateful_handoff",true}}));
    auto stream=r2r::core::SchedulingContract::from_json({{"replica_safe",true},{"stream",{
        {"input_mode","partitioned"},{"output_mode","ordered"},
        {"partition_key","json.sample_id"},{"processing","one_to_many"},{"retry_safe",true}}}});
    CHECK(stream.replica_safe);
    Json paced_spec={{"replica_safe",true},{"stream",{{"input_mode","partitioned"},
        {"output_mode","ordered"},{"partition_key","json.sample_id"},{"output_pacing","adaptive"}}}};
    CHECK(r2r::core::SchedulingContract::from_json(paced_spec).replica_safe);
    paced_spec["stream"]["output_mode"]="latest";
    CHECK_THROWS(r2r::core::SchedulingContract::from_json(paced_spec));
    paced_spec["stream"]["output_mode"]="ordered";
    paced_spec["stream"]["input_mode"]="broadcast";
    CHECK_THROWS(r2r::core::SchedulingContract::from_json(paced_spec));
    CHECK_THROWS(r2r::core::SchedulingContract::from_json({{"replica_safe",true},{"stream",{
        {"input_mode","broadcast"},{"output_mode","ordered"},
        {"partition_key","json.sample_id"},{"processing","one_to_one"}}}}));
    CHECK_THROWS(r2r::core::SchedulingContract::from_json({{"stream",{
        {"input_mode","partitioned"},{"output_mode","ordered"},
        {"partition_key","sample_id"},{"retry_safe",1}}}}));

}

TEST_CASE("Capacity reservations enforce both memories and stale revisions", "[scheduling]") {
    CapacityLedger ledger;ledger.configure("edge",{8000,4000},{1000,500});
    const auto revision=ledger.revision();
    REQUIRE(ledger.reserve("source","edge",{2000,2000},revision));
    CHECK_FALSE(ledger.reserve("stale","edge",{100,100},revision));
    CHECK_FALSE(ledger.reserve("target","edge",{2000,2000},ledger.revision()));
    CHECK_FALSE(ledger.reserve("ram-heavy","edge",{6000,100},ledger.revision()));
    CHECK(ledger.reserved("edge").vram_mb==2000);
    CHECK_THROWS(ledger.configure("edge",{8000,2000},{1000,500}));
    REQUIRE(ledger.release("source"));
    CHECK(ledger.reserve("target","edge",{2000,2000},ledger.revision()));
    CHECK_FALSE(ledger.release("source"));
}

TEST_CASE("Concurrent reservations cannot oversell one revision", "[scheduling]") {
    CapacityLedger ledger;ledger.configure("edge",{1000,1000},{0,0});
    const auto revision=ledger.revision();
    auto first=std::async(std::launch::async,[&]{return ledger.reserve("a","edge",{700,700},revision).has_value();});
    auto second=std::async(std::launch::async,[&]{return ledger.reserve("b","edge",{700,700},revision).has_value();});
    CHECK(int(first.get())+int(second.get())==1);
    CHECK(ledger.reserved("edge").vram_mb==700);
}

TEST_CASE("Fast routing respects contract, affinity and remaining deadlines", "[scheduling]") {
    std::vector<RouteCandidate> candidates={
        {"slow","vision@1",InstanceState::Ready,true,10,30,20},
        {"fast","vision@1",InstanceState::Ready,true,10,0,20},
        {"wrong-version","vision@2",InstanceState::Ready,true,0,0,1},
        {"forbidden","vision@1",InstanceState::Ready,false,0,0,1}};
    auto route=route_request("vision@1",std::nullopt,40,candidates);
    CHECK(route.instance_id=="fast");CHECK(route.completion_ms==30);CHECK_FALSE(route.deadline_risk);
    route=route_request("vision@1",std::string("slow"),40,candidates);
    CHECK(route.instance_id=="slow");CHECK(route.deadline_risk);CHECK(route.completion_ms==60);
    candidates[0].state=InstanceState::Draining;
    route=route_request("vision@1",std::string("slow"),40,candidates);
    CHECK(route.instance_id.empty());CHECK(route.reason=="AFFINITY_UNAVAILABLE");
    CHECK(route_request("vision@1",std::nullopt,0,candidates).reason=="DEADLINE_EXPIRED");
}

TEST_CASE("Online RLS learns contention and isolates primitive versions", "[scheduling]") {
    OnlineProfiler profiler(.98,1);
    profiler.anchor("vision@1",20);profiler.anchor("vision@2",40);
    Features features;features<<.5,.5,.3,1,0;
    const double before=profiler.predict("vision@1",features).mean_ms;
    for(int i=0;i<200;++i)profiler.observe("vision@1",features,40);
    auto prediction=profiler.predict("vision@1",features);
    CHECK(prediction.mean_ms>before);CHECK(prediction.mean_ms==Approx(40).epsilon(.03));
    CHECK(prediction.upper_ms>=prediction.mean_ms);CHECK(prediction.samples==200);
    CHECK(profiler.predict("vision@2",Features::Zero()).mean_ms==40);
    CHECK_THROWS(profiler.observe("vision@1",features,std::numeric_limits<double>::quiet_NaN()));
    CHECK_THROWS(OnlineProfiler(0,1));
}

TEST_CASE("Runtime profiles record worker receipts without business data", "[scheduling]") {
    RuntimeProfiles profiles;Features features;
    r2r::ResourceStatus status;status.cpu_usage=.4;status.vram_usage=.5;status.xpu_utilization["gpu0"]=.7;
    auto key=profiles.begin("vision@1","cuda",{{"version","1"}},status,features);
    CHECK(features[0]==Approx(.7));CHECK(features[2]==Approx(.4));
    CHECK(profiles.snapshot()["active"]==1);
    profiles.finish(key,features,25,true);
    auto report=profiles.snapshot();
    CHECK(report["active"]==0);CHECK(report["profiles"][0]["samples"]==1);
    CHECK(report["profiles"][0]["last_execution_ms"]==25);
    key=profiles.begin("vision@1","cuda",{{"version","1"}},status,features);
    profiles.finish(key,features,0,false);
    CHECK(profiles.snapshot()["profiles"][0]["failed_samples"]==1);
}

TEST_CASE("Resource wire schema keeps unknown and invalid telemetry explicit", "[scheduling]") {
    r2r::ResourceStatus unknown;
    auto wire=r2r::hardware::resource_telemetry_json(unknown);
    CHECK(wire["cpu_usage"].is_null());CHECK(wire["vram_usage"].is_null());
    CHECK_FALSE(r2r::hardware::resource_telemetry_from_json(Json()).cpu_measured);
    wire["cpu_usage"]=.5;wire["ram_usage"]=.4;wire["available_ram_mb"]=2000;
    wire["vram_usage"]=.2;wire["available_vram_mb"]=3000;
    wire["xpu_utilization"]={{"gpu0",.8},{"invalid",4}};
    auto decoded=r2r::hardware::resource_telemetry_from_json(wire);
    CHECK(decoded.cpu_measured);CHECK(decoded.cpu_usage==.5);
    CHECK(decoded.ram_measured);CHECK(decoded.vram_measured);CHECK(decoded.xpu_utilization.size()==1);
    wire["available_ram_mb"]=uint64_t(-1);wire["cpu_usage"]=-1;
    decoded=r2r::hardware::resource_telemetry_from_json(wire);
    CHECK_FALSE(decoded.cpu_measured);CHECK_FALSE(decoded.ram_measured);
}

#include "r2r/scheduling/placement_controller.hpp"
#include "r2r/scheduling/handoff.hpp"

TEST_CASE("Virtual queue debt persists until actual successful completions", "[scheduling]") {
    PlacementController controller;
    r2r::core::SchedulingContract contract;contract.target_miss_rate=.1;
    controller.observe("vision",contract,{10,4,8,2,true});
    CHECK(controller.queues("vision").violations==3);
    CHECK(controller.queues("vision").starvation==2);
    controller.observe("vision",contract,{0,0,8,1,true});
    CHECK(controller.queues("vision").violations==3);
    CHECK(controller.queues("vision").starvation==3);
    controller.observe("vision",contract,{10,0,2,1,false});
    CHECK(controller.queues("vision").violations==2);
    CHECK(controller.queues("vision").backlog==2);
    CHECK(controller.queues("vision").starvation==2);
    CHECK_THROWS(controller.observe("vision",contract,{1,2,0,1,false}));
}

TEST_CASE("Placement gates replica limits affinity cooldown and priority", "[scheduling]") {
    PlacementController controller;
    r2r::core::SchedulingContract contract;contract.priority_class="high";
    std::map<std::string,r2r::core::SchedulingContract> contracts{{"vision",contract}};
    controller.observe("vision",contract,{100,100,100,1,false});
    PlacementCandidate action;action.kind=PlacementKind::ScaleOut;action.service="vision";
    action.target_node="target";action.contract_eligible=true;action.capacity_safe=true;
    action.current_replicas=1;action.backlog_delta=-50;
    auto chosen=[&]{return controller.choose(contracts,{}, {action}).action.kind;};
    CHECK(chosen()==PlacementKind::ScaleOut);
    action.current_replicas=contract.max_replicas;CHECK(chosen()==PlacementKind::Keep);
    action.current_replicas=1;contracts["vision"].routing_mode="affinity";
    CHECK(chosen()==PlacementKind::Keep);
    action.kind=PlacementKind::Migrate;action.resident_s=20;
    contracts["vision"].stateful_handoff=true;
    CHECK(chosen()==PlacementKind::Keep);
    action.handoff_supported=true;CHECK(chosen()==PlacementKind::Migrate);
    action.kind=PlacementKind::ScaleIn;action.current_replicas=2;
    action.source_drained=true;action.idle_s=60;action.bound_streams=true;
    CHECK(chosen()==PlacementKind::Keep);
    action.bound_streams=false;contracts["vision"].preemptible=false;
    CHECK(chosen()==PlacementKind::Keep);
    contracts["vision"].preemptible=true;CHECK(chosen()==PlacementKind::ScaleIn);
    action.idle_s=1;CHECK(chosen()==PlacementKind::Keep);
    action.kind=PlacementKind::PreemptAndPlace;action.victims={"low"};
    std::map<std::string,Victim> victims{{"low",{"low",1,0,true}}};
    auto preempt=[&]{return controller.choose(contracts,victims,{action}).action.kind;};
    CHECK(preempt()==PlacementKind::PreemptAndPlace);
    victims["low"].weight=contract.weight();CHECK(preempt()==PlacementKind::Keep);
    victims["low"].weight=1;victims["low"].preemptible=false;CHECK(preempt()==PlacementKind::Keep);
    victims["low"].preemptible=true;action.capacity_safe=false;CHECK(preempt()==PlacementKind::Keep);
    action.capacity_safe=true;action.victims={"low","low"};CHECK(preempt()==PlacementKind::Keep);
}

TEST_CASE("Stateful handoff keeps source alive until matching target and drain acknowledgements", "[scheduling]") {
    CapacityLedger ledger;
    ledger.configure("a",{2000,2000},{0,0});ledger.configure("b",{2000,2000},{0,0});
    REQUIRE(ledger.reserve("source","a",{1000,1000},ledger.revision()));
    Handoff handoff(ledger,"source","target","b",{1000,1000},"contract@1",7,true);
    CHECK_FALSE(handoff.reserve(ledger.revision()-1));
    REQUIRE(handoff.reserve(ledger.revision()));handoff.warming();
    CHECK_THROWS(handoff.target_ready("contract@2",7));
    handoff.target_ready("contract@1",7);
    CHECK(handoff.phase()==HandoffPhase::Synchronizing);
    bool switched=false;
    auto swap=[&](const std::string& from,const std::string& to,uint64_t generation){
        CHECK(from=="source");CHECK(to=="target");CHECK(generation==7);switched=true;return true;};
    CHECK_THROWS(handoff.switch_traffic(swap));CHECK_FALSE(switched);
    CHECK_THROWS(handoff.state_imported("contract@1",6));
    handoff.state_imported("contract@1",7);handoff.switch_traffic(swap);
    CHECK(switched);CHECK(ledger.reserved("a").vram_mb==1000);
    CHECK_THROWS(handoff.rollback());
    handoff.draining();handoff.source_drained();
    CHECK(handoff.phase()==HandoffPhase::Complete);
    CHECK(ledger.reserved("a").vram_mb==0);CHECK(ledger.reserved("b").vram_mb==1000);
}

TEST_CASE("Failed handoff frees only target and rejects missing sources", "[scheduling]") {
    CapacityLedger ledger;ledger.configure("edge",{4000,4000},{0,0});
    Handoff missing(ledger,"missing","target","edge",{1000,1000},"c",0,false);
    CHECK_FALSE(missing.reserve(ledger.revision()));
    REQUIRE(ledger.reserve("source","edge",{1000,1000},ledger.revision()));
    {
        Handoff handoff(ledger,"source","target","edge",{1000,1000},"c",0,false);
        REQUIRE(handoff.reserve(ledger.revision()));handoff.warming();handoff.target_ready("c",0);
        CHECK_THROWS(handoff.switch_traffic([](const auto&,const auto&,auto){return false;}));
        CHECK(handoff.phase()==HandoffPhase::RollingBack);
        CHECK(ledger.reserved("edge").vram_mb==2000);
        handoff.target_stopped();
        CHECK(handoff.phase()==HandoffPhase::RolledBack);
    }
    CHECK(ledger.reserved("edge").vram_mb==1000);
    {
        Handoff abandoned(ledger,"source","target","edge",{1000,1000},"c",0,false);
        REQUIRE(abandoned.reserve(ledger.revision()));abandoned.warming();
    }
    CHECK(ledger.reserved("edge").vram_mb==2000);
    // Coordinator loss does not prove the Worker released its allocation.
    CHECK(ledger.release("target"));
    CHECK(ledger.reserved("edge").vram_mb==1000);
}

TEST_CASE("Idle observations keep RLS numerically stable across long runs", "[scheduling]") {
    OnlineProfiler profiler;
    for(int i=0;i<100000;++i)profiler.observe("idle",Features::Zero(),20);
    Features loaded=Features::Ones();
    REQUIRE_NOTHROW(profiler.observe("idle",loaded,30));
    auto prediction=profiler.predict("idle",loaded);
    CHECK(prediction.samples==100001);
    CHECK(std::isfinite(prediction.upper_ms));
    CHECK(prediction.upper_ms>=prediction.mean_ms);
    CHECK_THROWS(profiler.observe("idle",Features::Constant(1e100),30));
}

TEST_CASE("Profile pagination bounds diagnostics while retaining global active counts", "[scheduling]") {
    RuntimeProfiles profiles;Features features;r2r::ResourceStatus resources;
    for(const auto& name:{"a","b","c"})profiles.begin(name,"default",Json::object(),resources,features);
    auto page=profiles.snapshot(0,2);
    CHECK(page["active"]==3);CHECK(page["total"]==3);
    CHECK(page["profiles"].size()==2);CHECK(page["has_more"]==true);
    auto last=profiles.snapshot(page["next_offset"],2);
    CHECK(last["profiles"].size()==1);CHECK(last["has_more"]==false);
    CHECK(profiles.snapshot(100,2)["profiles"].empty());
    CHECK_THROWS(profiles.snapshot(0,0));CHECK_THROWS(profiles.snapshot(0,257));
}

#include "r2r/scheduling/replica_runtime.hpp"

namespace {
struct ReplicaFixture {
    ReplicaRuntime runtime;
    std::atomic<bool> reject_import{false},reject_export{false};
    std::atomic<int> imports{0};

    explicit ReplicaFixture(bool stateful=true) {
        runtime.set_lifecycle(
            [this](const auto&,const auto&,const auto& id,const auto&) {ready(id);return true;},
            [this](const auto& session,const auto& id) {runtime.lost(session,id);},
            [this](const auto&,const Json& command) {
                const auto operation=command.at("command").get<std::string>();
                if(operation=="import")++imports;
                const bool success=!(operation=="import" && reject_import) && !(operation=="export" && reject_export);
                runtime.state_event({{"schema_version","r2r.state.v1"},{"session_id","session"},
                    {"service_id",command.at("service_id")},{"instance_id",command.at("instance_id")},
                    {"correlation_id",command.at("correlation_id")},{"success",success},
                    {"error",success?"":"rejected"},{"data",operation=="export"?Json{{"count",42}}:Json::object()}});
            });
        runtime.configure("session","compute",{{"token","test-token"},{"scheduling",{
            {"routing_mode",stateful?"affinity":"pool"},{"stateful_handoff",stateful},
            {"state_model","partitioned"},{"state_format","counter.v1"},
            {"min_replicas",2},{"max_replicas",2}}}});
        ready("compute");runtime.tick();
    }
    void ready(const std::string& id) {
        runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","session"},
            {"service_id",id},{"instance_id",id+"-instance"},{"status","READY"}});
    }
    Json status() {return runtime.snapshot().at(0);}
    Json params(const std::string& key="arm",int timeout=2000) {
        return {{"service","compute"},{"affinity_key",key},{"request_timeout_ms",timeout}};
    }
    ReplicaRuntime::Result invoke(const std::string& step,const Json& p,const ReplicaRuntime::Run& run) {
        return runtime.invoke("session",step,p,std::make_shared<std::atomic<bool>>(false),run);
    }
};
}

TEST_CASE("Partition route switches only after acknowledged import", "[scheduling][replicas]") {
    ReplicaFixture fixture;
    REQUIRE(fixture.invoke("first",fixture.params(),[](const auto&){return ReplicaRuntime::Result::ok();}).success);
    const auto before=fixture.status();
    const auto owner=before["shards"][0]["owner"].get<std::string>();
    std::string target;
    for(const auto& member:before["members"])if(member["step_id"]!=owner)target=member["step_id"];
    fixture.reject_import=true;
    CHECK_THROWS(fixture.runtime.migrate("session","compute","arm",target));
    auto after=fixture.status();
    CHECK(after["shards"][0]["owner"]==owner);
    CHECK(after["shards"][0]["epoch"]==1);
    CHECK_FALSE(after["shards"][0]["busy"].get<bool>());
    CHECK_FALSE(after["shards"][0]["faulted"].get<bool>());
}

TEST_CASE("Lost idle partition owner restores acknowledged state before the next call", "[scheduling][replicas]") {
    ReplicaFixture fixture;
    REQUIRE(fixture.invoke("first",fixture.params(),[](const auto&){return ReplicaRuntime::Result::ok();}).success);
    auto before=fixture.status();
    fixture.runtime.lost("session",before["shards"][0]["owner"]);
    fixture.imports=0;
    bool restored=false;
    const auto result=fixture.invoke("second",fixture.params(),[&](const auto& routed){
        restored=fixture.imports>0 && routed["__replica_context"]["version"]==1 && routed["__replica_context"]["epoch"]==2;
        return ReplicaRuntime::Result::ok();
    });
    CHECK(result.success);CHECK(restored);
    CHECK(fixture.status()["shards"][0]["version"]==2);
}

TEST_CASE("Timed out waiter cannot release another request's partition", "[scheduling][replicas]") {
    ReplicaFixture fixture;
    std::promise<void> entered,release;
    auto gate=release.get_future().share();
    auto first=std::async(std::launch::async,[&] {
        return fixture.invoke("first",fixture.params(),[&](const auto&){entered.set_value();gate.wait();return ReplicaRuntime::Result::ok();});
    });
    entered.get_future().wait();
    const auto second=fixture.invoke("second",fixture.params("arm",50),[](const auto&){return ReplicaRuntime::Result::error("must not run");});
    const bool still_busy=fixture.status()["shards"][0]["busy"];
    // A different key can pass the blocked key and use the other replica.
    const auto independent=fixture.invoke("third",fixture.params("other"),[](const auto&){return ReplicaRuntime::Result::ok();});
    release.set_value();
    CHECK(first.get().success);CHECK_FALSE(second.success);CHECK(second.not_started);
    CHECK(still_busy);CHECK(independent.success);
}

TEST_CASE("Unacknowledged state after execution is fenced and never replayed", "[scheduling][replicas]") {
    ReplicaFixture fixture;fixture.reject_export=true;
    int executions=0;
    auto run=[&](const auto&){++executions;return ReplicaRuntime::Result::ok();};
    const auto first=fixture.invoke("first",fixture.params(),run);
    const auto second=fixture.invoke("second",fixture.params(),run);
    CHECK_FALSE(first.success);CHECK_FALSE(first.not_started);
    CHECK_FALSE(second.success);CHECK(second.not_started);CHECK(executions==1);
    CHECK(fixture.status()["shards"][0]["faulted"].get<bool>());
}


TEST_CASE("Stream topology elects a data-plane aggregator and versions channel generations", "[scheduling][stream]") {
    StreamTopology topology("r2r/test/session/service");
    topology.prepare("nodeA");
    auto route=topology.ready("nodeA");
    REQUIRE(route.aggregator=="nodeA");
    REQUIRE((route.instances==std::vector<std::string>{"nodeA"}));
    const auto first_input=topology.replica_input_topic("nodeA","frames");
    const auto ingress=topology.ingress_topic("frames");
    const auto egress=topology.egress_topic("command");

    topology.prepare("nodeB");
    route=topology.ready("nodeB");
    CHECK(route.aggregator=="nodeA");
    CHECK((route.instances==std::vector<std::string>{"nodeA","nodeB"}));
    CHECK(route.generation==2);
    const auto membership = route.instances;
    topology.route_compute_to("nodeB");
    route = topology.route();
    CHECK(route.generation == 3);
    CHECK(route.aggregator == "nodeA");
    CHECK(route.instances == membership);
    CHECK(topology.compute_target() == "nodeB");
    CHECK_THROWS(topology.route_compute_to("missing"));
    topology.route_compute_to("");
    route = topology.route();
    CHECK(route.generation == 4);
    CHECK(topology.compute_target().empty());
    CHECK(first_input!=topology.replica_input_topic("nodeA","frames"));
    CHECK(ingress==topology.ingress_topic("frames"));
    CHECK(egress==topology.egress_topic("command"));

    route=topology.begin_remove("nodeA");
    CHECK(route.aggregator=="nodeA");
    CHECK((route.instances==std::vector<std::string>{"nodeB"}));
    route=topology.remove_drained("nodeA");
    CHECK(route.aggregator=="nodeB");
    CHECK((route.instances==std::vector<std::string>{"nodeB"}));
}

TEST_CASE("Stream topology supports explicit broadcast and key-partition routing", "[scheduling][stream]") {
    const std::vector<std::string> workers={"nodeB","nodeA","nodeC"};
    CHECK((StreamTopology::select(StreamInputMode::Broadcast,"",workers)==
          std::vector<std::string>{"nodeA","nodeB","nodeC"}));
    CHECK(StreamTopology::select(StreamInputMode::Partitioned,"camera/front",workers).size()==1);
    CHECK_THROWS(StreamTopology::select(StreamInputMode::Partitioned,"",workers));
    CHECK(StreamTopology::select(StreamInputMode::Broadcast,"",{}).empty());
}

TEST_CASE("Stream cycle pressure expands only a committed pool with useful samples", "[scheduling][stream]") {
    ReplicaRuntime runtime;
    int launches=0;
    Json topology;
    runtime.set_lifecycle(
        [&](const auto&,const auto&,const auto&,const auto&){++launches;return true;},
        [](const auto&,const auto&){},
        [&](const auto&,const Json& message){topology=message;});
    runtime.configure("session","vla",{{"token","cycle-test"},{"scheduling",{
        {"min_replicas",1},{"max_replicas",2},{"stream",{{"queue_capacity",32}}}}},
        {"cycle_targets",Json::array({{{"id","loop"},{"period_ms",100},{"target_miss_rate",.1}}})}});
    int backlog=3, completed=3, samples=3, generation=1;
    double miss_rate=.5;
    auto heartbeat=[&] {
        runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","session"},
            {"service_id","vla"},{"instance_id","vla-instance"},{"status","READY"},
            {"stream_status",{{"protocol",2},{"generation",generation},{"pending",backlog},{"completed",completed},
                {"cycle_targets",Json::array({{{"id","loop"},{"samples",uint64_t(samples)},
                    {"miss_rate",miss_rate}}})}}}});
    };
    SECTION("misses below the allowed rate preserve one member") {miss_rate=.05;}
    SECTION("idle pools preserve one member even with old misses") {backlog=0;}
    SECTION("initial samples cannot trigger growth") {samples=2;}
    SECTION("uncommitted topology cannot trigger growth") {generation=0;}
    SECTION("no successful progress cannot trigger growth") {completed=0;}
    SECTION("misses and moderate backlog trigger growth before the fast threshold") {}
    SECTION("the fast backlog threshold works without a cycle violation") {backlog=16;miss_rate=0;}
    heartbeat();
    runtime.tick();
    const bool expected=generation>0 && completed>=3 &&
        (backlog>=16 || (backlog>1 && samples>=3 && miss_rate>.1));
    CHECK(launches==int(expected));
    runtime.tick();
    CHECK(launches==int(expected));
    if(expected)CHECK(runtime.snapshot()[0]["members"].size()==2);
}

TEST_CASE("Stream scale-in waits for committed topology and drain acknowledgement", "[scheduling][stream]") {
    ReplicaRuntime runtime;
    std::string replica, stopped;
    runtime.set_lifecycle(
        [&](const auto&,const auto&,const auto& id,const auto&){replica=id;return true;},
        [&](const auto&,const auto& id){stopped=id;},
        [](const auto&,const Json&){});
    bool old_misses=false;
    SECTION("normal idle pool") {}
    SECTION("historical cycle misses do not pin fully drained replicas") {old_misses=true;}
    runtime.configure("session","vla",{{"token","scale-in"},{"scheduling",{
        {"min_replicas",1},{"max_replicas",2},{"idle_timeout_ms",100},
        {"stream",{{"queue_capacity",32}}}}},
        {"cycle_targets",Json::array({{{"id","loop"},{"period_ms",100},{"target_miss_rate",.1}}})}});
    auto event=[&](const std::string& id,uint64_t generation,uint64_t drained,int backlog,int completed) {
        runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","session"},
            {"service_id",id},{"instance_id",id+"-instance"},{"status","READY"},
            {"stream_status",{{"protocol",2},{"generation",generation},{"drained_generation",drained},
                {"pending",backlog},{"completed",completed},
                {"cycle_targets",Json::array({{{"id","loop"},{"samples",uint64_t(3)},
                    {"total_samples",uint64_t(3)},{"total_misses",uint64_t(old_misses?3:0)},
                    {"miss_rate",old_misses?1.0:0.0}}})}}}});
    };
    event("vla",0,0,16,3);event("vla",1,0,16,3);runtime.tick();
    REQUIRE_FALSE(replica.empty());
    event(replica,0,0,0,0);
    auto generation=runtime.snapshot().at(0).at("topology_generation").get<uint64_t>();
    event("vla",generation,0,0,3);event(replica,generation,0,0,0);
    runtime.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(130));
    event("vla",generation,0,0,3);event(replica,generation,0,0,0);runtime.tick();
    auto state=runtime.snapshot().at(0);
    REQUIRE(state.at("stream_retiring")==replica);
    auto drain_generation=state.at("topology_generation").get<uint64_t>();
    REQUIRE(drain_generation>generation);
    event("vla",drain_generation,0,0,3);event(replica,drain_generation,0,0,0);runtime.tick();
    CHECK(stopped.empty());
    event("vla",drain_generation,drain_generation,0,3);runtime.tick();
    CHECK(stopped==replica);
}

TEST_CASE("Replica pool checkpoint restores topology and close removes it", "[scheduling][replicas]") {
    const auto directory=std::filesystem::temp_directory_path()/
        ("r2r-replica-test-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        ReplicaRuntime runtime;
        runtime.set_recovery_directory(directory.string());
        runtime.configure("session","vla",{{"token","recover"},{"scheduling",{
            {"min_replicas",1},{"max_replicas",2},{"stream",{{"queue_capacity",32}}}}}});
        runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","session"},
            {"service_id","vla"},{"instance_id","incarnation"},{"status","READY"},
            {"stream_status",{{"protocol",2},{"generation",1}}}});
        REQUIRE(runtime.snapshot().at(0).at("topology_generation")==1);
    }
    {
        ReplicaRuntime recovered;
        recovered.set_recovery_directory(directory.string());
        REQUIRE(recovered.contains("session","vla"));
        const auto status=recovered.snapshot().at(0);
        CHECK(status.at("topology_generation")==1);
        CHECK(status.at("aggregator_instance")=="incarnation");
        CHECK_FALSE(status.at("topology_committed").get<bool>());
        recovered.close("session");
    }
    {
        ReplicaRuntime recovered;
        recovered.set_recovery_directory(directory.string());
        CHECK_FALSE(recovered.contains("session","vla"));
    }
    std::filesystem::remove_all(directory);
}

TEST_CASE("Recovered Stream topology rejects ambiguous membership atomically", "[scheduling][stream]") {
    StreamTopology topology("root");
    topology.restore(3,"a","",{"a","b"},{});
    CHECK_THROWS(topology.restore(4,"a","",{"a","a"},{}));
    CHECK_THROWS(topology.restore(4,"a","",{"a","b"},{"c"}));
    CHECK_THROWS(topology.restore(4,"a","",{"a","b"},{"a"}));
    CHECK(topology.route().generation==3);
    CHECK(topology.route().aggregator=="a");
}

TEST_CASE("Missing Stream owner requires a confirmed stop before takeover", "[scheduling][stream]") {
    ReplicaRuntime runtime;
    runtime.configure("s","vla",{{"token","fence"},{"scheduling",{
        {"stream",{{"processing","one_to_one"}}}}}});
    runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","s"},
        {"service_id","vla"},{"instance_id","inc"},{"status","READY"},
        {"stream_status",{{"protocol",2},{"generation",1}}}});
    runtime.lost("s","vla",false);
    const auto state=runtime.snapshot().at(0);
    CHECK(state.at("stream_fault")=="AGGREGATOR_STOP_UNCONFIRMED");
    CHECK_FALSE(state.at("topology_committed").get<bool>());
    CHECK_THROWS(runtime.route_stream("s","vla",""));
    runtime.tick();
    CHECK(runtime.snapshot().at(0).at("launch_attempts")==0);
}

TEST_CASE("Confirmed Stream owner stop requires an acknowledged recovery ledger", "[scheduling][stream]") {
    std::string peer;
    ReplicaRuntime runtime;
    runtime.set_lifecycle(
        [&](const auto&,const auto&,const auto& id,const auto&){peer=id;return true;},
        [](const auto&,const auto&){},[](const auto&,const Json&){});
    runtime.configure("s","vla",{{"token","recovery"},{"scheduling",{
        {"min_replicas",1},{"max_replicas",2},
        {"stream",{{"processing","one_to_one"},{"queue_capacity",32}}}}}});
    bool acknowledged=true;
    SECTION("current recovery ledger permits takeover") {}
    SECTION("unacknowledged recovery ledger blocks takeover") {acknowledged=false;}
    auto ready=[&](const std::string& id,uint64_t generation) {
        runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","s"},
            {"service_id",id},{"instance_id",id+"-instance"},{"status","READY"},
            {"stream_status",{{"protocol",2},{"generation",generation},{"pending",16},{"completed",3},
                {"recovery_peer_seeded",true},{"journal_revision",uint64_t(10)},
                {"recovery_revision",uint64_t(acknowledged?10:9)}}}});
    };
    ready("vla",0);ready("vla",1);runtime.tick();
    REQUIRE_FALSE(peer.empty());
    ready(peer,0);
    const auto generation=runtime.snapshot().at(0).at("topology_generation").get<uint64_t>();
    ready("vla",generation);ready(peer,generation);
    REQUIRE(runtime.snapshot().at(0).at("topology_committed").get<bool>());
    runtime.lost("s","vla",true);
    const auto status=runtime.snapshot().at(0);
    if(acknowledged) {
        CHECK(status.at("stream_fault")=="");
        CHECK(status.at("aggregator_step_id")==peer);
        CHECK(status.at("topology_generation").get<uint64_t>()>generation);
    } else {
        CHECK(status.at("stream_fault")=="RECOVERY_PEER_UNCONFIRMED");
        CHECK(status.at("aggregator_step_id")=="vla");
    }
    CHECK_FALSE(status.at("topology_committed").get<bool>());
}

TEST_CASE("Partial stage pressure waits for a discovered unoccupied device", "[scheduling][stream]") {
    ReplicaRuntime runtime;
    int launches=0;
    runtime.set_lifecycle([&](const auto&,const auto&,const auto&,const Json& policy) {
        ++launches;CHECK(policy.at("__target_node")=="new-node");return true;
    },[](const auto&,const auto&){},[](const auto&,const Json&){});
    runtime.configure("session","vla",{{"token","stage-discovery"},
        {"contract",{{"extensions",{{"r2r.replica_stages",{{"infer",Json::object()}}}}}}},
        {"scheduling",{{"min_replicas",1},{"max_replicas",3},{"stream",{{"queue_capacity",24}}}}}});
    auto heartbeat=[&] {
        runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","session"},
            {"service_id","vla"},{"instance_id","aggregator-instance"},{"node_uid","aggregator-node"},
            {"status","READY"},{"stream_status",{{"protocol",2},{"generation",1},{"pending",24},{"completed",20}}}});
    };
    heartbeat();heartbeat();
    for(int i=0;i<5;++i)runtime.tick();
    CHECK(launches==0);
    CHECK(runtime.snapshot()[0]["launch_attempts"]==0);
    Json report={{"aggregator_step_id","vla"},{"aggregator_instance","aggregator-instance"},
        {"generation",1},{"node_uid","aggregator-node"},{"executor_incarnation","owner-incarnation"}};
    CHECK(runtime.discovered("session","vla","aggregator-node",report)["status"]=="occupied");
    report["node_uid"]="new-node";report["executor_incarnation"]="new-incarnation";
    CHECK(runtime.discovered("session","vla","aggregator-node",report)["status"]=="pending");
    runtime.tick();runtime.tick();
    CHECK(launches==1);
    CHECK(runtime.snapshot()[0]["launch_attempts"]==1);
}

TEST_CASE("Aggregator discovery admits one targeted replica and rejects stale reporters", "[scheduling][stream]") {
    ReplicaRuntime runtime;
    int launches=0;Json launched;
    runtime.set_lifecycle([&](const auto&,const auto&,const auto&,const Json& policy) {
        ++launches;launched=policy;return true;
    },[](const auto&,const auto&){},[](const auto&,const Json&){});
    runtime.configure("session","vla",{{"token","discovery"},{"scheduling",{
        {"min_replicas",1},{"max_replicas",2},{"stream",{{"queue_capacity",32}}}}}});
    auto heartbeat=[&] {
        runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","session"},
            {"service_id","vla"},{"instance_id","aggregator-instance"},{"node_uid","aggregator-node"},
            {"status","READY"},{"stream_status",{{"protocol",2},{"generation",1}}}});
    };
    heartbeat();heartbeat();
    Json report={{"aggregator_step_id","vla"},{"aggregator_instance","aggregator-instance"},
        {"generation",1},{"node_uid","new-node"},{"executor_incarnation","new-incarnation"}};
    SECTION("unrelated reporter") {
        CHECK_THROWS(runtime.discovered("session","vla","outsider",report));
    }
    SECTION("old generation") {
        report["generation"]=0;
        CHECK_THROWS(runtime.discovered("session","vla","aggregator-node",report));
    }
    SECTION("old aggregator instance") {
        report["aggregator_instance"]="old";
        CHECK_THROWS(runtime.discovered("session","vla","aggregator-node",report));
    }
    SECTION("accepted report is idempotent and dispatches exactly once") {
        CHECK(runtime.discovered("session","vla","aggregator-node",report)["status"]=="pending");
        CHECK(runtime.discovered("session","vla","aggregator-node",report)["status"]=="pending");
        runtime.tick();runtime.tick();
        CHECK(launches==1);CHECK(launched["__target_node"]=="new-node");
        CHECK(runtime.snapshot()[0]["stream_discoveries"]["new-node"]["status"]=="dispatched");
        return;
    }
    runtime.tick();CHECK(launches==0);
}

TEST_CASE("A returning executor can replace its lost discovered replica", "[scheduling][stream]") {
    ReplicaRuntime runtime;
    std::vector<std::string> launched;
    runtime.set_lifecycle([&](const auto&,const auto&,const auto& id,const Json&) {
        launched.push_back(id);return true;
    },[](const auto&,const auto&){},[](const auto&,const Json&){});
    runtime.configure("session","vla",{{"token","rediscovery"},
        {"contract",{{"extensions",{{"r2r.replica_stages",{{"infer",Json::object()}}}}}}},
        {"scheduling",{{"min_replicas",1},{"max_replicas",2},{"stream",{{"queue_capacity",24}}}}}});
    auto heartbeat=[&](const std::string& id,const std::string& node,uint64_t generation) {
        runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","session"},
            {"service_id",id},{"instance_id",id+"-instance"},{"node_uid",node},
            {"status","READY"},{"stream_status",{{"protocol",2},{"generation",generation}}}});
    };
    heartbeat("vla","owner",1);heartbeat("vla","owner",1);
    Json report={{"aggregator_step_id","vla"},{"aggregator_instance","vla-instance"},
        {"generation",1},{"node_uid","remote"},{"executor_incarnation","same-executor"}};
    REQUIRE(runtime.discovered("session","vla","owner",report)["status"]=="pending");
    runtime.tick();REQUIRE(launched.size()==1);
    const auto old=launched.front();
    heartbeat(old,"remote",1);
    auto generation=runtime.snapshot()[0]["topology_generation"].get<uint64_t>();
    heartbeat("vla","owner",generation);heartbeat(old,"remote",generation);
    REQUIRE(runtime.snapshot()[0]["stream_discoveries"]["remote"]["status"]=="ready");
    runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","session"},
        {"service_id",old},{"instance_id",old+"-instance"},{"status","STOPPED"}});
    runtime.tick();
    CHECK(runtime.snapshot()[0]["stream_discoveries"]["remote"]["status"]=="rejected");
    generation=runtime.snapshot()[0]["topology_generation"].get<uint64_t>();
    heartbeat("vla","owner",generation);heartbeat("vla","owner",generation);
    report["generation"]=generation;
    CHECK(runtime.discovered("session","vla","owner",report)["status"]=="pending");
    std::this_thread::sleep_for(std::chrono::milliseconds(110));
    runtime.tick();REQUIRE(launched.size()==2);
    CHECK(launched[0]!=launched[1]);
    runtime.tick();CHECK(launched.size()==2);
}

TEST_CASE("Whole-primitive replicas share resident calls and fence unconfirmed recovery", "[scheduling][stream]") {
    ReplicaRuntime runtime;
    std::string remote;
    runtime.set_lifecycle(
        [&](const auto&,const auto&,const auto& id,const auto&){remote=id;return true;},
        [](const auto&,const auto&){}, [](const auto&,const Json&){});
    runtime.configure("whole-session","segment",{{"token","whole-token"},
        {"scheduling",{{"routing_mode","pool"},{"min_replicas",2},{"max_replicas",2},
            {"stream",{{"queue_capacity",8},{"processing","one_to_one"}}}}}});
    auto heartbeat=[&](const std::string& id,uint64_t generation,const std::string& status="STREAM_STATUS") {
        runtime.event({{"schema_version","r2r.operation.v1"},{"session_id","whole-session"},
            {"service_id",id},{"instance_id",id+"-instance"},{"status",status},
            {"stream_status",{{"protocol",2},{"generation",generation},{"pending",0},{"completed",3}}}});
    };
    heartbeat("segment",0,"READY");runtime.tick();
    REQUIRE_FALSE(remote.empty());
    heartbeat(remote,0,"READY");
    const auto generation=runtime.snapshot()[0]["topology_generation"].get<uint64_t>();
    heartbeat("segment",generation);heartbeat(remote,generation);runtime.tick();
    REQUIRE(runtime.snapshot()[0]["topology_committed"].get<bool>());
    const Json params={{"service","segment"},{"request_timeout_ms",100}};
    auto cancel=std::make_shared<std::atomic<bool>>(false);

    SECTION("an occupied member leaves the other complete instance available") {
        std::promise<void> entered,release;
        auto gate=release.get_future().share();
        std::string first_member,second_member;
        auto first=std::async(std::launch::async,[&]{
            return runtime.invoke("whole-session","first",params,cancel,[&](const auto& p){
                first_member=p.at("service").template get<std::string>();
                entered.set_value();gate.wait();return ReplicaRuntime::Result::ok();
            });
        });
        entered.get_future().wait();
        const auto second=runtime.invoke("whole-session","second",params,cancel,[&](const auto& p){
            second_member=p.at("service").template get<std::string>();return ReplicaRuntime::Result::ok();
        });
        release.set_value();
        CHECK(first.get().success);CHECK(second.success);
        CHECK(first_member!=second_member);
        CHECK((first_member=="segment" || second_member=="segment"));
        CHECK((first_member==remote || second_member==remote));
    }
    SECTION("losing an unreplicated frame journal fences the pool") {
        runtime.lost("whole-session","segment",true);
        const auto state=runtime.snapshot()[0];
        CHECK_FALSE(state["topology_committed"].get<bool>());
        CHECK(state["stream_fault"]=="RECOVERY_PEER_UNCONFIRMED");
        bool called=false;
        const auto failed=runtime.invoke("whole-session","after-loss",params,cancel,[&](const auto&){
            called=true;return ReplicaRuntime::Result::ok();
        });
        CHECK_FALSE(failed.success);CHECK(failed.not_started);CHECK_FALSE(called);
    }
}
