/**
 * @file test_signal_integration.cpp
 * @brief signal system integration test
 *
 * Test coverage:
 * 1. Signal connection registration
 * 2. Signal router rules
 * 3. Multi-Communication Area
 * 4. signal and dispatch integration
 */

#include "catch.hpp"
#include "r2r/core/signal_router.hpp"
#include "r2r/core/signal_compiler.hpp"
#include "r2r/core/r2r_context.hpp"
#include <fstream>
#include <filesystem>

using namespace r2r::core;

// Test support: Create the context of the test
class TestSignalContext {
public:
    TestSignalContext() {
        ContextConfig config;
        config.manifest_path = "/tmp/test_signal_integration.yaml";

        std::ofstream ofs(config.manifest_path);
        ofs << "node:\n  uuid: \"test_signal_node\"\n  type: \"TestNode\"\n";
        ofs.close();

        context = std::make_unique<R2RContext>(config);
        context->init();
    }

    ~TestSignalContext() {
        std::filesystem::remove("/tmp/test_signal_integration.yaml");
    }

    R2RContext& get() { return *context; }

private:
    std::unique_ptr<R2RContext> context;
};

TEST_CASE("Signal Integration - 连线注册", "[integration][signal]") {
    TestSignalContext test_ctx;
    SignalRouter router(test_ctx.get());

    SECTION("注册基本信号连线") {
        SignalRouter::SignalWire wire;
        wire.wire_id = "wire_1";
        wire.from_session = "session_1";
        wire.from_step = "step_a";
        wire.from_signal = "output";
        wire.to_session = "session_1";
        wire.to_step = "step_b";
        wire.to_signal = "input";
        wire.is_system_signal = false;

        REQUIRE_NOTHROW(router.register_wire(wire));
    }

    SECTION("注册多个连线") {
        for (int i = 0; i < 5; i++) {
            SignalRouter::SignalWire wire;
            wire.wire_id = "wire_" + std::to_string(i);
            wire.from_session = "session_1";
            wire.from_step = "step_" + std::to_string(i);
            wire.from_signal = "out";
            wire.to_session = "session_1";
            wire.to_step = "step_" + std::to_string(i + 1);
            wire.to_signal = "in";

            REQUIRE_NOTHROW(router.register_wire(wire));
        }
    }
}

TEST_CASE("Signal Integration - 全局信号注册", "[integration][signal]") {
    TestSignalContext test_ctx;
    SignalRouter router(test_ctx.get());

    SECTION("注册全局信号") {
        REQUIRE_NOTHROW(router.register_global_signal(
            "global_ready",
            "session_1",
            "step_1",
            "ready_signal"
        ));
    }

    SECTION("注册多个全局信号") {
        std::vector<std::string> global_names = {
            "system_start",
            "task_complete",
            "error_occurred"
        };

        for (const auto& name : global_names) {
            REQUIRE_NOTHROW(router.register_global_signal(
                name,
                "session_1",
                "step_1",
                name
            ));
        }
    }
}

TEST_CASE("Signal Integration - 步骤映射", "[integration][signal]") {
    TestSignalContext test_ctx;
    SignalRouter router(test_ctx.get());

    SECTION("注册步骤到 Worker 映射") {
        REQUIRE_NOTHROW(router.register_step_worker(
            "session_1",
            "step_1",
            1 // working_id is int type
        ));
    }

    SECTION("注册多个步骤映射") {
        for (int i = 0; i < 10; i++) {
            REQUIRE_NOTHROW(router.register_step_worker(
                "session_1",
                "step_" + std::to_string(i),
                i % 3 // working_id is int type
            ));
        }
    }
}

TEST_CASE("Signal Integration - 系统信号", "[integration][signal]") {
    TestSignalContext test_ctx;
    SignalRouter router(test_ctx.get());

    SECTION("系统信号连线") {
        SignalRouter::SignalWire wire;
        wire.wire_id = "system_wire";
        wire.from_session = "system";
        wire.from_step = "monitor";
        wire.from_signal = "health_check";
        wire.to_session = "session_1";
        wire.to_step = "controller";
        wire.to_signal = "status";
        wire.is_system_signal = true;

        REQUIRE_NOTHROW(router.register_wire(wire));
    }
}

TEST_CASE("Signal Integration - 信号编译协作", "[integration][signal]") {
    TestSignalContext test_ctx;
    SignalRouter router(test_ctx.get());
    SignalCompiler compiler;

    SECTION("编译简单计划") {
        nlohmann::json plan = {
            {"steps", nlohmann::json::array({
                {{"step_id", "step1"}, {"action", "Action1"}},
                {{"step_id", "step2"}, {"action", "Action2"}}
            })}
        };

        REQUIRE_NOTHROW(compiler.compile_signals(plan, "session_1", router));
    }

    SECTION("编译带信号的计划") {
        nlohmann::json plan = {
            {"steps", nlohmann::json::array({
                {
                    {"step_id", "step1"},
                    {"action", "Action1"},
                    {"emits", {{"done", "global_done"}}}
                },
                {
                    {"step_id", "step2"},
                    {"action", "Action2"},
                    {"waits", {{"start", "global_done"}}}
                }
            })}
        };

        REQUIRE_NOTHROW(compiler.compile_signals(plan, "session_1", router));
    }
}

TEST_CASE("Signal Integration - 连线序列化", "[integration][signal]") {
    SECTION("连线转 JSON") {
        SignalRouter::SignalWire wire;
        wire.wire_id = "test_wire";
        wire.from_session = "s1";
        wire.from_step = "step1";
        wire.from_signal = "out";
        wire.to_session = "s1";
        wire.to_step = "step2";
        wire.to_signal = "in";
        wire.is_system_signal = false;

        auto json = wire.to_json();
        REQUIRE(json["wire_id"] == "test_wire");
        REQUIRE(json["from_session"] == "s1");
        REQUIRE(json["is_system_signal"] == false);
    }
}

TEST_CASE("Signal Integration - 批量连线注册", "[integration][signal]") {
    TestSignalContext test_ctx;
    SignalRouter router(test_ctx.get());

    SECTION("DAG 连线") {
        // Simulation DAG: A - > B - C
        //              └-> D -> C

        SignalRouter::SignalWire wire1;
        wire1.wire_id = "A_to_B";
        wire1.from_step = "A";
        wire1.to_step = "B";
        wire1.from_signal = "out";
        wire1.to_signal = "in";

        SignalRouter::SignalWire wire2;
        wire2.wire_id = "A_to_D";
        wire2.from_step = "A";
        wire2.to_step = "D";
        wire2.from_signal = "out";
        wire2.to_signal = "in";

        SignalRouter::SignalWire wire3;
        wire3.wire_id = "B_to_C";
        wire3.from_step = "B";
        wire3.to_step = "C";
        wire3.from_signal = "out";
        wire3.to_signal = "in";

        SignalRouter::SignalWire wire4;
        wire4.wire_id = "D_to_C";
        wire4.from_step = "D";
        wire4.to_step = "C";
        wire4.from_signal = "out";
        wire4.to_signal = "in";

        REQUIRE_NOTHROW(router.register_wire(wire1));
        REQUIRE_NOTHROW(router.register_wire(wire2));
        REQUIRE_NOTHROW(router.register_wire(wire3));
        REQUIRE_NOTHROW(router.register_wire(wire4));
    }
}

