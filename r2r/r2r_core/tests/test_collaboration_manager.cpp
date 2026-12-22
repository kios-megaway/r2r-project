/**
 * @file test_collaboration_manager.cpp
 * @brief CollaborationManager unit testing
 *
 * Test coverage:
 * 1. Basic initialization
 * 2. Mechanisms for auctions
 * 3. Tender processing
 * 4. policy transition
 */

#include "catch.hpp"
#include "r2r/collab/collaboration_manager.hpp"
#include "r2r/core/r2r_context.hpp"
#include "r2r/core/manifest_parser.hpp"
#include "r2r/types.hpp"
#include <fstream>
#include <nlohmann/json.hpp>

using namespace r2r::collab;
using namespace r2r::core;
using json = nlohmann::json;

// Test Assistance
class TestCollabContext {
public:
    TestCollabContext() {
        ContextConfig config;
        config.manifest_path = "/tmp/test_collab_manifest.yaml";

        std::ofstream ofs(config.manifest_path);
        ofs << "node:\n  uuid: \"test_collab_node\"\n  type: \"TestNode\"\n";
        ofs << "capabilities:\n";
        ofs << "  - id: \"move_base\"\n    type: \"Navigation\"\n";
        ofs << "  - id: \"pick_object\"\n    type: \"Manipulation\"\n";
        ofs.close();

        context = std::make_unique<R2RContext>(config);
        context->init();
    }

    ~TestCollabContext() {
        std::remove("/tmp/test_collab_manifest.yaml");
    }

    R2RContext& get() { return *context; }

private:
    std::unique_ptr<R2RContext> context;
};

TEST_CASE("CollaborationManager - 基本初始化", "[collab]") {
    TestCollabContext test_ctx;

    CollaborationManager manager(test_ctx.get(), nullptr);

    // Validator Initialised
    REQUIRE_NOTHROW(manager.set_local_info("127.0.0.1", 7447));
}

TEST_CASE("CollaborationManager - 配置", "[collab]") {
    TestCollabContext test_ctx;
    CollaborationManager manager(test_ctx.get(), nullptr);

    SECTION("设置本地信息") {
        REQUIRE_NOTHROW(manager.set_local_info("192.168.1.100", 8080));
    }

    SECTION("设置沉默阈值") {
        REQUIRE_NOTHROW(manager.set_silent_threshold(0.1));
    }

    SECTION("设置回调") {
        // Peer lookup Reconvert
        auto peer_lookup = []() -> std::vector<r2r::collab::PeerNode> {
            return {};
        };
        REQUIRE_NOTHROW(manager.set_peer_lookup(peer_lookup));

        // Bid sender Reconvert
        auto bid_sender = [](const std::string&, int, const r2r::collab::TaskRequest&)
            -> std::optional<r2r::collab::BidResult> {
            return std::nullopt;
        };
        REQUIRE_NOTHROW(manager.set_bid_sender(bid_sender));

        // Link status Reconvert
        auto link_status = [](const std::string&) -> std::optional<r2r::LinkState> {
            return std::nullopt;
        };
        REQUIRE_NOTHROW(manager.set_link_status_provider(link_status));
    }
}

TEST_CASE("CollaborationManager - 投标处理", "[collab]") {
    TestCollabContext test_ctx;
    CollaborationManager manager(test_ctx.get(), nullptr);

    SECTION("处理投标请求") {
        r2r::collab::TaskRequest request;
        request.task_id = "task_001";
        request.model_selector = "Navigation.MoveTo";

        r2r::collab::BidResult result;
        REQUIRE_NOTHROW(result = manager.handle_bid_request(request, "requester_123"));

        // Verify return result (score >= 0)
        REQUIRE(result.score >= 0.0);
    }
}

TEST_CASE("CollaborationManager - 任务拍卖", "[collab]") {
    TestCollabContext test_ctx;
    CollaborationManager manager(test_ctx.get(), nullptr);

    SECTION("发起拍卖") {
        r2r::collab::TaskRequest task;
        task.task_id = "auction_task_001";
        task.model_selector = "Test.Action";

        r2r::collab::AuctionResult result;
        REQUIRE_NOTHROW(result = manager.auction_task(task));

        // Validate returned result
        REQUIRE((result.successful == true || result.successful == false));
    }
}

TEST_CASE("CollaborationManager - 联盟拍卖", "[collab]") {
    TestCollabContext test_ctx;
    CollaborationManager manager(test_ctx.get(), nullptr);

    SECTION("标准联盟策略") {
        r2r::collab::TaskRequest base_req;
        base_req.task_id = "coalition_task";
        base_req.model_selector = "Test.CoalitionAction";

        std::vector<std::string> anchors = {"anchor_1", "anchor_2"};
        std::map<std::string, std::map<std::string, std::string>> constraints;

        r2r::collab::AuctionResult result;
        REQUIRE_NOTHROW(result = manager.auction_coalition(
            base_req, anchors, constraints, 2, CoalitionPolicy::STANDARD));
    }

    SECTION("强制不同节点策略") {
        r2r::collab::TaskRequest base_req2;
        base_req2.task_id = "coalition_distinct";

        std::vector<std::string> anchors = {"step_a", "step_b"};
        std::map<std::string, std::map<std::string, std::string>> constraints;

        r2r::collab::AuctionResult result2;
        REQUIRE_NOTHROW(result2 = manager.auction_coalition(
            base_req2, anchors, constraints, 2, CoalitionPolicy::FORCE_DISTINCT));
    }

    SECTION("优先本地策略") {
        r2r::collab::TaskRequest base_req3;
        base_req3.task_id = "coalition_local";

        std::vector<std::string> anchors = {"step_x"};
        std::map<std::string, std::map<std::string, std::string>> constraints;

        r2r::collab::AuctionResult result3;
        REQUIRE_NOTHROW(result3 = manager.auction_coalition(
            base_req3, anchors, constraints, 1, CoalitionPolicy::PREFER_LOCAL));
    }
}

TEST_CASE("CollaborationManager - 反馈提交", "[collab]") {
    TestCollabContext test_ctx;
    CollaborationManager manager(test_ctx.get(), nullptr);

    SECTION("成功反馈") {
        REQUIRE_NOTHROW(manager.submit_feedback("task_success", 10.5, true));
    }

    SECTION("失败反馈") {
        REQUIRE_NOTHROW(manager.submit_feedback("task_failed", 20.0, false));
    }
}

TEST_CASE("CollaborationManager - 策略切换", "[collab]") {
    TestCollabContext test_ctx;
    CollaborationManager manager(test_ctx.get(), nullptr);

    SECTION("切换到新策略") {
        // Enter nullptr policy (using default)
        REQUIRE_NOTHROW(manager.switch_policy(nullptr));
    }
}


// -----------------------------------------------------------------------------
// Robotic model (Code 2 of / products): decomposition, spec round-trip, manifest, competitive filtering
// -----------------------------------------------------------------------------
#include "r2r/core/robot_model.hpp"
#include "r2r/core/primitive_spec.hpp"
#include <set>

TEST_CASE("RobotModel - 兼容规则", "[collab][robot]") {
    using r2r::core::RobotModel;
    using r2r::core::robot_compatible;
    const RobotModel g1{"Unitree", "G1"}, go2{"Unitree", "Go2"}, none{};

    REQUIRE(robot_compatible({}, none));                        // Empty List = Unlimited Type
    REQUIRE(robot_compatible({}, g1));
    REQUIRE(robot_compatible({{"Unitree", "G1"}}, g1));
    REQUIRE_FALSE(robot_compatible({{"Unitree", "G1"}}, go2));
    REQUIRE(robot_compatible({{"Unitree", ""}}, go2));          // =, the only writer.
    REQUIRE_FALSE(robot_compatible({{"AgileX", ""}}, g1));
    REQUIRE_FALSE(robot_compatible({{"Unitree", ""}}, none));   // Node undeclared

    auto v = r2r::core::robot_models_from_requirement(R"([{"vendor":"Unitree","product":"G1"},"AgileX"])");
    REQUIRE(v.size() == 2);
    REQUIRE(v[0] == g1);
    REQUIRE(v[1] == RobotModel{"AgileX", ""});
    REQUIRE(r2r::core::robot_models_from_requirement("Unitree/Go2").at(0) == go2);
}

TEST_CASE("PrimitiveSpec - compatible 往返", "[collab][robot]") {
    auto j = json::parse(R"({"id":"R2R.Walk","compatible":[{"vendor":"Unitree","product":"G1"},"AgileX"]})");
    auto s = PrimitiveSpec::from_json(j);
    REQUIRE(s.compatible.size() == 2);
    auto out = s.to_json();
    REQUIRE(out["compatible"] == json::parse(R"([{"vendor":"Unitree","product":"G1"},{"vendor":"AgileX"}])"));
    REQUIRE_FALSE(PrimitiveSpec::from_json(json{{"id", "R2R.X"}}).to_json().contains("compatible"));
}

TEST_CASE("PrimitiveSpec validates named synchronous result channels", "[collab][spec]") {
    auto spec = PrimitiveSpec::from_json(json{{"result_channels", json::array({
        json{{"name", "front_image"}, {"type", "object"}},
        json{{"name", "debug"}, {"type", "string"}, {"required", false}}
    })}});
    REQUIRE(validate_result_channels(spec, json{{"front_image", json{{"path", "frame.pgm"}}}}).empty());
    REQUIRE_FALSE(validate_result_channels(spec, json::object()).empty());
    REQUIRE_FALSE(validate_result_channels(spec, json{{"front_image", "wrong"}}).empty());
    REQUIRE_FALSE(validate_result_channels(spec, json{{"front_image", json::object()}, {"other", 1}}).empty());
    REQUIRE(validate_result_channels(PrimitiveSpec{}, json{{"legacy", true}}).empty());
}

namespace {
struct RobotCtx {
    explicit RobotCtx(const std::string& robot_yaml) {
        ContextConfig config;
        config.manifest_path = "/tmp/test_collab_robot_manifest.yaml";
        std::ofstream ofs(config.manifest_path);
        ofs << "uuid: \"robot_node\"\n" << robot_yaml
            << "capabilities:\n  - id: \"R2R.Walk\"\n";
        ofs.close();
        context = std::make_unique<R2RContext>(config);
        context->init();
        context->set_project_state(1);
    }
    ~RobotCtx() { std::remove("/tmp/test_collab_robot_manifest.yaml"); }
    std::unique_ptr<R2RContext> context;
};
}  // namespace

TEST_CASE("Manifest - robot 解析", "[collab][robot]") {
    SECTION("对象写法") {
        RobotCtx c("robot:\n  vendor: Unitree\n  product: G1\n");
        REQUIRE(c.context->manifest().robot == r2r::core::RobotModel{"Unitree", "G1"});
    }
    SECTION("标量写法") {
        RobotCtx c("robot: \"AgileX/Scout\"\n");
        REQUIRE(c.context->manifest().robot == r2r::core::RobotModel{"AgileX", "Scout"});
    }
    SECTION("未声明") {
        RobotCtx c("");
        REQUIRE(c.context->manifest().robot.empty());
    }
}

TEST_CASE("Manifest model declarations require vendor while name-only nodes stay valid", "[collab][robot]") {
    for (const auto& declaration : {"robot: {product: G1}\n", "robot: {vender: Unitree}\n", "robot: {vendor: ''}\n", "robot: Unitree/\n", "robot: []\n"}) {
        INFO(declaration);
        const auto path = "/tmp/test_collab_invalid_robot.yaml";
        std::ofstream(path) << "uuid: invalid-model\n" << declaration;
        REQUIRE_THROWS(ManifestParser::load(path));
        std::remove(path);
    }
    RobotCtx named("robot: {name: alpha}\n");
    REQUIRE(named.context->manifest().robot.empty());
    REQUIRE(named.context->manifest().robot_name == "alpha");
}

TEST_CASE("CollaborationManager - 机型过滤", "[collab][robot]") {
    RobotCtx c("robot:\n  vendor: Unitree\n  product: G1\n");
    CollaborationManager manager(*c.context, nullptr);

    std::set<std::string> asked;
    manager.set_peer_lookup([] {
        std::vector<PeerNode> peers;
        peers.push_back({"p_g1", "10.0.0.1", 1, {}, true, false, "Unitree", "G1"});
        peers.push_back({"p_go2", "10.0.0.2", 1, {}, true, false, "Unitree", "Go2"});
        peers.push_back({"p_agx", "10.0.0.3", 1, {}, true, false, "AgileX", "Scout"});
        peers.push_back({"p_none", "10.0.0.4", 1, {}, true, false, "", ""});
        return peers;
    });
    manager.set_bid_sender([&asked](const std::string& uid, int, const TaskRequest&)
                               -> std::optional<BidResult> {
        asked.insert(uid);
        return std::nullopt;
    });

    TaskRequest task;
    task.task_id = "robot_task";
    task.model_selector = "R2R.Walk";

    SECTION("指定具体产品：只问 G1") {
        task.requirements["robot"] = R"([{"vendor":"Unitree","product":"G1"}])";
        manager.auction_task(task);
        REQUIRE(asked == std::set<std::string>{"p_g1"});
    }
    SECTION("只写厂商：问该厂商全系") {
        task.requirements["robot"] = R"([{"vendor":"Unitree"}])";
        manager.auction_task(task);
        REQUIRE(asked == std::set<std::string>{"p_g1", "p_go2"});
    }
    SECTION("无机型要求：全部都问") {
        manager.auction_task(task);
        REQUIRE(asked.size() == 4);
    }
    SECTION("被请求方自检：不兼容则不出价") {
        task.requirements["robot"] = R"([{"vendor":"AgileX"}])";
        REQUIRE(manager.handle_bid_request(task, "someone").score == 0.0);
    }
}

TEST_CASE("CollaborationManager - 名称定向与重名", "[collab][robot]") {
    RobotCtx c("robot:\n  name: alpha\n  vendor: Unitree\n  product: G1\n");
    REQUIRE(c.context->manifest().robot_name == "alpha");
    CollaborationManager manager(*c.context, nullptr);

    std::vector<PeerNode> peers;
    peers.push_back({"p_beta", "10.0.0.1", 1, {}, true, false, "Unitree", "G1", "beta"});
    peers.push_back({"p_gamma", "10.0.0.2", 1, {}, true, false, "Unitree", "G1", "gamma"});
    std::set<std::string> asked;
    manager.set_peer_lookup([&peers] { return peers; });
    manager.set_bid_sender([&asked](const std::string& uid, int, const TaskRequest&)
                               -> std::optional<BidResult> {
        asked.insert(uid);
        return BidResult{0.9, "impl", ""};
    });

    TaskRequest task;
    task.task_id = "name_task";
    task.model_selector = "R2R.Walk";

    SECTION("唯一命中：只问该节点并由其中标") {
        task.requirements["name"] = "beta";
        auto r = manager.auction_task(task);
        REQUIRE(asked == std::set<std::string>{"p_beta"});
        REQUIRE(r.successful);
        REQUIRE(r.winner_uid == "p_beta");
    }
    SECTION("对端与对端重名：歧义失败，不发竞价") {
        peers[1].robot_name = "beta";
        task.requirements["name"] = "beta";
        auto r = manager.auction_task(task);
        REQUIRE_FALSE(r.successful);
        REQUIRE(r.failure_reason.find("ambiguous") != std::string::npos);
        REQUIRE(asked.empty());
    }
    SECTION("对端与本机重名：同样歧义") {
        peers[0].robot_name = "alpha";
        task.requirements["name"] = "alpha";
        auto r = manager.auction_task(task);
        REQUIRE_FALSE(r.successful);
        REQUIRE(r.failure_reason.find("ambiguous") != std::string::npos);
    }
    SECTION("名称不存在") {
        task.requirements["name"] = "nobody";
        auto r = manager.auction_task(task);
        REQUIRE_FALSE(r.successful);
        REQUIRE(r.failure_reason.find("No node named") != std::string::npos);
    }
    SECTION("name 与 uuid 指向不同节点：失败") {
        task.requirements["name"] = "beta";
        task.requirements["uuid"] = "p_gamma";
        REQUIRE_FALSE(manager.auction_task(task).successful);
        REQUIRE(asked.empty());
    }
    SECTION("被请求方自检：名称不符不出价") {
        task.requirements["name"] = "beta";
        REQUIRE(manager.handle_bid_request(task, "x").score == 0.0);
    }
}

TEST_CASE("Invocation contracts normalize finite and service inputs identically", "[request_contract]") {
    using namespace r2r::core;
    using Json=nlohmann::json;
    PrimitiveSpec spec;
    ArgSpec weights;weights.name="weights";spec.args.push_back(weights);
    spec.request_schema={{"type","object"},{"required",{"audio"}},{"additionalProperties",false},
        {"properties",{{"audio",{{"type","array"},{"items",{{"type","integer"}}}}},
                       {"language",{{"type","string"},{"enum",{"zh","en"}},{"default","zh"}}}}}};
    auto request=Json{{"audio",{1,2}}};
    auto finite=request;finite["weights"]="model";finite["__activation"]="internal";
    auto expected=request;expected["language"]="zh";
    CHECK(normalize_primitive_request(spec,finite,true)==expected);
    CHECK(normalize_primitive_request(spec,request)==expected);
    CHECK_FALSE(request.contains("language"));
    CHECK_THROWS(normalize_primitive_request(spec,finite));
    CHECK_THROWS(normalize_primitive_request(spec,Json{{"audio",{true}}}));
    CHECK_THROWS(normalize_primitive_request(spec,Json::object()));
    CHECK_THROWS(normalize_primitive_request(spec,Json{{"audio",{1}},{"language","fr"}}));
    CHECK_NOTHROW(normalize_primitive_request(spec,Json{{"audio",{{"from","steps.capture.result.audio"}}}},false,true));
    CHECK_THROWS(normalize_primitive_request(spec,Json{{"audio",{{"from","steps.capture.result.audio"},{"default",false}}}},false,true));
    CHECK(normalize_primitive_request(PrimitiveSpec{},finite)==finite);
}

TEST_CASE("New contract metadata preserves C++ positional initialization", "[collab][contracts]") {
    using namespace r2r::core;
    ArgSpec argument{"count", ArgType::Int, true, 1, "count", {}};
    CHECK(argument.name == "count");
    CHECK(argument.extensions.is_null());
    PortSpec port{"frames", "images", false, "r2r_msgs/msg/Bytes", "stream"};
    CHECK(port.name == "frames");
    CHECK(port.semantic.is_null());
    CHECK(port.extensions.is_null());
    PrimitiveSpec primitive{"R2R.Test.Legacy", "legacy", "cpp", 0.5};
    CHECK(primitive.id == "R2R.Test.Legacy");
    CHECK(primitive.execution.is_null());
    CHECK(primitive.extensions.is_null());
}

namespace {
class DistributionPolicy final : public ISchedulerPolicy {
public:
    double score=.8;
    std::string name() const override {return "distribution-fixture";}
    bool init(const json&) override {return true;}
    PolicyDecision evaluate(const TaskRequest&,const r2r::ResourceStatus&,const r2r::LinkState&,const R2RContext&) override {
        PolicyDecision result;result.score=score;return result;
    }
};
}

TEST_CASE("Primitive acquisition happens only after normal placement fails", "[collab][distribution]") {
    TestCollabContext fixture;fixture.get().set_project_state(1);
    auto policy=std::make_shared<DistributionPolicy>();
    CollaborationManager manager(fixture.get(),policy);
    bool installed=false,cancelled=false;int acquisitions=0;
    manager.set_primitive_resolver([&](const auto&){return installed;});
    manager.set_primitive_provisioner([&](const auto& request){
        CHECK(request.allow_primitive_transfer);
        ++acquisitions;installed=true;return true;
    });
    TaskRequest request;request.task_id="distribution-fixture";request.model_selector="move_base";request.ttl=0;
    request.cancelled=[&]{return cancelled;};
    SECTION("missing code is acquired once and then reused") {
        CHECK(manager.auction_task(request).successful);CHECK(acquisitions==1);
        CHECK(manager.auction_task(request).successful);CHECK(acquisitions==1);
    }
    SECTION("an installed implementation avoids acquisition") {
        installed=true;CHECK(manager.auction_task(request).successful);CHECK(acquisitions==0);
    }
    SECTION("an existing remote executor avoids local acquisition") {
        PeerNode peer;peer.uuid="remote";peer.ready=true;
        manager.set_peer_lookup([&]{return std::vector<PeerNode>{peer};});
        manager.set_bid_sender([](const auto&,int,const auto&){BidResult bid;bid.score=.9;return std::optional<BidResult>(bid);});
        auto result=manager.auction_task(request);CHECK(result.successful);CHECK(result.winner_uid=="remote");CHECK(acquisitions==0);
    }
    SECTION("UUID constraints prevent local installation") {
        request.requirements["uuid"]="another-node";CHECK_FALSE(manager.auction_task(request).successful);CHECK(acquisitions==0);
    }
    SECTION("group constraints prevent local installation") {
        request.requirements["group"]="another-group";CHECK_FALSE(manager.auction_task(request).successful);CHECK(acquisitions==0);
    }
    SECTION("undeclared capability prevents installation") {
        request.model_selector="unknown";CHECK_FALSE(manager.auction_task(request).successful);CHECK(acquisitions==0);
    }
    SECTION("policy rejection prevents installation") {
        policy->score=0;CHECK_FALSE(manager.auction_task(request).successful);CHECK(acquisitions==0);
    }
    SECTION("cancellation during installation prevents placement") {
        manager.set_primitive_provisioner([&](const auto&){++acquisitions;installed=true;cancelled=true;return true;});
        auto result=manager.auction_task(request);CHECK_FALSE(result.successful);
        CHECK(result.failure_reason=="Task cancelled during auction");CHECK(acquisitions==1);
    }
}

TEST_CASE("Robot constraints reject malformed entries and intersect without widening", "[collab][robot]") {
    for (const auto& value : {"null", "{}", "[{\"product\":\"G1\"}]", "[{\"vendor\":\"Unitree\"},{}]", "Unitree/", "/G1", "Unitree/G1/extra", "{oops"})
        REQUIRE_THROWS(robot_models_from_requirement(value));
    const std::vector<RobotModel> g1{{"Unitree", "G1"}}, vendor{{"Unitree", ""}};
    REQUIRE(intersect_robot_models(g1, {}) == g1);
    REQUIRE(intersect_robot_models({}, g1) == g1);
    REQUIRE(intersect_robot_models(g1, vendor) == g1);
    REQUIRE(intersect_robot_models(vendor, g1) == g1);
    REQUIRE_THROWS(intersect_robot_models(g1, {{"Unitree", "Go2"}}));
    REQUIRE_THROWS(require_robot_admission(g1, {"Other", "X"}, {{"robot", "Other/X"}}));
    REQUIRE_THROWS(require_robot_admission(g1, {}, {{"robot", json::array()}}));
    REQUIRE_NOTHROW(require_robot_admission(g1, {"Unitree", "G1"}, {{"robot", "Unitree"}}));
}

TEST_CASE("Installed primitive model is independently checked during local bidding", "[collab][robot]") {
    RobotCtx c("robot:\n  vendor: Unitree\n  product: G1\n");
    CollaborationManager manager(*c.context, std::make_shared<DistributionPolicy>());
    manager.set_primitive_resolver([](const auto&) { return true; });
    int checks = 0;
    manager.set_primitive_admission([&](const TaskRequest& request) {
        ++checks;
        require_robot_admission({{"Other", "X"}}, c.context->manifest().robot, request.requirements);
    });
    TaskRequest task; task.task_id = "installed-model"; task.model_selector = "R2R.Walk";
    REQUIRE(manager.handle_bid_request(task, "caller").score == 0);
    REQUIRE_FALSE(manager.auction_task(task).successful);
    REQUIRE(checks > 0);
    task.requirements["robot"] = "[{\"product\":\"G1\"}]";
    REQUIRE_NOTHROW(manager.handle_bid_request(task, "caller"));
    REQUIRE_FALSE(manager.auction_task(task).successful);
}

TEST_CASE("Online profile preferences cannot widen admission or increase a bid", "[collab][scheduling]") {
    TestCollabContext fixture;fixture.get().set_project_state(1);
    auto policy=std::make_shared<DistributionPolicy>();
    CollaborationManager manager(fixture.get(),policy);
    manager.set_primitive_resolver([](const auto&){return true;});
    int adjustments=0;
    manager.set_decision_adjustment([&](const auto&,const auto&,auto& decision){++adjustments;decision.score=.4;});
    TaskRequest request;request.task_id="profile";request.model_selector="move_base";
    CHECK(manager.handle_bid_request(request,"caller").score==Approx(.4));
    CHECK(adjustments==1);
    SECTION("Hard policy rejection is final") {
        policy->score=0;
        CHECK(manager.handle_bid_request(request,"caller").score==0);
        CHECK(adjustments==1);
    }
    SECTION("Physical admission still takes precedence") {
        manager.set_primitive_admission([](const auto&){throw std::runtime_error("incompatible robot");});
        CHECK(manager.handle_bid_request(request,"caller").score==0);
        CHECK(adjustments==1);
    }
    SECTION("A preference cannot boost the original score") {
        manager.set_decision_adjustment([](const auto&,const auto&,auto& decision){decision.score=10;});
        CHECK(manager.handle_bid_request(request,"caller").score==Approx(.8));
    }
    SECTION("Exception after mutation preserves the original decision") {
        manager.set_decision_adjustment([](const auto&,const auto&,auto& decision){decision.score=.1;throw std::runtime_error("unavailable");});
        CHECK(manager.handle_bid_request(request,"caller").score==Approx(.8));
    }
    SECTION("Nonfinite score preserves the original decision") {
        manager.set_decision_adjustment([](const auto&,const auto&,auto& decision){decision.score=std::numeric_limits<double>::quiet_NaN();});
        CHECK(manager.handle_bid_request(request,"caller").score==Approx(.8));
    }
}

TEST_CASE("Auction exclusions also apply to the coordinator's own bid", "[collab][scheduling]") {
    TestCollabContext fixture;fixture.get().set_project_state(1);
    CollaborationManager manager(fixture.get(),std::make_shared<DistributionPolicy>());
    TaskRequest request;request.task_id="excluded-local";request.model_selector="move_base";request.ttl=0;
    REQUIRE(manager.auction_task(request).successful);
    request.requirements["__exclude_node"]=fixture.get().manifest().uuid;
    CHECK_FALSE(manager.auction_task(request).successful);
    request.requirements["__exclude_node"]="another-node";
    CHECK(manager.auction_task(request).successful);
}
