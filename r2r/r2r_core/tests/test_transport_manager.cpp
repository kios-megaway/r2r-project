/**
 * @file test_transport_manager.cpp
 * @brief TransportManager Basic Test
 *
 * Test coverage:
 * 1. Configuration Structure Validation
 * Definition of 2. Type
 * 3. signal broadcasting interface
 */

#include "catch.hpp"
#include "r2r/transport/transport_manager.hpp"
#include "r2r/types.hpp"

using namespace r2r::transport;
using namespace r2r::collab;

TEST_CASE("TransportManager - 配置类型", "[transport]") {
    SECTION("TransportConfig 初始化") {
        r2r::TransportConfig config;

        // Authenticate configuration structure to create
        REQUIRE_NOTHROW(config.zenoh_mode = "peer");
        REQUIRE_NOTHROW(config.zenoh_listen_port = 7447);
    }
}

TEST_CASE("TransportManager - 类型定义", "[transport]") {
    SECTION("TimeSyncPeerResult 结构") {
        TransportManager::TimeSyncPeerResult result;

        result.uuid = "test_node";
        result.success = true;
        result.rtt_us = 1000;
        result.correction_us = 500;

        REQUIRE(result.uuid == "test_node");
        REQUIRE(result.success == true);
        REQUIRE(result.rtt_us == 1000);
        REQUIRE(result.correction_us == 500);
    }
}

TEST_CASE("TransportManager - TaskRequest", "[transport]") {
    SECTION("创建任务请求") {
        TaskRequest request;

        request.task_id = "task_123";
        request.model_selector = "TestModel";
        request.estimated_flops = 1000000.0;
        request.energy_cost_joule = 50.0;
        request.max_latency_ms = 100.0;

        REQUIRE(request.task_id == "task_123");
        REQUIRE(request.estimated_flops == 1000000.0);
        REQUIRE(request.max_latency_ms == 100.0);
    }
}

TEST_CASE("TransportManager - BidResult", "[transport]") {
    SECTION("创建投标结果") {
        BidResult result;

        result.score = 0.85;
        result.proposed_impl = "impl_v1";
        result.proposed_profile = "fast";

        REQUIRE(result.score == 0.85);
        REQUIRE(result.proposed_impl == "impl_v1");
        REQUIRE(result.proposed_profile == "fast");
    }

    SECTION("BidResult::none()") {
        auto none_result = BidResult::none();

        REQUIRE(none_result.score == 0.0);
        REQUIRE(none_result.proposed_impl.empty());
        REQUIRE(none_result.proposed_profile.empty());
    }
}

TEST_CASE("TransportManager - AuctionResult", "[transport]") {
    SECTION("拍卖结果结构") {
        AuctionResult result;

        result.successful = true;
        result.winning_score = 0.95;
        result.winner_uid = "node_winner";
        result.winner_ip = "192.168.1.100";
        result.winner_port = 7447;

        REQUIRE(result.successful == true);
        REQUIRE(result.winning_score == 0.95);
        REQUIRE(result.winner_uid == "node_winner");
    }

    SECTION("联盟获胜者") {
        AuctionResult result;

        AuctionResult::Winner winner1;
        winner1.uid = "node1";
        winner1.ip = "192.168.1.1";
        winner1.port = 7447;
        winner1.score = 0.9;

        AuctionResult::Winner winner2;
        winner2.uid = "node2";
        winner2.ip = "192.168.1.2";
        winner2.port = 7448;
        winner2.score = 0.85;

        result.coalition_winners.push_back(winner1);
        result.coalition_winners.push_back(winner2);

        REQUIRE(result.coalition_winners.size() == 2);
        REQUIRE(result.coalition_winners[0].uid == "node1");
        REQUIRE(result.coalition_winners[1].score == 0.85);
    }
}

TEST_CASE("TransportManager - PeerNode", "[transport]") {
    SECTION("节点信息") {
        PeerNode node;

        node.uuid = "robot_001";
        node.ip = "10.0.0.50";
        node.port = 8080;

        REQUIRE(node.uuid == "robot_001");
        REQUIRE(node.ip == "10.0.0.50");
        REQUIRE(node.port == 8080);
    }
}

TEST_CASE("TransportManager - ResourceStatus", "[transport]") {
    SECTION("资源状态") {
        r2r::ResourceStatus status;

        status.battery_soc = 0.75;
        status.cpu_usage = 0.45;
        status.ram_usage = 0.60;
        status.temperature_c = 65.0;
        status.available_ram_mb = 4096;
        status.available_vram_mb = 8192;

        REQUIRE(status.battery_soc == 0.75);
        REQUIRE(status.cpu_usage == 0.45);
        REQUIRE(status.ram_usage == 0.60);
        REQUIRE(status.temperature_c == 65.0);
        REQUIRE(status.available_ram_mb == 4096);
    }
}


TEST_CASE("Session start RPC acknowledges registered coordinator and rejects mismatches", "[transport][start]") {
    auto context = std::make_shared<r2r::core::R2RContext>(r2r::core::ContextConfig{});
    REQUIRE(context->init());
    r2r::TransportConfig config;
    config.zenoh_listen_port = 0;
    config.zenoh_listen = {"tcp/127.0.0.1:0"};
    TransportManager transport(config, 50, 0, context);
    std::atomic<bool> registered{false};
    std::atomic<int> starts{0};
    transport.set_session_start_handler([&](const std::string& sid, const std::string& coordinator) {
        if (!registered || sid != "test_session" || coordinator != context->manifest().uuid) return false;
        ++starts;
        return true;
    });
    transport.start();
    const auto self = context->manifest().uuid;
    // Queryable and request share a real Zenoh session; no readiness sleep.
    REQUIRE_FALSE(transport.start_session(self, "test_session"));
    registered = true;
    REQUIRE(transport.start_session(self, "test_session"));
    REQUIRE(starts.load() == 1);
    REQUIRE_FALSE(transport.start_session(self, "unknown"));
    auto forged = transport.call_remote_primitive(self, "__session_start__",
        nlohmann::json({{"sid", "test_session"}, {"sch", "other"}}).dump(), self);
    REQUIRE_FALSE(forged.success);
    context->set_project_state(0);
    REQUIRE_FALSE(transport.start_session(self, "test_session"));
    context->set_project_state(1);
    transport.stop();
}
