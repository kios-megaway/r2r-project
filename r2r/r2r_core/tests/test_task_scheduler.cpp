/**
 * @file test_task_scheduler.cpp
 * @brief TaskScheduler unit testing
 *
 * Test coverage:
 * 1. Basic initialization
 * 2. Task Subtask
 * 3. Session Management
 */

#include "catch.hpp"
#include "r2r/collab/task_scheduler.hpp"
#include "r2r/collab/collaboration_manager.hpp"
#include "r2r/collab/task_registry.hpp"
#include "r2r/core/r2r_context.hpp"
#include "r2r/core/primitive_catalog.hpp"
#include "r2r/transport/transport_manager.hpp"
#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>

using namespace r2r::collab;
using namespace r2r::core;
using json = nlohmann::json;

// Test aids: Create a minimised context
class TestSchedulerContext {
public:
    TestSchedulerContext() {
        ContextConfig config;
        config.manifest_path = "/tmp/test_scheduler_manifest.yaml";

        std::ofstream ofs(config.manifest_path);
        ofs << "node:\n  uuid: \"test_node_123\"\n  type: \"Test\"\n";
        ofs << "capabilities:\n";
        ofs << "  - id: \"test_cap\"\n    type: \"TestAction\"\n";
        ofs.close();

        context = std::make_unique<R2RContext>(config);
        context->init();
    }

    ~TestSchedulerContext() {
        std::remove("/tmp/test_scheduler_manifest.yaml");
    }

    R2RContext& get() { return *context; }

private:
    std::unique_ptr<R2RContext> context;
};

TEST_CASE("TaskScheduler - 基本初始化", "[scheduler][collab]") {
    TestSchedulerContext test_ctx;

    // Create relying component
    r2r::TransportConfig transport_config;
    transport_config.zenoh_mode = "peer";
    transport_config.zenoh_listen_port = 7550;

    auto ctx_ptr = std::shared_ptr<R2RContext>(&test_ctx.get(), [](R2RContext*){});

    auto transport = std::make_shared<r2r::transport::TransportManager>(
        transport_config, 500, 0, ctx_ptr);

    auto collab_manager = std::make_shared<CollaborationManager>(
        test_ctx.get(), nullptr);

    auto registry = std::make_shared<TaskRegistry>();

    // Create Scheduler
    TaskScheduler scheduler(test_ctx.get(), *collab_manager, transport, registry);

    // Validate basic functions
    REQUIRE_NOTHROW(scheduler.cancel_all());
}

TEST_CASE("TaskScheduler - 任务执行", "[scheduler][collab]") {
    TestSchedulerContext test_ctx;

    r2r::TransportConfig transport_config;
    transport_config.zenoh_mode = "peer";
    transport_config.zenoh_listen_port = 7551;

    auto ctx_ptr = std::shared_ptr<R2RContext>(&test_ctx.get(), [](R2RContext*){});

    auto transport = std::make_shared<r2r::transport::TransportManager>(
        transport_config, 500, 0, ctx_ptr);

    auto collab_manager = std::make_shared<CollaborationManager>(
        test_ctx.get(), nullptr);

    auto registry = std::make_shared<TaskRegistry>();

    TaskScheduler scheduler(test_ctx.get(), *collab_manager, transport, registry);

    SECTION("执行不存在的任务") {
        bool result = scheduler.execute_task("non_existent_task");
        REQUIRE_FALSE(result);
    }

    SECTION("取消所有任务") {
        REQUIRE_NOTHROW(scheduler.cancel_all());
    }
}

TEST_CASE("TaskScheduler - 动态任务", "[scheduler][collab]") {
    TestSchedulerContext test_ctx;

    r2r::TransportConfig transport_config;
    transport_config.zenoh_mode = "peer";
    transport_config.zenoh_listen_port = 7552;

    auto ctx_ptr = std::shared_ptr<R2RContext>(&test_ctx.get(), [](R2RContext*){});

    auto transport = std::make_shared<r2r::transport::TransportManager>(
        transport_config, 500, 0, ctx_ptr);

    auto collab_manager = std::make_shared<CollaborationManager>(
        test_ctx.get(), nullptr);

    auto registry = std::make_shared<TaskRegistry>();

    TaskScheduler scheduler(test_ctx.get(), *collab_manager, transport, registry);

    SECTION("执行空计划") {
        json empty_plan = {
            {"id", "empty_task"},
            {"steps", json::array()}
        };

        bool result = scheduler.execute_dynamic_task(empty_plan);
        // The empty plan should fail or be rejected.
        REQUIRE_FALSE(result);
    }
}


TEST_CASE("named Flow and warmup reject unverifiable identity before executing units", "[scheduler][flow]") {
    TestSchedulerContext test_ctx;
    r2r::TransportConfig config;config.zenoh_mode="peer";config.zenoh_listen_port=7558;
    auto ctx=std::shared_ptr<R2RContext>(&test_ctx.get(),[](R2RContext*){});
    auto transport=std::make_shared<r2r::transport::TransportManager>(config,500,0,ctx);
    auto collab=std::make_shared<CollaborationManager>(test_ctx.get(),nullptr);
    auto registry=std::make_shared<TaskRegistry>();
    json task={{"id","claimed_flow"},{"steps",json::array({{{"step_id","act"},{"action","test_cap"}}})},
               {"metadata",{{"flow_ref",{{"id","forged"},{"revision",std::string(64,'a')}}}}}};
    REQUIRE(registry->load_from_json_string(json({{"tasks",json::array({task})}}).dump()));
    TaskScheduler scheduler(test_ctx.get(),*collab,transport,registry);
    REQUIRE_FALSE(scheduler.execute_task("claimed_flow"));
    auto sessions=scheduler.journal().list_sessions();
    REQUIRE(sessions.size()==1);
    REQUIRE(sessions[0].status=="FAILED");
    REQUIRE(sessions[0].total_steps==0);
    REQUIRE(sessions[0].flow_ref.is_null());
    REQUIRE(scheduler.active_session_count() == 0);
    auto warm=scheduler.warmup_task("claimed_flow");
    REQUIRE(warm["success"]==false);
    REQUIRE(warm["message"].get<std::string>().find("Flow warmup verification failed")!=std::string::npos);
}

TEST_CASE("Session start requires registered plan and its coordinator", "[scheduler][start]") {
    TestSchedulerContext test_ctx;
    r2r::TransportConfig config;
    config.zenoh_mode = "peer";
    config.zenoh_listen_port = 7559;
    auto ctx = std::shared_ptr<R2RContext>(&test_ctx.get(), [](R2RContext*) {});
    auto transport = std::make_shared<r2r::transport::TransportManager>(config, 50, 0, ctx);
    CollaborationManager collab(test_ctx.get(), nullptr);
    auto registry = std::make_shared<TaskRegistry>();
    TaskScheduler scheduler(test_ctx.get(), collab, transport, registry);
    const std::string sid = "registered_start";
    const std::string coordinator = "coordinator";
    CHECK_FALSE(scheduler.start_registered_session(sid, coordinator));
    r2r::proto::DistributedTaskUnit unit;
    unit.set_task_session_id(sid);
    unit.set_step_uuid("waiting");
    unit.set_primitive_name("nonexistent");
    unit.set_params_json("{}");
    unit.add_wait_for_uuids(sid + "_START");
    unit.add_wait_for_uuids("keep_pending");
    REQUIRE(scheduler.handle_dispatch(sid, coordinator, {unit}));
    CHECK_FALSE(scheduler.start_registered_session(sid, "other"));
    scheduler.set_accepting(false);
    CHECK_FALSE(scheduler.start_registered_session(sid, coordinator));
    scheduler.set_accepting(true);
    CHECK(scheduler.start_registered_session(sid, coordinator));
    CHECK(scheduler.start_registered_session(sid, coordinator));
    scheduler.cancel_session(sid);
    CHECK_FALSE(scheduler.start_registered_session(sid, coordinator));
    CHECK_FALSE(scheduler.handle_dispatch(sid, coordinator, {unit}));
}

TEST_CASE("OR dependency cannot bypass task start gate", "[scheduler][start]") {
    TestSchedulerContext test_ctx;
    r2r::TransportConfig config;
    config.zenoh_mode = "peer";
    config.zenoh_listen_port = 7560;
    auto ctx = std::shared_ptr<R2RContext>(&test_ctx.get(), [](R2RContext*) {});
    auto transport = std::make_shared<r2r::transport::TransportManager>(config, 50, 0, ctx);
    CollaborationManager collab(test_ctx.get(), nullptr);
    auto registry = std::make_shared<TaskRegistry>();
    TaskScheduler scheduler(test_ctx.get(), collab, transport, registry);
    const std::string sid = "or_gate";
    scheduler.handle_signal("early", true, "coordinator");
    r2r::proto::DistributedTaskUnit gated;
    gated.set_task_session_id(sid);
    gated.set_step_uuid("gated");
    gated.set_primitive_name("nonexistent");
    gated.set_params_json(json({{"__logic", {{"or", json::array({"early", "late"})}}}}).dump());
    gated.add_wait_for_uuids(sid + "_START");
    gated.add_wait_for_uuids("early");
    gated.add_wait_for_uuids("late");
    REQUIRE(scheduler.handle_dispatch(sid, "coordinator", {gated}));
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    CHECK(scheduler.journal().get_events(sid).empty());
    scheduler.cancel_session(sid);
}

TEST_CASE("Background-only sessions ignore start and unrelated success signals", "[scheduler][resident]") {
    TestSchedulerContext test_ctx;
    r2r::TransportConfig config;
    config.zenoh_mode = "peer";
    config.zenoh_listen_port = 7561;
    auto ctx = std::shared_ptr<R2RContext>(&test_ctx.get(), [](R2RContext*) {});
    auto transport = std::make_shared<r2r::transport::TransportManager>(config, 50, 0, ctx);
    CollaborationManager collab(test_ctx.get(), nullptr);
    auto registry = std::make_shared<TaskRegistry>();
    TaskScheduler scheduler(test_ctx.get(), collab, transport, registry);
    const auto coordinator = test_ctx.get().manifest().uuid;
    const std::string sid = "resident_session";
    r2r::proto::DistributedTaskUnit unit;
    unit.set_task_session_id(sid);
    unit.set_step_uuid("resident");
    unit.set_primitive_name("nonexistent");
    unit.set_params_json(json({{"__background", true}}).dump());
    unit.set_emit_start_uuid("resident_started");
    unit.set_emit_success_uuid("resident_returned");
    unit.add_wait_for_uuids(sid + "_START");
    unit.add_wait_for_uuids("keep_pending");
    REQUIRE(scheduler.handle_dispatch(sid, coordinator, {unit}));
    REQUIRE(scheduler.start_registered_session(sid, coordinator));
    REQUIRE(scheduler.start_registered_session(sid, coordinator));
    for (const auto* signal : {"resident_started", "unrelated_success", "resident_returned"}) {
        scheduler.handle_signal(signal, true, coordinator);
        const auto active = scheduler.active_session_ids();
        CHECK(std::find(active.begin(), active.end(), sid) != active.end());
    }
    for (const auto& event : scheduler.journal().get_events(sid))
        CHECK(event.status != "SESSION_COMPLETED");
    scheduler.cancel_session(sid);
    CHECK(scheduler.active_session_count() == 0);
    const auto summary = scheduler.journal().get_session(sid);
    REQUIRE(summary);
    CHECK(summary->status == "CANCELLED");
}

namespace {
class ModelGuardProbe : public IPrimitive {
public:
    int calls = 0;
    bool restricted = true;
    std::string name() const override { return "R2R.Test.ModelGuard"; }
    double estimate_cost() const override { return 0; }
    PrimitiveSpec spec() const override {
        auto value = PrimitiveSpec::stub(name(), "cpp");
        if (restricted) value.compatible = {{"Unitree", "G1"}};
        return value;
    }
protected:
    ExecutionResult execute_internal(const PrimitiveContext&) override { ++calls; return ExecutionResult::ok(); }
};
}
TEST_CASE("Direct execution rejects incompatible models before invoking primitive", "[scheduler][robot]") {
    TestSchedulerContext test_ctx;
    auto& context = test_ctx.get(); context.set_project_state(1);
    auto probe = std::make_shared<ModelGuardProbe>();
    context.registry().register_primitive(probe);
    CollaborationManager manager(context);
    auto registry = std::make_shared<TaskRegistry>();
    r2r::TransportConfig config; config.zenoh_listen_port = 0;
    auto context_ptr = std::shared_ptr<R2RContext>(&context, [](R2RContext*) {});
    auto transport = std::make_shared<r2r::transport::TransportManager>(config, 500, 0, context_ptr);
    TaskScheduler scheduler(context, manager, transport, registry);
    int expected_calls = 0;
    SECTION("registry-only execution") {
        auto result = scheduler.execute_local_blocking(probe->name(), "{}", ExecutionContext(context.manifest().uuid));
        REQUIRE_FALSE(result.success); REQUIRE(result.not_started);
        REQUIRE(result.message.find("robot-model-incompatible") != std::string::npos);
    }
    SECTION("catalog execution checks executor declaration") {
        PrimitiveCatalog catalog;
        auto spec = PrimitiveSpec::from_json({{"id", "R2R.Test.CatalogGuard"}, {"version", "1.0.0"}, {"author", "tests"},
            {"lang", "python"}, {"summary", "model admission probe"}, {"args", json::array()}, {"inputs", json::array()},
            {"outputs", json::array()}, {"waits", json::array()}, {"emits", json::array()}, {"compatible", "Unitree/G1"}});
        CatalogEntry entry; entry.spec = spec; entry.resolved = true; catalog.add_installed(entry);
        scheduler.set_catalog(&catalog);
        auto result = scheduler.execute_local_blocking(spec.id, "{}", ExecutionContext(context.manifest().uuid));
        REQUIRE_FALSE(result.success); REQUIRE(result.not_started);
        REQUIRE(result.message.find("robot-model-incompatible") != std::string::npos);
    }
    SECTION("portable primitive can execute on a node without a model") {
        probe->restricted = false;
        auto result = scheduler.execute_local_blocking(probe->name(), "{}", ExecutionContext(context.manifest().uuid));
        REQUIRE(result.success); expected_calls = 1;
    }
    REQUIRE(probe->calls == expected_calls);
}
