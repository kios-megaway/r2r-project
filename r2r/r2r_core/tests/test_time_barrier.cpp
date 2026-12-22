// TimeBarrier unit testing
//
// Why would you call nullptr context/transport?
// ----------------------------------
// The logical part of the barrier (sign book, arrival count, TTL cut, name decoded, sleep accuracy) does not exist.
// You need a real R2RContext or Zenoh session. Construct a real context for manifest files and webcams.
// You drag the unit test to half a E2E. The section that crosses the node is covered by E2E, where only local syntax is measured.
// The price is for local_uid_ to be empty and broadcast to skip - neither of which affects the decision of this document.
//
// It was designed to avoid the pit.
// -------------------
// "Once it's done," it's hardly distinguishable: sleep (0) will wait. So sleep precision uses skew_us.
// Double-sided (neither early nor too late), signal account with a latched sign instead of " not timed out ".
// The barrier comes with a specific arrival list, not a count -- the same number, but the list is wrong.
// Two times) is what's really gonna happen to bug.

#include "catch.hpp"

#include "r2r/core/time_barrier.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

using r2r::core::BarrierResult;
using r2r::core::TimeBarrier;

namespace {

int64_t sys_now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// context/transport is an empty barrier: a local semantic only.
std::unique_ptr<TimeBarrier> make_bare() {
    return std::make_unique<TimeBarrier>(nullptr, nullptr);
}

}  // namespace

// =============================================================================
// Decoding signal name and time suffix
// =============================================================================

TEST_CASE("split_signal_time 拆出名字与目标时刻", "[barrier]") {
    int64_t t = -1;
    REQUIRE(TimeBarrier::split_signal_time("go@1757000000000000", &t) == "go");
    REQUIRE(t == 1757000000000000LL);

    // No suffix: return name as it is, always 0
    t = -1;
    REQUIRE(TimeBarrier::split_signal_time("go", &t) == "go");
    REQUIRE(t == 0);
}

TEST_CASE("后缀不是数字时不吞掉信号", "[barrier]") {
    // The name is '@' (e. g. step@nodeA) and should not be suffocated as a time hiatus -
    // The cut will keep the wait_for ("step@nodeA") waiting forever and without any fault.
    int64_t t = -1;
    REQUIRE(TimeBarrier::split_signal_time("step@nodeA", &t) == "step@nodeA");
    REQUIRE(t == 0);
}

TEST_CASE("屏障到达公告名可往返解析", "[barrier]") {
    auto sig = TimeBarrier::barrier_signal_name("launch", "node_a");
    std::string name, uuid;
    REQUIRE(TimeBarrier::parse_barrier_signal(sig, &name, &uuid));
    REQUIRE(name == "launch");
    REQUIRE(uuid == "node_a");
}

TEST_CASE("屏障名本身可以含斜杠", "[barrier]") {
    // This is the last '/' boundary, so "fleet/launch" such a layer name cannot be broken.
    auto sig = TimeBarrier::barrier_signal_name("fleet/launch", "node_b");
    std::string name, uuid;
    REQUIRE(TimeBarrier::parse_barrier_signal(sig, &name, &uuid));
    REQUIRE(name == "fleet/launch");
    REQUIRE(uuid == "node_b");
}

TEST_CASE("普通信号不会被误判成屏障公告", "[barrier]") {
    REQUIRE_FALSE(TimeBarrier::parse_barrier_signal("go", nullptr, nullptr));
    REQUIRE_FALSE(TimeBarrier::parse_barrier_signal("__barrier__/", nullptr, nullptr));
    // Missing uuid paragraph
    REQUIRE_FALSE(TimeBarrier::parse_barrier_signal("__barrier__/x", nullptr, nullptr));
}

TEST_CASE("公告名不含时间戳", "[barrier]") {
    // Bulletin every 500ms replay, and the dispatcher replays the signal uuid to heavy. The name with the time stamp will get that.
    // To reassemble the unbridled growth -- running the daemon on this is a memory leak.
    auto a = TimeBarrier::barrier_signal_name("x", "n1");
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto b = TimeBarrier::barrier_signal_name("x", "n1");
    REQUIRE(a == b);
}

// =============================================================================
// wait_until
// =============================================================================

TEST_CASE("目标时刻已过时立即返回并给出迟到量", "[barrier]") {
    auto b = make_bare();
    int64_t past = sys_now_us() - 2'000'000;

    auto r = b->wait_until(past);
    // Intent success rather than failure: the caller almost always wants to continue, and what it needs is "how late."
    REQUIRE(r.reached);
    REQUIRE(r.skew_us > 1'500'000);
    REQUIRE(r.waited_us < 100'000);  // 确实没有真的等
}

TEST_CASE("目标时刻过远时拒绝，疑似单位写错", "[barrier]") {
    auto b = make_bare();
    // 把秒当成微秒 epoch 传进来是最常见的写错方式，结果是等上几十年。
    auto r = b->wait_until(sys_now_us() + 48LL * 3600 * 1000000);
    REQUIRE_FALSE(r.reached);
    REQUIRE(r.reason.find("24") != std::string::npos);
}

TEST_CASE("睡眠精度双侧夹逼", "[barrier]") {
    auto b = make_bare();
    int64_t target = sys_now_us() + 300'000;

    auto r = b->wait_until(target);
    REQUIRE(r.reached);
    // " overslept " and " didn't sleep with ". sleep(0) can pass if it's up.
    // That's why the skew has to be double-sided.
    REQUIRE(r.skew_us >= 0);
    REQUIRE(r.skew_us < 60'000);
    REQUIRE(r.waited_us > 250'000);
}

TEST_CASE("tick 粒度不影响最终精度", "[barrier]") {
    // The target is deliberately between the tick border (50ms tick, etc. 175ms).
    // If you achieve only tick awakening without sleeping at the end, the error will be absorbed into the whole number of 50ms.
    auto b = make_bare();
    int64_t target = sys_now_us() + 175'000;

    auto r = b->wait_until(target);
    REQUIRE(r.reached);
    REQUIRE(r.skew_us >= 0);
    REQUIRE(r.skew_us < 20'000);
}

TEST_CASE("stop 打断正在进行的 wait_until", "[barrier]") {
    auto b = make_bare();
    std::atomic<bool> done{false};
    BarrierResult r;

    std::thread th([&] {
        r = b->wait_until(sys_now_us() + 30'000'000);
        done.store(true);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    b->stop();
    th.join();

    REQUIRE(done.load());
    REQUIRE_FALSE(r.reached);
    REQUIRE(r.reason.find("停止") != std::string::npos);
    // The key finding is that " will soon return to ": this is 30 seconds without interrupting.
    REQUIRE(r.waited_us < 3'000'000);
}

// =============================================================================
// wait_for_signal
// =============================================================================

TEST_CASE("信号先到、等待者后来仍能拿到", "[barrier]") {
    // The "signs before waiting" in the distribution are normal, not border situations.
    // And who starts first becomes a race -- and failure takes the form of silence.
    auto b = make_bare();
    b->on_signal("ready", true, "peer");

    auto r = b->wait_for_signal("ready", 500'000);
    REQUIRE(r.reached);
    REQUIRE(r.latched);          // 走的是账本命中，不是"碰巧没超时"
    REQUIRE(r.waited_us < 100'000);
}

TEST_CASE("等待中到达的信号能唤醒等待者", "[barrier]") {
    auto b = make_bare();
    BarrierResult r;
    std::thread th([&] { r = b->wait_for_signal("late", 5'000'000); });

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    b->on_signal("late", true, "peer");
    th.join();

    REQUIRE(r.reached);
    REQUIRE_FALSE(r.latched);  // It's a real blockage this time.
    REQUIRE(r.waited_us > 150'000);
    REQUIRE(r.waited_us < 2'000'000);
}

TEST_CASE("等不到信号则超时", "[barrier]") {
    auto b = make_bare();
    auto r = b->wait_for_signal("never", 300'000);
    REQUIRE_FALSE(r.reached);
    REQUIRE(r.reason.find("超时") != std::string::npos);
    REQUIRE(r.waited_us > 250'000);
}

TEST_CASE("失败信号不解除等待", "[barrier]") {
    // emit_fail 之类的失败信号不该让 wait_for 通过 —— 否则"等某步成功"
    // 会在那步失败时也照样往下走。
    auto b = make_bare();
    b->on_signal("maybe", false, "peer");

    auto r = b->wait_for_signal("maybe", 250'000);
    REQUIRE_FALSE(r.reached);
}

TEST_CASE("带时刻后缀的信号会对齐到该时刻才放行", "[barrier]") {
    // trigger commands. The nodes recover at the same time.
    // Instead of recovering when each received the message -- this is the interface between the barrier and the time.
    auto b = make_bare();
    int64_t release = sys_now_us() + 400'000;
    b->on_signal("go@" + std::to_string(release), true, "peer");

    auto r = b->wait_for_signal("go", 5'000'000);
    REQUIRE(r.reached);
    REQUIRE(r.latched);
    REQUIRE(r.target_us == release);
    // 判据落在"是否真的等到了那个时刻"上：只看 reached 无法区分
    // 立即放行与对齐放行。
    REQUIRE(r.waited_us > 300'000);
    REQUIRE(r.skew_us >= 0);
    REQUIRE(r.skew_us < 60'000);
}

TEST_CASE("已过的时刻后缀不会造成额外等待", "[barrier]") {
    auto b = make_bare();
    b->on_signal("go@" + std::to_string(sys_now_us() - 1'000'000), true, "peer");

    auto r = b->wait_for_signal("go", 5'000'000);
    REQUIRE(r.reached);
    REQUIRE(r.waited_us < 100'000);
}

// =============================================================================
// barrier (multipoint meeting)
// =============================================================================

TEST_CASE("单节点屏障立即达成", "[barrier]") {
    auto b = make_bare();
    auto r = b->barrier("solo", 1, 1'000'000);
    REQUIRE(r.reached);
    REQUIRE(r.expected == 1);
    REQUIRE(r.arrived.size() == 1);
    REQUIRE(r.waited_us < 100'000);
}

TEST_CASE("等到对端到达公告才达成", "[barrier]") {
    auto b = make_bare();
    BarrierResult r;
    std::thread th([&] { r = b->barrier("launch", 2, 5'000'000); });

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    b->on_signal(TimeBarrier::barrier_signal_name("launch", "node_b"), true, "node_b");
    th.join();

    REQUIRE(r.reached);
    REQUIRE(r.arrived.size() == 2);
    // 名单而非计数：把自己数两遍也能凑出 2，那是真实会发生的 bug。
    REQUIRE(std::find(r.arrived.begin(), r.arrived.end(), "node_b") != r.arrived.end());
    REQUIRE(r.waited_us > 150'000);
}

TEST_CASE("同一节点重复公告不重复计数", "[barrier]") {
    // The announcement is normal for every 500ms replay. By uuid, it's a prerequisite for " to meet "'s decision.
    // Otherwise, a node can be played three times and the expected=3 barrier can be forged.
    auto b = make_bare();
    for (int i = 0; i < 5; ++i) {
        b->on_signal(TimeBarrier::barrier_signal_name("dup", "node_b"), true, "node_b");
    }

    auto r = b->barrier("dup", 3, 300'000);
    REQUIRE_FALSE(r.reached);
    REQUIRE(r.arrived.size() == 2);  // 自己 + node_b，不是 1 + 5
}

TEST_CASE("超时后列出未到达的节点", "[barrier]") {
    auto b = make_bare();
    auto r = b->barrier("wait3", 3, 300'000);
    REQUIRE_FALSE(r.reached);
    REQUIRE(r.expected == 3);
    REQUIRE(r.arrived.size() == 1);
    REQUIRE(r.reason.find("超时") != std::string::npos);
}

TEST_CASE("陈旧到达记录会被剪掉", "[barrier]") {
    // The name of the barrier will be reused (two times the same task, two CLI hands).
    // Once in the second round, the " has arrived at " -- the barrier is silent and appears to be completely normal.
    // This is the most important item in this document: the form of invalidity is a false success, not a failure.
    auto b = make_bare();
    b->on_signal(TimeBarrier::barrier_signal_name("reuse", "ghost"), true, "ghost");

    // TTL is 3x500ms; after it, the record should no longer be counted as "present."
    std::this_thread::sleep_for(std::chrono::milliseconds(1700));

    auto r = b->barrier("reuse", 2, 300'000);
    REQUIRE_FALSE(r.reached);       // ghost 已离场，凑不出 2
    REQUIRE(r.pruned_stale == 1);
    REQUIRE(r.arrived.size() == 1);
}

TEST_CASE("TTL 内的早到者仍算在场", "[barrier]") {
    // 与上一条互为对照。若实现改成"进入屏障时一律清空"，上一条会通过而这条
    // 会失败 —— 而对端先到在分布式里是常态，把它清掉就变成了谁先到的竞态。
    auto b = make_bare();
    b->on_signal(TimeBarrier::barrier_signal_name("early", "node_b"), true, "node_b");

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    auto r = b->barrier("early", 2, 500'000);
    REQUIRE(r.reached);
    REQUIRE(r.pruned_stale == 0);
    REQUIRE(r.waited_us < 100'000);
}

TEST_CASE("不同屏障名之间互不干扰", "[barrier]") {
    auto b = make_bare();
    b->on_signal(TimeBarrier::barrier_signal_name("alpha", "node_b"), true, "node_b");

    auto r = b->barrier("beta", 2, 250'000);
    REQUIRE_FALSE(r.reached);
    REQUIRE(r.arrived.size() == 1);
}

TEST_CASE("stop 打断正在进行的 barrier", "[barrier]") {
    auto b = make_bare();
    BarrierResult r;
    std::thread th([&] { r = b->barrier("hang", 5, 30'000'000); });

    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    b->stop();
    th.join();

    REQUIRE_FALSE(r.reached);
    REQUIRE(r.waited_us < 3'000'000);
}

TEST_CASE("停止后不再接受新的等待", "[barrier]") {
    auto b = make_bare();
    b->stop();

    auto r1 = b->wait_until(sys_now_us() + 5'000'000);
    REQUIRE_FALSE(r1.reached);
    REQUIRE(r1.waited_us < 500'000);

    auto r2 = b->wait_for_signal("x", 5'000'000);
    REQUIRE_FALSE(r2.reached);
    REQUIRE(r2.waited_us < 500'000);
}

// =============================================================================
// Credibility of time benchmarks
// =============================================================================

TEST_CASE("无上下文时不冒充时间权威", "[barrier]") {
    // The upper limit for the accuracy of the barrier is the mass of time synchronisation. Both signs are false.
    // "Cluster Time" only makes sense in this node -- it has to be seen by the caller.
    // Otherwise, it would be wrong to think that the node has been aligned.
    auto b = make_bare();
    auto r = b->wait_until(sys_now_us() + 50'000);
    REQUIRE(r.reached);
    REQUIRE_FALSE(r.ntp_authority);
    REQUIRE_FALSE(r.cluster_synced);
}

TEST_CASE("Per-client cancellation interrupts only its wait", "[barrier][regression]") {
    auto b = make_bare();
    std::atomic<bool> cancelled{false};
    auto check = [&]() { return cancelled.load(); };
    BarrierResult result;
    SECTION("signal") {
        std::thread waiter([&] { result = b->wait_for_signal("disconnected", 30'000'000, check); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        cancelled = true;
        waiter.join();
    }
    SECTION("time") {
        std::thread waiter([&] { result = b->wait_until(sys_now_us() + 30'000'000, check); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        cancelled = true;
        waiter.join();
    }
    SECTION("rendezvous") {
        std::thread waiter([&] { result = b->barrier("disconnected", 5, 30'000'000, check); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        cancelled = true;
        waiter.join();
    }
    REQUIRE_FALSE(result.reached);
    REQUIRE(result.waited_us < 1'000'000);
    // Cancelling one request must not permanently stop the shared barrier.
    REQUIRE(b->wait_until(sys_now_us() + 10'000).reached);
}
