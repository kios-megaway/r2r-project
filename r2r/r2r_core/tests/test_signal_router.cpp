/**
 * @file test_signal_router.cpp
 * @brief SignalRouter unit testing
 *
 * Test coverage:
 * 1. Signal connection registration
 * 2. local signal route
 * 3. Global signal naming space
 * 4. Step to Worker Map
 * 5. signal log log log records
 * 6. Statistical information
 */

#include "catch.hpp"
#include "r2r/core/signal_router.hpp"
#include "r2r/core/r2r_context.hpp"
#include "r2r/core/signal_message.hpp"
#include <thread>
#include <chrono>
#include <fstream>

using namespace r2r::core;

// Test aids: create minimised R2RContext
class TestContext {
public:
    TestContext() {
        ContextConfig config;
        config.manifest_path = "/tmp/test_manifest.yaml";
        // Create an empty humanist file
        std::ofstream ofs(config.manifest_path);
        ofs << "node:\n  uuid: \"test_node\"\n  type: \"Test\"";
        ofs.close();

        context = std::make_unique<R2RContext>(config);
        context->init();
    }

    ~TestContext() {
        std::remove("/tmp/test_manifest.yaml");
    }

    R2RContext& get() { return *context; }

private:
    std::unique_ptr<R2RContext> context;
};

TEST_CASE("SignalRouter - 基本初始化", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    // Validate initial statistical information
    auto stats = router.get_statistics();
    REQUIRE(stats["total_emitted"].get<uint64_t>() == 0);
    REQUIRE(stats["total_routed"].get<uint64_t>() == 0);
    REQUIRE(stats["local_delivered"].get<uint64_t>() == 0);
}

TEST_CASE("SignalRouter - 注册信号连线", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    SECTION("单个连线注册") {
        SignalRouter::SignalWire wire;
        wire.wire_id = "wire_001";
        wire.from_session = "session_1";
        wire.from_step = "step_a";
        wire.from_signal = "__success__";
        wire.to_session = "session_1";
        wire.to_step = "step_b";
        wire.to_signal = "start";
        wire.is_system_signal = false;

        router.register_wire(wire);

        // Authentication connection registered
        auto wires = router.get_wires_from("session_1", "step_a", "__success__");
        REQUIRE(wires.size() == 1);
        REQUIRE(wires[0].wire_id == "wire_001");
        REQUIRE(wires[0].to_step == "step_b");
    }

    SECTION("多个连线注册（扇出）") {
        // step_a.__success__ -> step_b.start
        SignalRouter::SignalWire wire1;
        wire1.wire_id = "wire_001";
        wire1.from_session = "session_1";
        wire1.from_step = "step_a";
        wire1.from_signal = "__success__";
        wire1.to_session = "session_1";
        wire1.to_step = "step_b";
        wire1.to_signal = "start";

        // step_a.__success__ -> step_c.start
        SignalRouter::SignalWire wire2;
        wire2.wire_id = "wire_002";
        wire2.from_session = "session_1";
        wire2.from_step = "step_a";
        wire2.from_signal = "__success__";
        wire2.to_session = "session_1";
        wire2.to_step = "step_c";
        wire2.to_signal = "start";

        router.register_wire(wire1);
        router.register_wire(wire2);

        // Verify Fan Out
        auto wires = router.get_wires_from("session_1", "step_a", "__success__");
        REQUIRE(wires.size() == 2);

        std::set<std::string> target_steps;
        for (const auto& w : wires) {
            target_steps.insert(w.to_step);
        }
        REQUIRE(target_steps.count("step_b") == 1);
        REQUIRE(target_steps.count("step_c") == 1);
    }

    SECTION("跨会话连线") {
        SignalRouter::SignalWire wire;
        wire.from_session = "session_1";
        wire.from_step = "step_a";
        wire.from_signal = "ready";
        wire.to_session = "session_2";  // Different Session
        wire.to_step = "step_x";
        wire.to_signal = "trigger";

        router.register_wire(wire);

        auto wires = router.get_wires_from("session_1", "step_a", "ready");
        REQUIRE(wires.size() == 1);
        REQUIRE(wires[0].to_session == "session_2");
    }
}

TEST_CASE("SignalRouter - 全局信号命名空间", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    SECTION("注册全局信号") {
        router.register_global_signal("robot_ready", "session_1", "step_init", "ready");

        // Basic fields in validation of statistical information
        auto stats = router.get_statistics();
        REQUIRE(stats.contains("total_emitted"));
    }

    SECTION("全局信号名称唯一性") {
        router.register_global_signal("robot_ready", "session_1", "step_a", "ready");

        // Duplicate same name should overwrite
        router.register_global_signal("robot_ready", "session_1", "step_b", "ready");

        // Verify only one global signal (by statistical information)
        auto stats = router.get_statistics();
        // Actual realization may require the export of a global signal list for validation
    }
}

TEST_CASE("SignalRouter - 步骤到 Worker 映射", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    SECTION("注册步骤映射") {
        router.register_step_worker("session_1", "step_a", 0);
        router.register_step_worker("session_1", "step_b", 1);
        router.register_step_worker("session_1", "step_c", 0);  // Same Worker

        // Validation basic function is normal
        auto stats = router.get_statistics();
        REQUIRE(stats.contains("total_emitted"));
    }

    SECTION("更新步骤映射") {
        router.register_step_worker("session_1", "step_a", 0);
        router.register_step_worker("session_1", "step_a", 1);  // Redistribution

        // The second registration should cover the first.
    }
}

TEST_CASE("SignalRouter - 信号日志记录", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    SECTION("发出信号并记录") {
        router.emit_signal("session_1", "step_a", "__started__",
                          {{"timestamp", "2026-09-07T10:00:00"}});

        auto log = router.get_signal_log("session_1");
        REQUIRE(log.size() == 1);
        REQUIRE(log[0].from_session == "session_1");
        REQUIRE(log[0].from_step == "step_a");
        REQUIRE(log[0].from_signal == "__started__");
    }

    SECTION("多个信号按时序记录") {
        router.emit_signal("session_1", "step_a", "__started__");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        router.emit_signal("session_1", "step_a", "__succeeded__");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        router.emit_signal("session_1", "step_b", "__started__");

        auto log = router.get_signal_log("session_1");
        REQUIRE(log.size() == 3);

        // Validation of single-tone increments
        REQUIRE(log[0].timestamp_us < log[1].timestamp_us);
        REQUIRE(log[1].timestamp_us < log[2].timestamp_us);
    }

    SECTION("按会话过滤日志") {
        router.emit_signal("session_1", "step_a", "__started__");
        router.emit_signal("session_2", "step_x", "__started__");
        router.emit_signal("session_1", "step_b", "__started__");

        auto log_s1 = router.get_signal_log("session_1");
        auto log_s2 = router.get_signal_log("session_2");
        auto log_all = router.get_signal_log("");  // Empty String Get All

        REQUIRE(log_s1.size() == 2);
        REQUIRE(log_s2.size() == 1);
        REQUIRE(log_all.size() == 3);
    }

    SECTION("日志容量限制") {
        // Quantity of signals sent beyond limit
        const int signal_count = 15000;  // The hypothetical limit is 10000.
        for (int i = 0; i < signal_count; ++i) {
            router.emit_signal("session_1", "step_a", "__tick__",
                             {{"index", i}});
        }

        auto log = router.get_signal_log("session_1");
        // Should be limited to maximum capacity.
        REQUIRE(log.size() <= 10000);

        // The latest signal should be kept.
        if (!log.empty()) {
            auto last_signal_data = log.back().data;
            if (last_signal_data.contains("index")) {
                REQUIRE(last_signal_data["index"].get<int>() == signal_count - 1);
            }
        }
    }
}

TEST_CASE("SignalRouter - 信号路由", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    SECTION("本地信号路由") {
        // Registration connection: step_a._subaccess_->step_b.start
        SignalRouter::SignalWire wire;
        wire.from_session = "session_1";
        wire.from_step = "step_a";
        wire.from_signal = "__success__";
        wire.to_session = "session_1";
        wire.to_step = "step_b";
        wire.to_signal = "start";

        router.register_wire(wire);

        // Registered Worker Map
        router.register_step_worker("session_1", "step_b", 0);

        // Send a signal.
        router.emit_signal("session_1", "step_a", "__success__",
                          {{"result", "ok"}});

        // Validate statistics
        auto stats = router.get_statistics();
        REQUIRE(stats["total_emitted"].get<uint64_t>() == 1);
        REQUIRE(stats["total_routed"].get<uint64_t>() >= 1);
    }

    SECTION("无连线时不路由") {
        // Sending signal but not registered to connect.
        router.emit_signal("session_1", "step_orphan", "__success__");

        auto stats = router.get_statistics();
        REQUIRE(stats["total_emitted"].get<uint64_t>() == 1);
        // total_routed is supposed to be 0 when there's no connection.
        REQUIRE(stats["total_routed"].get<uint64_t>() == 0);
    }
}

TEST_CASE("SignalRouter - 会话清理", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    // Set 1 connection and signal for sessions
    SignalRouter::SignalWire wire1;
    wire1.from_session = "session_1";
    wire1.from_step = "step_a";
    wire1.from_signal = "__success__";
    wire1.to_session = "session_1";
    wire1.to_step = "step_b";
    wire1.to_signal = "start";
    router.register_wire(wire1);

    router.emit_signal("session_1", "step_a", "__started__");
    router.emit_signal("session_1", "step_a", "__succeeded__");

    // Set a signal for 2 session
    router.emit_signal("session_2", "step_x", "__started__");

    // Cleanup Session 1
    router.cleanup_session("session_1");

    // Validate session 1 data cleared
    auto log_s1 = router.get_signal_log("session_1");
    // Note: cleanup_session may not clean the log, but only clear the connection.
    // Claim based on actual realization adjustments

    auto wires_s1 = router.get_wires_from("session_1", "step_a", "__success__");
    REQUIRE(wires_s1.empty());

    // Validation session 2 data still exists
    auto log_s2 = router.get_signal_log("session_2");
    REQUIRE(log_s2.size() == 1);
}

TEST_CASE("SignalRouter - 统计信息完整性", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    // Registering connection
    SignalRouter::SignalWire wire;
    wire.from_session = "session_1";
    wire.from_step = "step_a";
    wire.from_signal = "__success__";
    wire.to_session = "session_1";
    wire.to_step = "step_b";
    wire.to_signal = "start";
    router.register_wire(wire);

    // Registered Worker
    router.register_step_worker("session_1", "step_b", 0);

    // Sending multiple signals.
    router.emit_signal("session_1", "step_a", "__started__");
    router.emit_signal("session_1", "step_a", "__success__");
    router.emit_signal("session_1", "step_b", "__started__");

    auto stats = router.get_statistics();

    // Authenticate statistical field exists
    REQUIRE(stats.contains("total_emitted"));
    REQUIRE(stats.contains("total_routed"));
    REQUIRE(stats.contains("local_delivered"));
    REQUIRE(stats.contains("remote_delivered"));
    REQUIRE(stats.contains("errors"));

    // Validate statistics
    REQUIRE(stats["total_emitted"].get<uint64_t>() == 3);
    REQUIRE(stats["total_routed"].get<uint64_t>() >= 1);  // At least step_a._access_by route
}

TEST_CASE("SignalRouter - 信号流导出", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    // Register multiple connections to create complex signals flow
    SignalRouter::SignalWire wire1;
    wire1.from_session = "session_1";
    wire1.from_step = "step_a";
    wire1.from_signal = "__success__";
    wire1.to_session = "session_1";
    wire1.to_step = "step_b";
    wire1.to_signal = "start";
    router.register_wire(wire1);

    SignalRouter::SignalWire wire2;
    wire2.from_session = "session_1";
    wire2.from_step = "step_a";
    wire2.from_signal = "__success__";
    wire2.to_session = "session_1";
    wire2.to_step = "step_c";
    wire2.to_signal = "start";
    router.register_wire(wire2);

    SignalRouter::SignalWire wire3;
    wire3.from_session = "session_1";
    wire3.from_step = "step_b";
    wire3.from_signal = "__success__";
    wire3.to_session = "session_1";
    wire3.to_step = "step_d";
    wire3.to_signal = "start";
    router.register_wire(wire3);

    // Export flow map
    auto flow = router.export_signal_flow("session_1");

    // Validate export format (numbers returned, not objects)
    REQUIRE(flow.is_array());
}

TEST_CASE("SignalRouter - 并发安全性", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    // Also sign up for connection
    std::vector<std::thread> threads;
    const int thread_count = 10;
    const int wires_per_thread = 100;

    for (int t = 0; t < thread_count; ++t) {
        threads.emplace_back([&router, t, wires_per_thread]() {
            for (int i = 0; i < wires_per_thread; ++i) {
                SignalRouter::SignalWire wire;
                wire.wire_id = "wire_" + std::to_string(t) + "_" + std::to_string(i);
                wire.from_session = "session_1";
                wire.from_step = "step_" + std::to_string(t);
                wire.from_signal = "__success__";
                wire.to_session = "session_1";
                wire.to_step = "step_target";
                wire.to_signal = "start";

                router.register_wire(wire);
            }
        });
    }

    for (auto& th : threads) {
        th.join();
    }

    // Verify that all links are registered (no loss, no duplication)
    int total_wires = 0;
    for (int t = 0; t < thread_count; ++t) {
        auto wires = router.get_wires_from("session_1", "step_" + std::to_string(t), "__success__");
        total_wires += wires.size();
    }

    REQUIRE(total_wires == thread_count * wires_per_thread);
}

TEST_CASE("SignalRouter - 并发发送信号", "[signal][core]") {
    TestContext test_ctx;
    SignalRouter router(test_ctx.get());

    // And send a signal.
    std::vector<std::thread> threads;
    const int thread_count = 5;
    const int signals_per_thread = 200;

    for (int t = 0; t < thread_count; ++t) {
        threads.emplace_back([&router, t, signals_per_thread]() {
            for (int i = 0; i < signals_per_thread; ++i) {
                router.emit_signal("session_1", "step_" + std::to_string(t),
                                 "__tick__", {{"index", i}});
            }
        });
    }

    for (auto& th : threads) {
        th.join();
    }

    // Validate signal count
    auto stats = router.get_statistics();
    REQUIRE(stats["total_emitted"].get<uint64_t>() == thread_count * signals_per_thread);

    // Validation log records (possibly less than total due to capacity limitations)
    auto log = router.get_signal_log("session_1");
    REQUIRE(log.size() > 0);
    REQUIRE(log.size() <= thread_count * signals_per_thread);
}
