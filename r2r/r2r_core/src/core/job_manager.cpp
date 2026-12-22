#include "r2r/core/job_manager.hpp"

#include <spdlog/spdlog.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace r2r::core {

namespace {

constexpr size_t kHistoryMax = 50;
constexpr int64_t kClockJumpMs = 2000;

bool parse_uint(const std::string& s, int& out) {
    if (s.empty() || s.size() > 9) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    out = std::stoi(s);
    return true;
}

bool parse_cron_field(const std::string& f, int lo, int hi, std::vector<bool>& out, std::string* err) {
    out.assign(static_cast<size_t>(hi) + 1, false);
    std::stringstream ss(f);
    std::string item;
    bool any = false;
    while (std::getline(ss, item, ',')) {
        any = true;
        int step = 1;
        std::string range = item;
        const auto slash = item.find('/');
        if (slash != std::string::npos) {
            range = item.substr(0, slash);
            if (!parse_uint(item.substr(slash + 1), step) || step <= 0) {
                if (err) *err = "步长非法: " + item;
                return false;
            }
        }
        int a = lo, b = hi;
        if (range != "*") {
            const auto dash = range.find('-');
            if (dash == std::string::npos) {
                if (!parse_uint(range, a)) { if (err) *err = "无法解析: " + item; return false; }
                b = (slash != std::string::npos) ? hi : a;   // "5/10" = Every 10 from 5
            } else if (!parse_uint(range.substr(0, dash), a) || !parse_uint(range.substr(dash + 1), b)) {
                if (err) *err = "无法解析: " + item;
                return false;
            }
        }
        if (a < lo || b > hi || a > b) {
            if (err) *err = "超出范围 [" + std::to_string(lo) + "," + std::to_string(hi) + "]: " + item;
            return false;
        }
        for (int v = a; v <= b; v += step) out[static_cast<size_t>(v)] = true;
    }
    if (!any) { if (err) *err = "空字段"; return false; }
    return true;
}

bool parse_ll(const std::string& s, long long& out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    out = std::strtoll(s.c_str(), &end, 10);
    return errno == 0 && end && *end == '\0';
}

bool parse_double(const std::string& s, double& out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return errno == 0 && end && *end == '\0';
}

json yaml_to_json(const YAML::Node& n) {
    switch (n.Type()) {
        case YAML::NodeType::Map: {
            json o = json::object();
            for (const auto& kv : n) o[kv.first.as<std::string>()] = yaml_to_json(kv.second);
            return o;
        }
        case YAML::NodeType::Sequence: {
            json a = json::array();
            for (const auto& e : n) a.push_back(yaml_to_json(e));
            return a;
        }
        case YAML::NodeType::Scalar: {
            const std::string& s = n.Scalar();
            if (n.Tag() == "!") return s;  // Number of quotes added: original string
            if (s == "true" || s == "True" || s == "TRUE") return true;
            if (s == "false" || s == "False" || s == "FALSE") return false;
            long long i;
            if (parse_ll(s, i)) return i;
            double d;
            if (parse_double(s, d)) return d;
            return s;
        }
        default:
            return nullptr;
    }
}

}  // namespace

// ============================================================================ CronExpr

bool CronExpr::parse(const std::string& expr, bool utc, CronExpr& out, std::string* err) {
    std::istringstream is(expr);
    std::vector<std::string> f;
    std::string w;
    while (is >> w) f.push_back(w);
    if (f.size() != 5) {
        if (err) *err = "需要 5 个字段（分 时 日 月 周），实际 " + std::to_string(f.size()) + " 个";
        return false;
    }
    CronExpr c;
    c.utc_ = utc;
    static const char* kNames[] = {"分", "时", "日", "月", "周"};
    static const int kLo[] = {0, 0, 1, 1, 0}, kHi[] = {59, 23, 31, 12, 7};
    std::vector<bool>* dst[] = {&c.min_, &c.hour_, &c.dom_, &c.mon_, &c.dow_};
    for (int i = 0; i < 5; ++i) {
        std::string e;
        if (!parse_cron_field(f[i], kLo[i], kHi[i], *dst[i], &e)) {
            if (err) *err = std::string(kNames[i]) + "字段" + e;
            return false;
        }
    }
    if (c.dow_[7]) c.dow_[0] = true;
    c.dom_star_ = f[2][0] == '*';
    c.dow_star_ = f[4][0] == '*';
    out = c;
    return true;
}

int64_t CronExpr::next_after(int64_t after_s) const {
    if (min_.empty()) return -1;
    auto mk = [this](std::tm tm) -> time_t {
        tm.tm_sec = 0;
        tm.tm_isdst = -1;
        return utc_ ? timegm(&tm) : mktime(&tm);
    };
    time_t t = static_cast<time_t>((after_s / 60 + 1) * 60);
    // Jumps by month/ day/ time/ level, with only tens of thousands of steps in the worst year.
    for (int guard = 0; guard < 200000; ++guard) {
        std::tm tm{};
        if (utc_) gmtime_r(&t, &tm); else localtime_r(&t, &tm);
        time_t next;
        if (!mon_[static_cast<size_t>(tm.tm_mon + 1)]) {
            tm.tm_mon += 1; tm.tm_mday = 1; tm.tm_hour = 0; tm.tm_min = 0;
            next = mk(tm);
        } else {
            const bool dom_ok = dom_[static_cast<size_t>(tm.tm_mday)];
            const bool dow_ok = dow_[static_cast<size_t>(tm.tm_wday)];
            const bool day_ok = (dom_star_ && dow_star_) ? true
                              : dom_star_ ? dow_ok
                              : dow_star_ ? dom_ok
                              : (dom_ok || dow_ok);
            if (!day_ok) {
                tm.tm_mday += 1; tm.tm_hour = 0; tm.tm_min = 0;
                next = mk(tm);
            } else if (!hour_[static_cast<size_t>(tm.tm_hour)]) {
                tm.tm_hour += 1; tm.tm_min = 0;
                next = mk(tm);
            } else if (!min_[static_cast<size_t>(tm.tm_min)]) {
                tm.tm_min += 1;
                next = mk(tm);
            } else {
                return static_cast<int64_t>(t);
            }
        }
        // DST calls back, etc. mktime may not move forward: at least one minute forward, guaranteed termination
        t = (next > t) ? next : t + 60;
    }
    return -1;
}

// ============================================================================ Job

struct JobManager::Job {
    JobSpec spec;
    CronExpr cron;
    bool enabled = true;
    bool enabled_overridden = false;
    // Current running
    bool submitting = false;
    std::string sid, run_id, run_reason, cancel_reason;
    int64_t run_start_ms = 0, run_start_wall = 0;
    // ready.delay_s starts with the real start of the session: the subtask itself (compilation of competitive window +) may take nearly 1 seconds, but it's not the only way to do it.
    // Counting downstream actually only runs upstream when the delay_s - subtask takes time and is pulled up. timeout still counts from the trigger.
    int64_t ready_base_ms = 0;
    bool ready = false, timeout_fired = false;
    bool stop_requested = false;  // job stop / disable: Do not restart, boot do not pull up
    // Trigger
    bool boot_done = false;
    int64_t next_fire_wall = -1, next_fire_ms = -1, last_fire_wall = 0;
    bool catchup_pending = false;
    bool queued = false;
    std::string queued_reason, queued_run_id;
    json queued_args;
    std::deque<std::pair<std::string, json>> manual;  // run_id, args
    // Restart
    int64_t restart_at_ms = -1, backoff_ms = 0;
    int restart_count = 0;
    bool crashloop = false;
    std::string blocked_by;
    bool standby = false;
    std::string last_result;
    std::deque<json> history;
};

JobManager::JobManager(JobHooks hooks) : hooks_(std::move(hooks)) {}

JobManager::~JobManager() { shutdown(); }

JobClock JobManager::real_clock() {
    JobClock c;
    c.wall_s = static_cast<int64_t>(std::time(nullptr));
    c.steady_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count();
    return c;
}

std::string JobManager::jobs_path_for(const std::string& node_config_path) {
    const fs::path dir = fs::path(node_config_path).parent_path();
    try {
        YAML::Node cfg = YAML::LoadFile(node_config_path);
        if (cfg["jobs"] && cfg["jobs"]["config_path"]) {
            fs::path jp = cfg["jobs"]["config_path"].as<std::string>();
            return (jp.is_absolute() ? jp : dir / jp).lexically_normal().string();
        }
    } catch (const std::exception&) {
        // When the configuration itself cannot be read, the project loads the error and returns the agreed path here.
    }
    return (dir / "jobs.yaml").lexically_normal().string();
}

std::vector<JobSpec> JobManager::parse_yaml(const std::string& path, std::vector<std::string>& errors) {
    std::vector<JobSpec> out;
    std::error_code ec;
    if (!fs::exists(path, ec)) return out;
    YAML::Node root;
    try {
        root = YAML::LoadFile(path);
    } catch (const std::exception& e) {
        errors.push_back(path + ": " + e.what());
        return out;
    }
    const YAML::Node jobs = root["jobs"];
    if (!jobs) return out;
    if (!jobs.IsSequence()) {
        errors.push_back(path + ": jobs 必须是列表");
        return out;
    }
    for (size_t i = 0; i < jobs.size(); ++i) {
        const YAML::Node n = jobs[i];
        try {
            JobSpec s;
            s.id = n["id"].as<std::string>("");
            s.task = n["task"].as<std::string>("");
            const YAML::Node t = n["trigger"];
            if (t && t.IsMap()) {
                s.trigger = t["type"].as<std::string>("");
                s.cron_expr = t["expr"].as<std::string>("");
                s.tz = t["tz"].as<std::string>("");
                s.every_s = t["every_s"].as<long long>(0);
                s.jitter_s = t["jitter_s"].as<long long>(0);
            } else if (t && t.IsScalar()) {
                s.trigger = t.as<std::string>();
            }
            s.scope = n["scope"].as<std::string>("node");
            s.enabled = n["enabled"].as<bool>(true);
            if (const YAML::Node a = n["after"]) {
                if (a.IsSequence()) for (const auto& x : a) s.after.push_back(x.as<std::string>());
                else s.after.push_back(a.as<std::string>());
            }
            if (const YAML::Node r = n["ready"]) s.ready_delay_s = r["delay_s"].as<double>(s.ready_delay_s);
            if (const YAML::Node r = n["restart"]) {
                if (r.IsScalar()) {
                    s.restart_on = r.as<std::string>();
                } else {
                    s.restart_on = r["on"].as<std::string>("failure");
                    if (const YAML::Node b = r["backoff_ms"]) {
                        if (b.IsSequence() && b.size() >= 1) s.backoff_init_ms = b[0].as<long long>();
                        if (b.IsSequence() && b.size() >= 2) s.backoff_max_ms = b[1].as<long long>();
                        if (b.IsScalar()) s.backoff_init_ms = s.backoff_max_ms = b.as<long long>();
                    }
                    s.restart_max = r["max"].as<int>(s.restart_max);
                    s.restart_window_s = r["window_s"].as<long long>(s.restart_window_s);
                }
            }
            s.stop_grace_s = n["stop_grace_s"].as<double>(s.stop_grace_s);
            s.overlap = n["overlap"].as<std::string>(s.overlap);
            s.catchup = n["catchup"].as<std::string>(s.catchup);
            s.timeout_s = n["timeout_s"].as<double>(s.timeout_s);
            if (const YAML::Node a = n["args"]) s.args = yaml_to_json(a);
            if (!s.args.is_object()) s.args = json::object();
            out.push_back(std::move(s));
        } catch (const std::exception& e) {
            errors.push_back(path + ": jobs[" + std::to_string(i) + "]: " + e.what());
        }
    }
    return out;
}

// ============================================================================ load

std::vector<std::string> JobManager::load(std::vector<JobSpec> specs, const std::string& state_path,
                                          const JobClock& now) {
    std::vector<std::string> errs;
    static const std::regex kId("^[a-z0-9_]+$");
    static const std::set<std::string> kTriggers = {"boot", "cron", "interval", "manual"};
    auto in = [](const std::string& v, std::initializer_list<const char*> opts) {
        for (const char* o : opts) if (v == o) return true;
        return false;
    };

    // 1. Individual verification
    std::vector<JobSpec> valid;
    std::set<std::string> ids;
    for (auto& s : specs) {
        auto bad = [&](const std::string& m) { errs.push_back("Job '" + s.id + "': " + m); };
        if (!std::regex_match(s.id, kId)) { bad("id 须为 [a-z0-9_]+"); continue; }
        if (ids.count(s.id)) { bad("id 重复"); continue; }
        if (s.task.empty()) { bad("缺少 task"); continue; }
        if (hooks_.has_task && !hooks_.has_task(s.task)) { bad("任务不存在: " + s.task); continue; }
        if (!kTriggers.count(s.trigger)) { bad("trigger.type 须为 boot / cron / interval / manual"); continue; }
        if (s.trigger == "cron") {
            if (!in(s.tz, {"", "local", "UTC", "utc"})) { bad("tz 只支持 local / UTC"); continue; }
            std::string e;
            CronExpr c;
            if (!CronExpr::parse(s.cron_expr, s.tz == "UTC" || s.tz == "utc", c, &e)) { bad("cron 表达式非法: " + e); continue; }
        }
        if (s.trigger == "interval" && s.every_s <= 0) { bad("interval 需要 every_s > 0"); continue; }
        if (s.jitter_s < 0) { bad("jitter_s 不能为负"); continue; }
        if (!in(s.scope, {"node", "cluster"})) { bad("scope 须为 node / cluster"); continue; }
        if (!in(s.restart_on, {"never", "failure", "always"})) { bad("restart.on 须为 never / failure / always"); continue; }
        if (s.backoff_init_ms <= 0 || s.backoff_max_ms < s.backoff_init_ms) { bad("restart.backoff_ms 须为 [初值>0, 上限>=初值]"); continue; }
        if (s.restart_max < 0 || s.restart_window_s <= 0) { bad("restart.max >= 0、window_s > 0"); continue; }
        if (!in(s.overlap, {"skip", "queue", "replace"})) { bad("overlap 须为 skip / queue / replace"); continue; }
        if (!in(s.catchup, {"none", "once"})) { bad("catchup 须为 none / once"); continue; }
        if (!s.after.empty() && s.trigger != "boot") { bad("after 只用于 boot Job"); continue; }
        if (s.ready_delay_s < 0 || s.stop_grace_s < 0 || s.timeout_s < 0) { bad("时长不能为负"); continue; }
        ids.insert(s.id);
        valid.push_back(std::move(s));
    }

    // 2. after Quote: Must point to the loaded boot Job; the abandoned Job will accompany it downstream, repeatedly until it stabilizes.
    for (bool changed = true; changed;) {
        changed = false;
        std::map<std::string, std::string> trig;
        for (const auto& s : valid) trig[s.id] = s.trigger;
        for (auto it = valid.begin(); it != valid.end(); ++it) {
            std::string why;
            for (const auto& d : it->after) {
                if (d == it->id) why = "after 不能依赖自己";
                else if (!trig.count(d)) why = "after 引用了不存在（或未通过校验）的 Job: " + d;
                else if (trig[d] != "boot") why = "after 只能引用 boot Job: " + d;
                if (!why.empty()) break;
            }
            if (!why.empty()) {
                errs.push_back("Job '" + it->id + "': " + why);
                valid.erase(it);
                changed = true;
                break;
            }
        }
    }

    // 3. Sorting (Kahn); the rest is on the ring
    std::vector<JobSpec> ordered;
    {
        std::set<std::string> placed;
        std::vector<JobSpec> rest = std::move(valid);
        for (bool progress = true; progress && !rest.empty();) {
            progress = false;
            for (auto it = rest.begin(); it != rest.end();) {
                bool ok = std::all_of(it->after.begin(), it->after.end(),
                                      [&](const std::string& d) { return placed.count(d) > 0; });
                if (ok) {
                    placed.insert(it->id);
                    ordered.push_back(std::move(*it));
                    it = rest.erase(it);
                    progress = true;
                } else {
                    ++it;
                }
            }
        }
        for (const auto& s : rest) errs.push_back("Job '" + s.id + "': after 构成环");
    }

    // 4. read permanence
    json state = json::object();
    if (!state_path.empty()) {
        std::ifstream f(state_path);
        if (f) {
            try { state = json::parse(f); } catch (const std::exception& e) {
                spdlog::warn("[Job] 状态文件 {} 损坏，忽略: {}", state_path, e.what());
                state = json::object();
            }
        }
    }
    const json& sj = state.contains("jobs") && state["jobs"].is_object() ? state["jobs"] : json::object();

    std::vector<Job> fresh;
    for (auto& s : ordered) {
        Job j;
        j.spec = std::move(s);
        j.enabled = j.spec.enabled;
        if (j.spec.trigger == "cron")
            CronExpr::parse(j.spec.cron_expr, j.spec.tz == "UTC" || j.spec.tz == "utc", j.cron, nullptr);
        if (sj.contains(j.spec.id) && sj[j.spec.id].is_object()) {
            const json& p = sj[j.spec.id];
            if (p.contains("enabled") && p["enabled"].is_boolean()) {
                j.enabled = p["enabled"].get<bool>();
                j.enabled_overridden = true;
            }
            j.last_fire_wall = p.value("last_fire_wall", static_cast<int64_t>(0));
            j.crashloop = p.value("crashloop", false);
            j.restart_count = p.value("restart_count", 0);
            if (p.contains("history") && p["history"].is_array())
                for (const auto& h : p["history"]) j.history.push_back(h);
            while (j.history.size() > kHistoryMax) j.history.pop_front();
            if (!j.history.empty()) j.last_result = j.history.back().value("result", "");
        }
        if (j.spec.trigger == "cron") {
            j.next_fire_wall = j.cron.next_after(std::max(now.wall_s, j.last_fire_wall));
            if (j.spec.catchup == "once" && j.last_fire_wall > 0) {
                const int64_t missed = j.cron.next_after(j.last_fire_wall);
                j.catchup_pending = missed > 0 && missed <= now.wall_s;
            }
        } else if (j.spec.trigger == "interval") {
            j.next_fire_ms = now.steady_ms + j.spec.every_s * 1000;
            if (j.spec.catchup == "once" && j.last_fire_wall > 0)
                j.catchup_pending = now.wall_s - j.last_fire_wall >= j.spec.every_s;
        }
        fresh.push_back(std::move(j));
    }

    std::vector<Action> acts;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& old : jobs_)
            if (!old.sid.empty()) acts.push_back({Action::Cancel, old.spec.id, old.run_id, "", old.sid, json()});
        jobs_ = std::move(fresh);
        for (auto& j : jobs_) j.next_fire_ms += jitter_ms_locked(j) * (j.spec.trigger == "interval");
        load_errors_ = errs;
        state_path_ = state_path;
        paused_ = false;
        last_now_ = now;
        have_prev_ = false;
        persist_locked();
        spdlog::info("[Job] 载入 {} 个 Job{}", jobs_.size(),
                     errs.empty() ? "" : "，" + std::to_string(errs.size()) + " 个校验错误");
    }
    for (const auto& e : errs) spdlog::error("[Job] {}", e);
    run_actions(acts);
    flush_events();
    wake();
    return errs;
}

void JobManager::set_event_handler(std::function<void(const json&)> fn) {
    std::lock_guard<std::mutex> lock(mu_);
    hooks_.on_event = std::move(fn);
}

// → = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = *

void JobManager::start_thread() {
    if (thread_.joinable()) return;
    stop_thread_.store(false);
    thread_ = std::thread([this] {
        while (!stop_thread_.load()) {
            {
                std::unique_lock<std::mutex> lk(cv_mu_);
                cv_.wait_for(lk, std::chrono::seconds(1),
                             [this] { return stop_thread_.load() || wake_.load(); });
                wake_.store(false);
            }
            if (stop_thread_.load()) break;
            try {
                tick(real_clock());
            } catch (const std::exception& e) {
                spdlog::error("[Job] tick 异常: {}", e.what());
            }
        }
    });
}

void JobManager::wake() {
    {
        std::lock_guard<std::mutex> lk(cv_mu_);
        wake_.store(true);
    }
    cv_.notify_all();
}

void JobManager::shutdown() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shut_) return;
        shut_ = true;
        shutting_down_ = true;
    }
    {
        std::lock_guard<std::mutex> lk(cv_mu_);
        stop_thread_.store(true);
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();

    stop_all_reverse("shutdown");
    {
        std::lock_guard<std::mutex> lock(mu_);
        persist_locked();
    }
    flush_events();
}

int JobManager::stop_all_reverse(const char* why) {
    // Retrospective sequence: Downstream, upstream, then back. Every maximum of stop_grace_s, overtime, to the bottom of the caller (global cancellation).
    std::vector<std::string> order;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto it = jobs_.rbegin(); it != jobs_.rend(); ++it) order.push_back(it->spec.id);
    }
    int left = 0;
    for (const auto& id : order) {
        std::string sid;
        double grace = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            Job* j = find_locked(id);
            if (!j || j->sid.empty()) continue;
            sid = j->sid;
            grace = j->spec.stop_grace_s;
            j->cancel_reason = why;
            spdlog::info("[Job] {}：取消 {}（会话 {}，最多等 {}s）", why, id, sid, grace);
        }
        if (hooks_.cancel) hooks_.cancel(sid);
        // Both conditions are met to stop: the session is in its final condition and Worker is not running.
        // session_running can't hold the mu_ to the process pool, so 50ms turns.
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(static_cast<int64_t>(grace * 1000));
        bool ended = false;
        while (true) {
            bool sess_done;
            {
                std::unique_lock<std::mutex> lock(mu_);
                end_cv_.wait_for(lock, std::chrono::milliseconds(50), [&] {
                    Job* j = find_locked(id);
                    return !j || j->sid != sid;
                });
                Job* j = find_locked(id);
                sess_done = !j || j->sid != sid;
            }
            if (sess_done && (!hooks_.session_running || !hooks_.session_running(sid))) { ended = true; break; }
            if (std::chrono::steady_clock::now() >= deadline) break;
        }
        if (!ended) {
            ++left;
            spdlog::warn("[Job] {}：{} 在 {}s 内未结束", why, id, grace);
        }
    }
    flush_events();
    return left;
}

int JobManager::quiesce() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        paused_ = true;
    }
    return stop_all_reverse("reload");
}

std::string JobManager::job_for_session(const std::string& sid) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& j : jobs_)
        if (!sid.empty() && j.sid == sid) return j.spec.id;
    return "";
}

bool JobManager::owns_session(const std::string& sid) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& j : jobs_)
        if (!sid.empty() && j.sid == sid) return true;
    return false;
}

// ============================================================================ Movement Control

JobManager::Job* JobManager::find_locked(const std::string& id) {
    for (auto& j : jobs_)
        if (j.spec.id == id) return &j;
    return nullptr;
}

bool JobManager::is_active(const Job& j) { return j.submitting || !j.sid.empty(); }

bool JobManager::deps_ready_locked(Job& j) {
    for (const auto& d : j.spec.after) {
        Job* dep = find_locked(d);
        if (!dep || !dep->enabled || dep->crashloop) {
            if (j.blocked_by != d) {
                j.blocked_by = d;
                emit_locked(j, "blocked", {{"blocked_by", d}});
            }
            return false;
        }
        // Permanent dependency: running and ready; one-time dependency: last COMPLETED
        const bool ok = (!dep->sid.empty() && dep->ready) || (dep->sid.empty() && dep->last_result == "COMPLETED");
        if (!ok) return false;
    }
    j.blocked_by.clear();
    return true;
}

void JobManager::tick(const JobClock& now) {
    std::vector<Action> acts;
    {
        std::lock_guard<std::mutex> lock(mu_);
        jump_ = false;
        if (have_prev_) {
            const int64_t dw = (now.wall_s - prev_clock_.wall_s) * 1000;
            const int64_t ds = now.steady_ms - prev_clock_.steady_ms;
            jump_ = std::llabs(dw - ds) > kClockJumpMs;
            if (jump_) spdlog::warn("[Job] 墙上时钟跳变 {} ms", dw - ds);
        }
        prev_clock_ = now;
        have_prev_ = true;
        last_now_ = now;
        if (!shutting_down_ && !paused_) compute_locked(now, acts);
    }
    run_actions(acts);
    flush_events();
}

void JobManager::compute_locked(const JobClock& now, std::vector<Action>& acts) {
    for (auto& j : jobs_) {
        if (j.submitting) continue;
        if (!j.sid.empty()) check_running_locked(j, now, acts);

        if (!is_active(j) && j.queued) {
            j.queued = false;
            const json args = j.queued_args;
            fire_locked(j, now, j.queued_reason, args, acts, j.queued_run_id);
            continue;
        }
        while (!j.manual.empty() && !j.submitting) {
            auto m = j.manual.front();
            j.manual.pop_front();
            request_fire_locked(j, now, "manual", m.second, acts, m.first);
        }

        const bool gated = j.spec.scope == "cluster" && hooks_.is_ca && !hooks_.is_ca();
        j.standby = gated;
        if (!j.enabled || j.crashloop) continue;

        if (j.restart_at_ms >= 0) {
            if (!is_active(j) && now.steady_ms >= j.restart_at_ms) {
                j.restart_at_ms = -1;
                fire_locked(j, now, "restart", j.spec.args, acts);
            }
            continue;
        }
        if (gated) continue;

        if (j.spec.trigger == "boot") {
            if (!j.boot_done && !j.stop_requested && !is_active(j) && deps_ready_locked(j)) {
                j.boot_done = true;
                fire_locked(j, now, "boot", j.spec.args, acts);
            }
        } else if (j.spec.trigger == "cron") {
            if (j.catchup_pending) {
                j.catchup_pending = false;
                request_fire_locked(j, now, "catchup", j.spec.args, acts);
            } else if (j.next_fire_wall > 0 && now.wall_s >= j.next_fire_wall) {
                const int64_t due = j.next_fire_wall;
                j.next_fire_wall = j.cron.next_after(now.wall_s);
                if (jump_ && j.spec.catchup == "none") {
                    // Clock skips the trigger point forward: catchup none unfilled
                    emit_locked(j, "skipped", {{"reason", "clock_jump"}, {"due_wall", due}});
                } else {
                    j.last_fire_wall = due;
                    request_fire_locked(j, now, "cron", j.spec.args, acts);
                }
            }
        } else if (j.spec.trigger == "interval") {
            if (j.catchup_pending) {
                j.catchup_pending = false;
                j.last_fire_wall = now.wall_s;
                request_fire_locked(j, now, "catchup", j.spec.args, acts);
            } else if (j.next_fire_ms >= 0 && now.steady_ms >= j.next_fire_ms) {
                j.next_fire_ms = now.steady_ms + j.spec.every_s * 1000 + jitter_ms_locked(j);
                j.last_fire_wall = now.wall_s;
                request_fire_locked(j, now, "interval", j.spec.args, acts);
            }
        }
    }
}

void JobManager::check_running_locked(Job& j, const JobClock& now, std::vector<Action>& acts) {
    const int64_t el = now.steady_ms - j.run_start_ms;
    if (!j.ready && now.steady_ms - j.ready_base_ms >= static_cast<int64_t>(j.spec.ready_delay_s * 1000)) {
        j.ready = true;
        emit_locked(j, "ready", {{"session_id", j.sid}});
    }
    if (j.spec.timeout_s > 0 && !j.timeout_fired && el >= static_cast<int64_t>(j.spec.timeout_s * 1000)) {
        j.timeout_fired = true;
        j.cancel_reason = "timeout";
        emit_locked(j, "timeout", {{"session_id", j.sid}, {"timeout_s", j.spec.timeout_s}});
        acts.push_back({Action::Cancel, j.spec.id, j.run_id, "", j.sid, json()});
    }
}

void JobManager::request_fire_locked(Job& j, const JobClock& now, const std::string& reason,
                                     const json& args, std::vector<Action>& acts, const std::string& run_id) {
    if (!is_active(j)) {
        fire_locked(j, now, reason, args, acts, run_id);
        return;
    }
    if (j.spec.overlap == "skip") {
        json h = {{"run_id", run_id}, {"reason", reason}, {"start_wall", now.wall_s}, {"end_wall", now.wall_s},
                  {"result", "SKIPPED"}, {"detail", "上一次运行尚未结束（overlap: skip）"}};
        j.history.push_back(h);
        while (j.history.size() > kHistoryMax) j.history.pop_front();
        emit_locked(j, "skipped", {{"reason", reason}});
        return;
    }
    j.queued = true;
    j.queued_reason = reason;
    j.queued_args = args;
    j.queued_run_id = run_id.empty() ? make_run_id_locked(j) : run_id;
    emit_locked(j, "queued", {{"reason", reason}, {"queued_run_id", j.queued_run_id}});
    if (j.spec.overlap == "replace" && !j.sid.empty() && j.cancel_reason.empty()) {
        j.cancel_reason = "replace";
        acts.push_back({Action::Cancel, j.spec.id, j.run_id, "", j.sid, json()});
    }
}

void JobManager::fire_locked(Job& j, const JobClock& now, const std::string& reason,
                             const json& args, std::vector<Action>& acts, const std::string& run_id) {
    j.submitting = true;
    ++submitting_count_;
    j.run_id = run_id.empty() ? make_run_id_locked(j) : run_id;
    j.run_reason = reason;
    j.run_start_ms = now.steady_ms;
    j.ready_base_ms = now.steady_ms;
    j.run_start_wall = now.wall_s;
    j.ready = false;
    j.timeout_fired = false;
    j.cancel_reason.clear();
    j.stop_requested = false;
    j.restart_at_ms = -1;
    emit_locked(j, "fired", {{"reason", reason}});
    acts.push_back({Action::Submit, j.spec.id, j.run_id, j.spec.task, "", args});
}

void JobManager::finish_run_locked(Job& j, const std::string& status, const std::string& detail) {
    const std::string creason = j.cancel_reason;
    std::string result = status;
    if (creason == "timeout") result = "TIMEOUT";
    j.history.push_back({{"run_id", j.run_id}, {"session_id", j.sid}, {"reason", j.run_reason},
                         {"start_wall", j.run_start_wall}, {"end_wall", last_now_.wall_s},
                         {"result", result}, {"detail", detail}});
    while (j.history.size() > kHistoryMax) j.history.pop_front();
    j.last_result = result;
    emit_locked(j, "ended", {{"session_id", j.sid}, {"result", result}, {"detail", detail}});

    const int64_t dur = last_now_.steady_ms - j.run_start_ms;
    j.sid.clear();
    j.run_id.clear();
    j.ready = false;
    j.submitting = false;
    j.cancel_reason.clear();
    end_cv_.notify_all();

    if (shutting_down_ || paused_ || j.stop_requested || !j.enabled || j.queued || creason == "replace") {
        persist_locked();
        return;
    }
    const bool failed = result == "FAILED" || result == "TIMEOUT";
    const bool should = j.spec.restart_on == "always" || (j.spec.restart_on == "failure" && failed);
    if (!should) {
        persist_locked();
        return;
    }
    // The crash before running longer than the window indicates is no longer "continuous": counting and avoiding zero.
    if (dur >= j.spec.restart_window_s * 1000) {
        j.restart_count = 0;
        j.backoff_ms = 0;
    }
    ++j.restart_count;
    if (j.restart_count > j.spec.restart_max) {
        j.crashloop = true;
        spdlog::error("[Job] {} 连续 {} 次重启仍失败，进入 CRASHLOOP，停止重启（job reset 恢复）",
                      j.spec.id, j.restart_count - 1);
        emit_locked(j, "crashloop", {{"restarts", j.restart_count - 1}, {"last_result", result}});
        persist_locked();
        return;
    }
    j.backoff_ms = j.backoff_ms == 0 ? j.spec.backoff_init_ms : std::min(j.backoff_ms * 2, j.spec.backoff_max_ms);
    j.restart_at_ms = last_now_.steady_ms + j.backoff_ms;
    emit_locked(j, "restarting", {{"in_ms", j.backoff_ms}, {"attempt", j.restart_count}, {"last_result", result}});
    persist_locked();
}

void JobManager::stop_locked(Job& j, std::vector<Action>& acts) {
    j.stop_requested = true;
    j.queued = false;
    j.manual.clear();
    j.restart_at_ms = -1;
    if (!j.sid.empty()) {
        j.cancel_reason = "stop";
        acts.push_back({Action::Cancel, j.spec.id, j.run_id, "", j.sid, json()});
    }
}

void JobManager::on_session_end(const std::string& sid, const std::string& status, const std::string& detail) {
    if (sid.empty()) return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        Job* hit = nullptr;
        for (auto& j : jobs_)
            if (j.sid == sid) { hit = &j; break; }
        if (!hit) {
            // sid is not registered on Job
            if (submitting_count_ > 0) early_ends_[sid] = {status, detail};
            return;
        }
        finish_run_locked(*hit, status, detail);
    }
    flush_events();
    wake();
}

void JobManager::run_actions(std::vector<Action>& acts) {
    for (auto& a : acts) {
        if (a.kind == Action::Cancel) {
            if (hooks_.cancel && !a.sid.empty()) hooks_.cancel(a.sid);
            continue;
        }
        std::string sid, err;
        bool ok = false;
        // Time-consuming only (margin), not mixed with injection clocks: the test gives an instant return of false subtask, with a margin of 0.
        const auto t0 = std::chrono::steady_clock::now();
        try {
            ok = hooks_.submit ? hooks_.submit(a.task, a.args, &sid, &err) : false;
            if (!hooks_.submit) err = "未配置提交入口";
        } catch (const std::exception& e) {
            err = e.what();
        }
        const int64_t submit_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - t0).count();
        std::string orphan;
        {
            std::lock_guard<std::mutex> lock(mu_);
            --submitting_count_;
            Job* j = find_locked(a.job_id);
            if (!j || j->run_id != a.run_id || !j->submitting) {
                orphan = sid;  // The project was reloaded during subtask: this session is no longer available
            } else {
                j->submitting = false;
                if (!sid.empty()) j->sid = sid;
                auto it = sid.empty() ? early_ends_.end() : early_ends_.find(sid);
                if (it != early_ends_.end()) {
                    const auto st = it->second;
                    early_ends_.erase(it);
                    finish_run_locked(*j, st.first, st.second.empty() ? err : st.second);
                } else if (!ok || sid.empty()) {
                    finish_run_locked(*j, "FAILED", err.empty() ? "任务未能启动" : err);
                } else {
                    j->ready_base_ms = j->run_start_ms + submit_ms;
                    emit_locked(*j, "started", {{"session_id", sid}});
                }
            }
            if (submitting_count_ == 0) early_ends_.clear();
        }
        if (!orphan.empty() && hooks_.cancel) hooks_.cancel(orphan);
        flush_events();
    }
    acts.clear();
}

// → → = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = / * → → → → → → → → → → → → → → → → → * → → → / → → → * → → → → → → → → → → →  / →

std::string JobManager::make_run_id_locked(const Job& j) {
    return j.spec.id + "-" + std::to_string(last_now_.wall_s) + "-" + std::to_string(++run_counter_);
}

int64_t JobManager::jitter_ms_locked(const Job& j) {
    if (j.spec.jitter_s <= 0) return 0;
    rng_state_ ^= rng_state_ << 13;
    rng_state_ ^= rng_state_ >> 7;
    rng_state_ ^= rng_state_ << 17;
    return static_cast<int64_t>(rng_state_ % static_cast<uint64_t>(j.spec.jitter_s * 1000 + 1));
}

void JobManager::emit_locked(const Job& j, const std::string& event, json extra) {
    if (!extra.is_object()) extra = json::object();
    extra["job_id"] = j.spec.id;
    extra["event"] = event;
    extra["wall_s"] = last_now_.wall_s;
    if (!j.run_id.empty() && !extra.contains("run_id")) extra["run_id"] = j.run_id;
    pending_events_.push_back(std::move(extra));
}

void JobManager::flush_events() {
    std::vector<json> evs;
    std::function<void(const json&)> fn;
    {
        std::lock_guard<std::mutex> lock(mu_);
        evs.swap(pending_events_);
        fn = hooks_.on_event;
    }
    for (const auto& e : evs) {
        if (fn) {
            try { fn(e); } catch (const std::exception& ex) { spdlog::warn("[Job] 事件回调异常: {}", ex.what()); }
        } else {
            spdlog::info("[Job] {} {}", e.value("job_id", ""), e.value("event", ""));
        }
    }
}

void JobManager::persist_locked() {
    if (state_path_.empty()) return;
    json root = {{"version", 1}, {"jobs", json::object()}};
    for (const auto& j : jobs_) {
        json p = {{"last_fire_wall", j.last_fire_wall}, {"crashloop", j.crashloop},
                  {"restart_count", j.restart_count}, {"history", json::array()}};
        if (j.enabled_overridden) p["enabled"] = j.enabled;
        for (const auto& h : j.history) p["history"].push_back(h);
        root["jobs"][j.spec.id] = std::move(p);
    }
    std::error_code ec;
    fs::create_directories(fs::path(state_path_).parent_path(), ec);
    const std::string tmp = state_path_ + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) { spdlog::warn("[Job] 无法写状态文件 {}", tmp); return; }
        f << root.dump(2);
    }
    fs::rename(tmp, state_path_, ec);
    if (ec) spdlog::warn("[Job] 状态文件替换失败 {}: {}", state_path_, ec.message());
}

// ============================================================================ RPC

json JobManager::job_json_locked(const Job& j) const {
    json o = {{"id", j.spec.id}, {"task", j.spec.task}, {"trigger", j.spec.trigger},
              {"scope", j.spec.scope}, {"enabled", j.enabled}};
    if (j.spec.trigger == "cron") o["cron"] = j.spec.cron_expr;
    if (j.spec.trigger == "interval") o["every_s"] = j.spec.every_s;
    if (!j.spec.after.empty()) o["after"] = j.spec.after;
    std::string st;
    if (!j.enabled) st = "disabled";
    else if (j.crashloop) st = "crashloop";
    else if (j.submitting) st = "starting";
    else if (!j.sid.empty()) st = j.ready ? "ready" : "running";
    else if (j.restart_at_ms >= 0) st = "backoff";
    else if (j.standby) st = "standby";
    else if (j.spec.trigger == "boot" && !j.boot_done && !j.stop_requested) st = j.blocked_by.empty() ? "waiting" : "blocked";
    else st = "idle";
    o["state"] = st;
    if (!j.sid.empty()) o["session_id"] = j.sid;
    if (!j.run_id.empty()) o["run_id"] = j.run_id;
    if (!j.blocked_by.empty()) o["blocked_by"] = j.blocked_by;
    if (j.spec.trigger == "cron" && j.next_fire_wall > 0) o["next_fire_wall"] = j.next_fire_wall;
    if (j.spec.trigger == "interval" && j.next_fire_ms >= 0)
        o["next_fire_in_s"] = std::max<int64_t>(0, (j.next_fire_ms - last_now_.steady_ms) / 1000);
    if (j.restart_at_ms >= 0) o["restart_in_ms"] = std::max<int64_t>(0, j.restart_at_ms - last_now_.steady_ms);
    o["restart_count"] = j.restart_count;
    o["queued"] = j.queued;
    o["last_result"] = j.last_result;
    return o;
}

json JobManager::handle(const std::string& cmd, const json& params, bool& ok, std::string& msg) {
    json out = json::object();
    ok = true;
    msg = "ok";
    std::vector<Action> acts;
    bool do_wake = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (cmd == "job_list") {
            out["jobs"] = json::array();
            for (const auto& j : jobs_) out["jobs"].push_back(job_json_locked(j));
            out["errors"] = load_errors_;
            msg = std::to_string(jobs_.size()) + " 个 Job";
        } else {
            const std::string id = params.value("id", std::string(""));
            Job* j = find_locked(id);
            if (!j) {
                ok = false;
                msg = id.empty() ? "缺少 id" : "未知 Job: " + id;
                return out;
            }
            if (cmd == "job_status") {
                out = job_json_locked(*j);
                out["history"] = json::array();
                const size_t n = std::min<size_t>(5, j->history.size());
                for (size_t i = j->history.size() - n; i < j->history.size(); ++i) out["history"].push_back(j->history[i]);
            } else if (cmd == "job_run") {
                if (!j->enabled) { ok = false; msg = "Job 已停用，先 job enable"; return out; }
                if (j->crashloop) { ok = false; msg = "Job 处于 CRASHLOOP，先 job reset"; return out; }
                json args = j->spec.args;
                if (params.contains("args") && params["args"].is_object()) args.update(params["args"]);
                const std::string rid = make_run_id_locked(*j);
                j->manual.emplace_back(rid, args);
                out["run_id"] = rid;
                msg = "已触发（overlap: " + j->spec.overlap + "）";
                do_wake = true;
            } else if (cmd == "job_stop") {
                stop_locked(*j, acts);
                msg = acts.empty() ? "Job 没有在运行；已阻止自动重启" : "已请求取消，且不再自动重启";
                persist_locked();
            } else if (cmd == "job_enable") {
                j->enabled = true;
                j->enabled_overridden = true;
                j->crashloop = false;
                j->restart_count = 0;
                j->backoff_ms = 0;
                j->stop_requested = false;
                j->boot_done = false;
                persist_locked();
                msg = "已启用";
                do_wake = true;
            } else if (cmd == "job_disable") {
                j->enabled = false;
                j->enabled_overridden = true;
                stop_locked(*j, acts);
                persist_locked();
                msg = "已停用（重启 daemon 后仍保持）";
            } else if (cmd == "job_reset") {
                j->crashloop = false;
                j->restart_count = 0;
                j->backoff_ms = 0;
                j->restart_at_ms = -1;
                j->stop_requested = false;
                j->boot_done = false;
                persist_locked();
                msg = "已清除 CRASHLOOP 与重启计数";
                do_wake = true;
            } else if (cmd == "job_history") {
                const size_t limit = static_cast<size_t>(std::max(1, params.value("limit", 20)));
                out["history"] = json::array();
                const size_t n = std::min(limit, j->history.size());
                for (size_t i = j->history.size() - n; i < j->history.size(); ++i) out["history"].push_back(j->history[i]);
                msg = std::to_string(n) + " 条";
            } else {
                ok = false;
                msg = "未知命令: " + cmd;
                return out;
            }
        }
    }
    run_actions(acts);
    flush_events();
    if (do_wake) wake();
    return out;
}

}  // namespace r2r::core
