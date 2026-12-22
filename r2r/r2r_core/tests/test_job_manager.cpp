/**
 * @file test_job_manager.cpp
 * @brief JobManager module test: Injection clock + false scheduler without touching the network and Python.
 */

#include "catch.hpp"
#include "r2r/core/job_manager.hpp"

#include <chrono>
#include <ctime>
#include <thread>
#include <filesystem>
#include <fstream>

using namespace r2r::core;
using json = nlohmann::json;

namespace {

// Fake scheduler: record subtask and cancellation; end() is called explicitly by test at the end of session
struct Fake {
    std::vector<std::pair<std::string, std::string>> submits;  // task, sid
    std::vector<std::string> cancels;
    std::vector<json> events;
    int n = 0;
    bool fail_submit = false;
    int submit_sleep_ms = 0;  // Simulates real subtask time (compilation of competitive window +)
    bool ca = true;
    JobManager* jm = nullptr;
    bool cancel_ends = true;  // Cancerel Synchronizeback (simulation TaskScheduler::cancel_session)

    JobHooks hooks() {
        JobHooks h;
        h.submit = [this](const std::string& task, const json&, std::string* sid, std::string* err) {
            if (submit_sleep_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(submit_sleep_ms));
            *sid = "s" + std::to_string(++n);
            submits.emplace_back(task, *sid);
            if (fail_submit) {
                *err = "boom";
                return false;
            }
            return true;
        };
        h.cancel = [this](const std::string& sid) {
            cancels.push_back(sid);
            if (cancel_ends && jm) jm->on_session_end(sid, "CANCELLED", "cancelled");
        };
        h.has_task = [](const std::string& t) { return t != "missing"; };
        h.is_ca = [this] { return ca; };
        h.on_event = [this](const json& e) { events.push_back(e); };
        return h;
    }
    std::string last_sid() const { return submits.empty() ? "" : submits.back().second; }
    int count(const std::string& ev) const {
        int c = 0;
        for (const auto& e : events) c += e.value("event", "") == ev;
        return c;
    }
};

JobSpec boot(const std::string& id, const std::string& task) {
    JobSpec s;
    s.id = id;
    s.task = task;
    s.trigger = "boot";
    s.ready_delay_s = 1;
    return s;
}

JobClock at(int64_t wall, int64_t ms) { return JobClock{wall, ms}; }

json find_job(JobManager& jm, const std::string& id) {
    bool ok;
    std::string msg;
    json l = jm.handle("job_list", json::object(), ok, msg);
    for (const auto& j : l["jobs"])
        if (j["id"] == id) return j;
    return json();
}

}  // namespace

TEST_CASE("CronExpr - 解析与下次触发", "[job]") {
    CronExpr c;
    std::string err;
    REQUIRE(CronExpr::parse("0 2 * * *", true, c, &err));
    // 2026-10-14 00:00:00 UTC
    const int64_t base = 1791936000;
    REQUIRE(c.next_after(base) == base + 2 * 3600);
    REQUIRE(c.next_after(base + 2 * 3600) == base + 26 * 3600);  // Strictly later than

    REQUIRE(CronExpr::parse("*/15 * * * *", true, c, &err));
    REQUIRE(c.next_after(base + 1) == base + 15 * 60);

    // Wednesday (2026-10-14 is Wednesday) matches any of the 1st
    REQUIRE(CronExpr::parse("0 0 1 * 3", true, c, &err));
    REQUIRE(c.next_after(base - 60) == base);

    REQUIRE_FALSE(CronExpr::parse("0 2 * *", true, c, &err));
    REQUIRE_FALSE(CronExpr::parse("61 * * * *", true, c, &err));
    REQUIRE_FALSE(CronExpr::parse("a * * * *", true, c, &err));
}

TEST_CASE("JobManager - 校验", "[job]") {
    Fake f;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec bad_task = boot("a", "missing");
    JobSpec bad_after = boot("b", "t");
    bad_after.after = {"nope"};
    JobSpec cyc1 = boot("c1", "t"), cyc2 = boot("c2", "t");
    cyc1.after = {"c2"};
    cyc2.after = {"c1"};
    JobSpec bad_cron;
    bad_cron.id = "d"; bad_cron.task = "t"; bad_cron.trigger = "cron"; bad_cron.cron_expr = "x";
    JobSpec ok = boot("ok", "t");
    auto errs = jm.load({bad_task, bad_after, cyc1, cyc2, bad_cron, ok}, "", at(1000, 0));
    REQUIRE(errs.size() == 5);
    bool k;
    std::string m;
    REQUIRE(jm.handle("job_list", json::object(), k, m)["jobs"].size() == 1);
}

TEST_CASE("JobManager - boot 顺序与就绪", "[job]") {
    Fake f;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec cam = boot("camera", "cam_task");
    JobSpec det = boot("perception", "det_task");
    det.after = {"camera"};
    jm.load({det, cam}, "", at(1000, 0));  // The order was deliberately reversed.

    jm.tick(at(1000, 0));
    REQUIRE(f.submits.size() == 1);
    REQUIRE(f.submits[0].first == "cam_task");
    jm.tick(at(1000, 500));  // camera's not ready, not downstream.
    REQUIRE(f.submits.size() == 1);
    jm.tick(at(1001, 1000));  // camera Ready, go downstream.
    REQUIRE(f.submits.size() == 2);
    REQUIRE(f.submits[1].first == "det_task");
    REQUIRE(find_job(jm, "camera")["state"] == "ready");
}

TEST_CASE("JobManager - 重启退避与 CRASHLOOP", "[job]") {
    Fake f;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec s = boot("svc", "t");
    s.restart_on = "failure";
    s.backoff_init_ms = 1000;
    s.backoff_max_ms = 4000;
    s.restart_max = 3;
    s.restart_window_s = 600;
    jm.load({s}, "", at(1000, 0));

    int64_t t = 0;
    jm.tick(at(1000, t));
    REQUIRE(f.submits.size() == 1);
    const int64_t expect_backoff[] = {1000, 2000, 4000};
    for (int i = 0; i < 3; ++i) {
        jm.on_session_end(f.last_sid(), "FAILED", "crash");
        REQUIRE(f.count("restarting") == i + 1);
        jm.tick(at(1000, t + expect_backoff[i] - 1));
        REQUIRE(f.submits.size() == static_cast<size_t>(i + 1));  // He's not here.
        t += expect_backoff[i];
        jm.tick(at(1000, t));
        REQUIRE(f.submits.size() == static_cast<size_t>(i + 2));
    }
    jm.on_session_end(f.last_sid(), "FAILED", "crash");
    REQUIRE(f.count("crashloop") == 1);
    jm.tick(at(2000, t + 100000));
    REQUIRE(f.submits.size() == 4);
    REQUIRE(find_job(jm, "svc")["state"] == "crashloop");

    bool ok;
    std::string msg;
    jm.handle("job_reset", {{"id", "svc"}}, ok, msg);
    REQUIRE(ok);
    jm.tick(at(2000, t + 100001));
    REQUIRE(f.submits.size() == 5);
}

TEST_CASE("JobManager - COMPLETED 在 failure 策略下不重启，always 重启", "[job]") {
    Fake f;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec a = boot("a", "t");
    a.restart_on = "failure";
    JobSpec b = boot("b", "t");
    b.restart_on = "always";
    jm.load({a, b}, "", at(1000, 0));
    jm.tick(at(1000, 0));
    REQUIRE(f.submits.size() == 2);
    jm.on_session_end("s1", "COMPLETED", "");
    jm.on_session_end("s2", "COMPLETED", "");
    jm.tick(at(1000, 5000));
    REQUIRE(f.submits.size() == 3);  // Restart only b
}

TEST_CASE("JobManager - job stop 不触发重启", "[job]") {
    Fake f;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec s = boot("svc", "t");
    s.restart_on = "always";
    jm.load({s}, "", at(1000, 0));
    jm.tick(at(1000, 0));
    bool ok;
    std::string msg;
    jm.handle("job_stop", {{"id", "svc"}}, ok, msg);
    REQUIRE(f.cancels.size() == 1);
    jm.tick(at(1000, 60000));
    REQUIRE(f.submits.size() == 1);
    jm.handle("job_run", {{"id", "svc"}}, ok, msg);
    jm.tick(at(1000, 60001));
    REQUIRE(f.submits.size() == 2);
}

TEST_CASE("JobManager - 启动失败", "[job]") {
    Fake f;
    f.fail_submit = true;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec s = boot("svc", "t");
    s.restart_on = "failure";
    s.backoff_init_ms = 500;
    jm.load({s}, "", at(1000, 0));
    jm.tick(at(1000, 0));
    REQUIRE(f.count("restarting") == 1);
    REQUIRE(find_job(jm, "svc")["last_result"] == "FAILED");
}

TEST_CASE("JobManager - interval 与 overlap", "[job]") {
    for (const std::string mode : {"skip", "queue", "replace"}) {
        Fake f;
        JobManager jm(f.hooks());
        f.jm = &jm;
        JobSpec s;
        s.id = "p"; s.task = "t"; s.trigger = "interval"; s.every_s = 10; s.overlap = mode;
        jm.load({s}, "", at(1000, 0));
        jm.tick(at(1005, 5000));
        REQUIRE(f.submits.empty());
        jm.tick(at(1010, 10000));
        REQUIRE(f.submits.size() == 1);
        jm.tick(at(1020, 20000));  // Last time I was running.
        if (mode == "skip") {
            REQUIRE(f.submits.size() == 1);
            REQUIRE(f.count("skipped") == 1);
            jm.on_session_end("s1", "COMPLETED", "");
            jm.tick(at(1021, 21000));
            REQUIRE(f.submits.size() == 1);
        } else if (mode == "queue") {
            REQUIRE(f.cancels.empty());
            jm.on_session_end("s1", "COMPLETED", "");
            jm.tick(at(1021, 21000));
            REQUIRE(f.submits.size() == 2);
        } else {
            REQUIRE(f.cancels == std::vector<std::string>{"s1"});
            jm.tick(at(1021, 21000));
            REQUIRE(f.submits.size() == 2);
        }
    }
}

TEST_CASE("JobManager - timeout", "[job]") {
    Fake f;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec s;
    s.id = "p"; s.task = "t"; s.trigger = "manual"; s.timeout_s = 3;
    jm.load({s}, "", at(1000, 0));
    bool ok;
    std::string msg;
    jm.handle("job_run", {{"id", "p"}}, ok, msg);
    jm.tick(at(1000, 0));
    REQUIRE(f.submits.size() == 1);
    jm.tick(at(1003, 3000));
    REQUIRE(f.cancels.size() == 1);
    REQUIRE(find_job(jm, "p")["last_result"] == "TIMEOUT");
}

TEST_CASE("JobManager - cron、时钟跳变与 catchup", "[job]") {
    const int64_t base = 1791936000;  // 2026-10-14 00:00 UTC
    SECTION("正常触发一次，跳变不重复") {
        Fake f;
        JobManager jm(f.hooks());
        f.jm = &jm;
        JobSpec s;
        s.id = "c"; s.task = "t"; s.trigger = "cron"; s.cron_expr = "0 2 * * *"; s.tz = "UTC";
        jm.load({s}, "", at(base, 0));
        jm.tick(at(base + 7199, 7199000));
        REQUIRE(f.submits.empty());
        jm.tick(at(base + 7200, 7200000));
        REQUIRE(f.submits.size() == 1);
        jm.on_session_end("s1", "COMPLETED", "");
        jm.tick(at(base + 3600, 7201000));   // Clock Jumpback 1 Hours
        jm.tick(at(base + 7200, 10801000));  // Go to 02:00 again.
        REQUIRE(f.submits.size() == 1);
    }
    SECTION("向前跳过触发点：catchup none 不补") {
        Fake f;
        JobManager jm(f.hooks());
        f.jm = &jm;
        JobSpec s;
        s.id = "c"; s.task = "t"; s.trigger = "cron"; s.cron_expr = "0 2 * * *"; s.tz = "UTC";
        jm.load({s}, "", at(base, 0));
        jm.tick(at(base, 0));
        jm.tick(at(base + 3 * 3600, 1000));  // 1 clock forwards on walls in seconds 3 hours
        REQUIRE(f.submits.empty());
        REQUIRE(f.count("skipped") == 1);
    }
    SECTION("停机期间错过：catchup once 只补一次") {
        const std::string sp = "/tmp/r2r_test_jobs_state.json";
        std::filesystem::remove(sp);
        JobSpec s;
        s.id = "c"; s.task = "t"; s.trigger = "cron"; s.cron_expr = "0 * * * *"; s.tz = "UTC"; s.catchup = "once";
        {
            Fake f;
            JobManager jm(f.hooks());
            f.jm = &jm;
            jm.load({s}, sp, at(base, 0));
            jm.tick(at(base + 3600, 3600000));
            REQUIRE(f.submits.size() == 1);
            jm.on_session_end("s1", "COMPLETED", "");
        }
        Fake f;
        JobManager jm(f.hooks());
        f.jm = &jm;
        jm.load({s}, sp, at(base + 5 * 3600 + 30, 0));  // Missed 4 a few times
        jm.tick(at(base + 5 * 3600 + 30, 0));
        REQUIRE(f.submits.size() == 1);
        jm.on_session_end("s1", "COMPLETED", "");
        jm.tick(at(base + 5 * 3600 + 31, 1000));
        REQUIRE(f.submits.size() == 1);
        std::filesystem::remove(sp);
    }
}

TEST_CASE("JobManager - 持久化 disable 与历史", "[job]") {
    const std::string sp = "/tmp/r2r_test_jobs_state2.json";
    std::filesystem::remove(sp);
    JobSpec s = boot("svc", "t");
    {
        Fake f;
        JobManager jm(f.hooks());
        f.jm = &jm;
        jm.load({s}, sp, at(1000, 0));
        jm.tick(at(1000, 0));
        bool ok;
        std::string msg;
        jm.handle("job_disable", {{"id", "svc"}}, ok, msg);
        REQUIRE(ok);
        jm.shutdown();
    }
    Fake f;
    JobManager jm(f.hooks());
    f.jm = &jm;
    jm.load({s}, sp, at(2000, 0));
    jm.tick(at(2000, 0));
    REQUIRE(f.submits.empty());
    REQUIRE(find_job(jm, "svc")["state"] == "disabled");
    bool ok;
    std::string msg;
    json h = jm.handle("job_history", {{"id", "svc"}}, ok, msg);
    REQUIRE(h["history"].size() == 1);
    REQUIRE(h["history"][0]["result"] == "CANCELLED");
    std::filesystem::remove(sp);
}

TEST_CASE("JobManager - scope cluster 只由 CA 触发", "[job]") {
    Fake f;
    f.ca = false;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec s;
    s.id = "c"; s.task = "t"; s.trigger = "interval"; s.every_s = 10; s.scope = "cluster";
    jm.load({s}, "", at(1000, 0));
    jm.tick(at(1010, 10000));
    REQUIRE(f.submits.empty());
    REQUIRE(find_job(jm, "c")["state"] == "standby");
}

TEST_CASE("JobManager - shutdown 逆序取消", "[job]") {
    Fake f;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec a = boot("a", "t"), b = boot("b", "t");
    b.after = {"a"};
    b.restart_on = "always";
    jm.load({a, b}, "", at(1000, 0));
    jm.tick(at(1000, 0));
    jm.tick(at(1001, 1000));
    REQUIRE(f.submits.size() == 2);
    jm.shutdown();
    REQUIRE(f.cancels == std::vector<std::string>{"s2", "s1"});
    jm.tick(at(1100, 100000));
    REQUIRE(f.submits.size() == 2);  // Do not restart after closing
}

TEST_CASE("JobManager - 解析 jobs.yaml", "[job]") {
    const std::string p = "/tmp/r2r_test_jobs.yaml";
    std::ofstream(p) << R"(jobs:
  - id: camera
    task: cam
    trigger: { type: boot }
    restart: { on: failure, backoff_ms: [500, 8000], max: 4, window_s: 60 }
  - id: nightly
    task: up
    trigger: { type: cron, expr: "0 2 * * *", tz: UTC }
    scope: cluster
    overlap: queue
    args: { level: "info", n: 3 }
)";
    std::vector<std::string> errs;
    auto specs = JobManager::parse_yaml(p, errs);
    REQUIRE(errs.empty());
    REQUIRE(specs.size() == 2);
    REQUIRE(specs[0].restart_on == "failure");
    REQUIRE(specs[0].backoff_init_ms == 500);
    REQUIRE(specs[0].backoff_max_ms == 8000);
    REQUIRE(specs[1].cron_expr == "0 2 * * *");
    REQUIRE(specs[1].args["n"] == 3);
    REQUIRE(specs[1].args["level"] == "info");
    REQUIRE(JobManager::parse_yaml("/tmp/does_not_exist_jobs.yaml", errs).empty());
    std::filesystem::remove(p);
}

TEST_CASE("JobManager - quiesce 暂停调度，load 后恢复", "[job]") {
    Fake f;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec a = boot("a", "t");
    a.restart_on = "always";
    jm.load({a}, "", at(1000, 0));
    jm.tick(at(1000, 0));
    REQUIRE(f.submits.size() == 1);
    REQUIRE(jm.owns_session("s1"));
    REQUIRE(jm.quiesce() == 0);          // Synchronise End After Cancel
    REQUIRE(f.cancels == std::vector<std::string>{"s1"});
    REQUIRE_FALSE(jm.owns_session("s1"));
    jm.tick(at(1100, 100000));
    REQUIRE(f.submits.size() == 1);      // Do not restart during pause, do not trigger
    jm.load({a}, "", at(1200, 200000));  // Resume after reloading, Boot reboot
    jm.tick(at(1200, 200000));
    REQUIRE(f.submits.size() == 2);
}

TEST_CASE("JobManager - ready.delay_s 不含提交耗时", "[job]") {
    Fake f;
    f.submit_sleep_ms = 400;
    JobManager jm(f.hooks());
    f.jm = &jm;
    JobSpec svc = boot("svc", "svc_task");   // ready_delay_s = 1
    JobSpec dep = boot("dep", "dep_task");
    dep.after = {"svc"};
    jm.load({svc, dep}, "", at(1000, 0));

    jm.tick(at(1000, 0));  // Submit svc, time-consuming ~400ms
    REQUIRE(f.submits.size() == 1);
    jm.tick(at(1001, 1100));  // After the trigger, 1.1s, but the session ran away ~0.7s: Not ready.
    REQUIRE(f.submits.size() == 1);
    REQUIRE(find_job(jm, "svc")["state"] == "running");
    jm.tick(at(1001, 1500));  // The session is full of 1s.
    REQUIRE(find_job(jm, "svc")["state"] == "ready");
    REQUIRE(f.submits.size() == 2);
}
