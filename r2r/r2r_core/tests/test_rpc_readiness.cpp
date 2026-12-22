#include "catch.hpp"
#include "r2r/core/bounded_executor.hpp"
#include "r2r/core/rpc_execution.hpp"
#include "r2r/core/worker_pipe_codec.hpp"
#include "r2r/core/r2r_context.hpp"
#include "r2r/collab/collaboration_manager.hpp"
#include <future>
#include <unistd.h>
#include <atomic>
using namespace r2r::core;
using namespace std::chrono_literals;
namespace { struct Pipe {int fd[2]; Pipe(){if(pipe(fd)) throw std::runtime_error("pipe");} ~Pipe(){close(fd[0]);close(fd[1]);}}; }
TEST_CASE("Bounded RPC executor rejects overload and never runs on submitter", "[rpc]") {
    BoundedExecutor executor(1,1);
    std::promise<void> started, unblock;
    auto release = unblock.get_future().share();
    auto caller = std::this_thread::get_id(); std::thread::id worker;
    REQUIRE(executor.submit([&] { worker=std::this_thread::get_id(); started.set_value();release.wait(); }));
    started.get_future().wait();
    CHECK(worker != caller);
    CHECK(executor.submit([]{}));
    CHECK_FALSE(executor.submit([]{}));
    unblock.set_value();executor.stop();
    CHECK_FALSE(executor.submit([]{}));
}
TEST_CASE("RPC executor drops pending work before stop and survives exceptions", "[rpc]") {
    BoundedExecutor executor(1,2); std::promise<void> started, unblock;
    auto release=unblock.get_future().share();std::atomic<bool> pending_ran{false};
    executor.submit([&]{started.set_value();release.wait();});started.get_future().wait();
    executor.submit([&]{pending_ran=true;});
    auto stop=std::async(std::launch::async,[&]{executor.stop();});
    std::this_thread::sleep_for(30ms);unblock.set_value();stop.get();
    CHECK_FALSE(pending_ran.load());
    BoundedExecutor again(1,4);std::promise<void> survived;
    again.submit([]{throw std::runtime_error("request failed");});
    again.submit([&]{survived.set_value();});
    CHECK(survived.get_future().wait_for(1s)==std::future_status::ready);
}
TEST_CASE("RPC deadline survives callback propagation and scope restores thread state", "[rpc]") {
    std::atomic<bool> running{true};std::function<bool()> cancelled;
    CHECK_FALSE(RpcExecutionScope::cancellation()());
    {
        RpcExecutionScope scope(std::chrono::steady_clock::now()+30ms,&running);
        cancelled=RpcExecutionScope::cancellation();CHECK_FALSE(cancelled());
        std::this_thread::sleep_for(40ms);CHECK(cancelled());
    }
    CHECK_FALSE(RpcExecutionScope::cancellation()());
    { RpcExecutionScope scope(RpcExecutionScope::Clock::time_point::max(),&running);
      running=false;CHECK(RpcExecutionScope::cancellation()()); }
}
TEST_CASE("Worker pipe can cancel empty and partial result frames", "[rpc][pipe]") {
    Pipe p;WorkerPipeMessage result;std::string err;
    SECTION("no result") {}
    SECTION("partial prelude") {const char prefix[]={'R','2','R','P'};REQUIRE(write_all(p.fd[1],prefix,4));}
    auto start=std::chrono::steady_clock::now();auto deadline=start+60ms;
    CHECK_FALSE(read_pipe_message(p.fd[0],result,&err,[&]{return std::chrono::steady_clock::now()>=deadline;}));
    CHECK(err=="cancelled");CHECK(std::chrono::steady_clock::now()-start<500ms);
}
TEST_CASE("Worker input pipe cancels when child stops reading a large input", "[rpc][pipe]") {
    Pipe p;std::string payload(1024*1024,'x'),err;
    auto start=std::chrono::steady_clock::now();auto deadline=start+60ms;
    CHECK_FALSE(write_all(p.fd[1],payload.data(),payload.size(),&err,[&]{return std::chrono::steady_clock::now()>=deadline;}));
    CHECK(err=="cancelled");CHECK(std::chrono::steady_clock::now()-start<500ms);
}
TEST_CASE("Auction waits for known starting node before applying group capability filters", "[readiness]") {
    ContextConfig cfg;cfg.node_uuid="rpc_ready_unit";R2RContext context(cfg);REQUIRE(context.init());
    r2r::collab::CollaborationManager collab(context);int polls=0,bids=0;
    collab.set_peer_lookup([&]{ ++polls;return std::vector<r2r::collab::PeerNode>{{"target","127.0.0.1",0,polls<3?std::vector<std::string>{}:std::vector<std::string>{"workers"},polls>=3,polls<3}}; });
    collab.set_bid_sender([&](const std::string&,int,const r2r::collab::TaskRequest&){++bids;r2r::collab::BidResult bid;bid.score=1.0;return std::optional<r2r::collab::BidResult>(bid);});
    r2r::collab::TaskRequest task;task.requirements={{"uuid","target"},{"group","workers"}};
    auto result=collab.auction_task(task);CHECK(result.successful);CHECK(result.winner_uid=="target");CHECK(polls>=3);CHECK(bids==1);
    context.set_project_state(0);CHECK_FALSE(context.project_ready());CHECK(context.project_starting());
    context.set_project_state(2);CHECK_FALSE(context.project_ready());CHECK_FALSE(context.project_starting());
    CHECK(collab.handle_bid_request(task,"unit").score==0);
}
TEST_CASE("Failed nodes do not trigger readiness wait or receive bids", "[readiness]") {
    ContextConfig cfg;cfg.node_uuid="rpc_failed_unit";R2RContext context(cfg);REQUIRE(context.init());
    r2r::collab::CollaborationManager collab(context);int bids=0;
    collab.set_peer_lookup([]{return std::vector<r2r::collab::PeerNode>{{"failed","127.0.0.1",0,{"workers"},false,false}};});
    collab.set_bid_sender([&](const std::string&,int,const r2r::collab::TaskRequest&){++bids;return std::optional<r2r::collab::BidResult>{};});
    r2r::collab::TaskRequest task;task.requirements={{"uuid","failed"}};
    auto start=std::chrono::steady_clock::now();CHECK_FALSE(collab.auction_task(task).successful);CHECK(bids==0);CHECK(std::chrono::steady_clock::now()-start<1s);
}
TEST_CASE("Starting node discovery expiry is not mistaken for readiness", "[readiness]") {
    ContextConfig cfg;cfg.node_uuid="rpc_expiry_unit";R2RContext context(cfg);REQUIRE(context.init());
    r2r::collab::CollaborationManager collab(context);int polls=0;
    collab.set_peer_lookup([&]{++polls;
        if(polls==2) return std::vector<r2r::collab::PeerNode>{};
        return std::vector<r2r::collab::PeerNode>{{"target","127.0.0.1",0,{},polls>=3,polls<3}};
    });
    collab.set_bid_sender([](const std::string&,int,const r2r::collab::TaskRequest&){r2r::collab::BidResult bid;bid.score=1;return std::optional<r2r::collab::BidResult>{bid};});
    r2r::collab::TaskRequest task;task.requirements={{"uuid","target"}};
    CHECK(collab.auction_task(task).successful);CHECK(polls>=3);
}
TEST_CASE("Readiness wait is cancelled promptly instead of waiting full timeout", "[readiness]") {
    ContextConfig cfg;cfg.node_uuid="rpc_cancel_ready_unit";R2RContext context(cfg);REQUIRE(context.init());
    r2r::collab::CollaborationManager collab(context);int polls=0;
    collab.set_peer_lookup([&]{++polls;return std::vector<r2r::collab::PeerNode>{{"target","127.0.0.1",0,{},false,true}};});
    r2r::collab::TaskRequest task;task.requirements={{"uuid","target"}};task.cancelled=[&]{return polls>=3;};
    auto start=std::chrono::steady_clock::now();auto result=collab.auction_task(task);
    CHECK_FALSE(result.successful);CHECK(result.failure_reason.find("cancelled")!=std::string::npos);CHECK(std::chrono::steady_clock::now()-start<1s);
}

TEST_CASE("Explicit local placement skips discovery but rechecks local readiness", "[readiness]") {
    ContextConfig cfg;
    cfg.node_uuid = "local_fast_unit";
    R2RContext context(cfg);
    REQUIRE(context.init());
    r2r::collab::CollaborationManager collab(context);
    int lookups = 0, bids = 0;
    collab.set_peer_lookup([&] {
        ++lookups;
        return std::vector<r2r::collab::PeerNode>{{"remote", "127.0.0.1", 0, {}, true, false}};
    });
    collab.set_bid_sender([&](const std::string&, int, const r2r::collab::TaskRequest&) {
        ++bids;
        return std::optional<r2r::collab::BidResult>{};
    });
    r2r::collab::TaskRequest task;
    task.model_selector = "nonexistent";
    task.requirements = {{"uuid", context.manifest().uuid}};
    collab.auction_task(task);
    CHECK(lookups == 0);
    CHECK(bids == 0);
    context.set_project_state(2);
    CHECK_FALSE(collab.auction_task(task).successful);
    CHECK(lookups == 0);
    context.set_project_state(1);
    task.requirements.clear();
    collab.auction_task(task);
    CHECK(lookups > 0);
}

TEST_CASE("Version availability filters local and remote bids before policy evaluation", "[versions][auction]") {
    struct Policy final : r2r::collab::ISchedulerPolicy {
        int calls=0;
        std::string selected;
        std::string name() const override { return "version-test"; }
        bool init(const nlohmann::json&) override { return true; }
        r2r::collab::PolicyDecision evaluate(const r2r::collab::TaskRequest& task,
                const r2r::ResourceStatus&, const r2r::LinkState&, const R2RContext&) override {
            ++calls;selected=task.model_selector;
            r2r::collab::PolicyDecision result;result.score=1;return result;
        }
    };
    ContextConfig cfg;cfg.node_uuid="version_bid_unit";
    R2RContext context(cfg);REQUIRE(context.init());context.set_project_state(1);
    auto policy=std::make_shared<Policy>();
    r2r::collab::CollaborationManager collab(context,policy);
    collab.set_primitive_resolver([](const std::string& ref){return ref=="R2R.Test.Release@2.0.0";});
    r2r::collab::TaskRequest request;request.model_selector="R2R.Test.Release@1.0.0";
    request.requirements={{"uuid",context.manifest().uuid}};
    CHECK_FALSE(collab.auction_task(request).successful);
    CHECK(collab.handle_bid_request(request,"requester").score==0);
    CHECK(policy->calls==0);
    request.model_selector="R2R.Test.Release@2.0.0";
    CHECK(collab.auction_task(request).successful);
    CHECK(collab.handle_bid_request(request,"requester").score==1);
    CHECK(policy->selected=="R2R.Test.Release");
    CHECK(policy->calls==2);
    collab.set_primitive_resolver([](const std::string&)->bool{throw std::runtime_error("invalid declaration");});
    CHECK_FALSE(collab.auction_task(request).successful);
    CHECK(policy->calls==2);
}
