#include "r2r/core/runtime_resources.hpp"
#include <algorithm>
#include <fstream>
#include <sstream>
#include <set>
#include <vector>
#include <unistd.h>

namespace r2r::core {
using Json = nlohmann::json;
void sample_runtime_gpu(Json& snapshot);
RuntimeResources::RuntimeResources(std::string root, std::chrono::milliseconds interval)
    : proc_root_(std::move(root)), interval_(std::max(interval, std::chrono::milliseconds(1000))) {}
RuntimeResources& RuntimeResources::instance() { static RuntimeResources sampler; return sampler; }

Json RuntimeResources::process(int pid, const std::string& owner, std::chrono::steady_clock::time_point now) {
    Json row = {{"available", false}, {"cpu_percent", nullptr}, {"rss_bytes", nullptr},
        {"virtual_bytes", nullptr}, {"threads", nullptr}, {"read_bytes", nullptr}, {"write_bytes", nullptr},
        {"read_bytes_per_second", nullptr}, {"write_bytes_per_second", nullptr},
        {"owner_interval", false}, {"scope", "process"}};
    const auto prefix = proc_root_ + "/" + std::to_string(pid);
    std::ifstream stat(prefix + "/stat");
    std::string line;
    if (!std::getline(stat, line)) { row["unavailable_reason"] = "process exited or access denied"; previous_.erase(pid); return row; }
    const auto close = line.rfind(')');
    if (close == std::string::npos) { row["unavailable_reason"] = "invalid process stat"; return row; }
    std::istringstream fields(line.substr(close + 2));
    std::vector<std::string> values;
    for (std::string value; fields >> value;) values.push_back(value);
    if (values.size() < 22) { row["unavailable_reason"] = "incomplete process stat"; return row; }
    if (values[0] == "Z" || values[0] == "X") { row["unavailable_reason"] = "process exited"; previous_.erase(pid); return row; }
    Process current;
    try {
        current.ticks = std::stoull(values[11]) + std::stoull(values[12]);
        current.start = std::stoull(values[19]);
        row["threads"] = std::stoull(values[17]);
        row["virtual_bytes"] = std::stoull(values[20]);
        row["rss_bytes"] = std::max<int64_t>(0, std::stoll(values[21])) * sysconf(_SC_PAGESIZE);
    } catch (...) { row["unavailable_reason"] = "invalid process counters"; return row; }
    current.time = now; current.owner = owner;
    std::ifstream io(prefix + "/io");
    bool read_found = false, write_found = false;
    for (std::string key; io >> key;) {
        uint64_t value = 0; if (!(io >> value)) break;
        if (key == "read_bytes:") { current.read = value; read_found = true; }
        if (key == "write_bytes:") { current.write = value; write_found = true; }
    }
    current.io = read_found && write_found;
    if (current.io) { row["read_bytes"] = current.read; row["write_bytes"] = current.write; }
    auto old = previous_.find(pid);
    if (old != previous_.end() && old->second.start == current.start) {
        const auto seconds = std::chrono::duration<double>(now - old->second.time).count();
        if (seconds > 0 && seconds <= 65.0 && current.ticks >= old->second.ticks) {
            row["cpu_percent"] = 100.0 * (current.ticks - old->second.ticks) / sysconf(_SC_CLK_TCK) / seconds;
            row["owner_interval"] = current.owner == old->second.owner;
            if (current.io && old->second.io && current.read >= old->second.read && current.write >= old->second.write) {
                row["read_bytes_per_second"] = (current.read - old->second.read) / seconds;
                row["write_bytes_per_second"] = (current.write - old->second.write) / seconds;
            }
        }
    }
    previous_[pid] = current;
    row["available"] = true; row["start_ticks"] = current.start;
    return row;
}

Json RuntimeResources::snapshot(const std::function<Json()>& inventory) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto now = std::chrono::steady_clock::now();
    if (!cache_.is_null() && now - sampled_ < interval_) {
        auto result = cache_; result["cached"] = true;
        result["age_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(now - sampled_).count();
        return result;
    }
    auto result = inventory();
    result["schema_version"] = "r2r.runtime.resources.v1";
    result["cached"] = false;
    result["sequence"] = ++sequence_; result["age_ms"] = 0;
    result["sampled_at_us"] = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    result["min_interval_ms"] = interval_.count();
    result["cpu_convention"] = "100_percent_per_core";
    result["daemon"] = {{"pid", getpid()}, {"resources", process(getpid(), "daemon", now)}};
    std::set<int> present{getpid()};
    for (auto& worker : result["workers"]) {
        const int pid = worker.at("pid"); present.insert(pid);
        const auto owner = worker.value("session_id", std::string()) + "/" + worker.value("step_id", std::string()) +
            "/" + std::to_string(worker.value("assignment", int64_t(0)));
        worker.erase("assignment");
        worker["resources"] = process(pid, owner, now);
    }
    for (auto it = previous_.begin(); it != previous_.end();) {
        if (!present.count(it->first)) it = previous_.erase(it); else ++it;
    }
    auto& node = result["node"]; node = {{"cpu_percent", nullptr}, {"memory_total_bytes", nullptr}, {"memory_available_bytes", nullptr}};
    std::ifstream cpu(proc_root_ + "/stat"); std::string first; std::getline(cpu, first);
    std::istringstream counters(first); std::string label; counters >> label;
    std::vector<uint64_t> ticks; for (uint64_t value; counters >> value;) ticks.push_back(value);
    if (label == "cpu" && ticks.size() >= 4) {
        uint64_t total = 0; for (size_t i = 0; i < std::min<size_t>(8, ticks.size()); ++i) total += ticks[i];
        const uint64_t idle = ticks[3] + (ticks.size() > 4 ? ticks[4] : 0);
        if (node_total_ && total > node_total_ && idle >= node_idle_ && idle - node_idle_ <= total - node_total_)
            node["cpu_percent"] = 100.0 * (1.0 - double(idle - node_idle_) / (total - node_total_));
        node_total_ = total; node_idle_ = idle;
    }
    std::ifstream mem(proc_root_ + "/meminfo");
    for (std::string entry; std::getline(mem, entry);) {
        std::istringstream value(entry); std::string key; uint64_t kb;
        if (!(value >> key >> kb)) continue;
        if (key == "MemTotal:") node["memory_total_bytes"] = kb * 1024;
        if (key == "MemAvailable:") node["memory_available_bytes"] = kb * 1024;
    }
    if (proc_root_ == "/proc") sample_runtime_gpu(result);
    attribute_step_resources(result);
    result["collection_us"] = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - now).count();
    cache_ = result; sampled_ = now;
    return result;
}
void attribute_step_resources(Json& result) {
    const auto& workers = result["workers"];
    for (auto& step : result["steps"]) {
        step["worker_ids"] = Json::array(); step["resources"] = nullptr;
        step["resource_scope"] = "unattributed";
        if (step.contains("node_uid") && step["node_uid"] != "" && step["node_uid"] != result["node_uid"]) {
            step["resource_scope"] = "remote";
            continue;
        }
        for (const auto& worker : workers) {
            if (worker["session_id"] != step["session_id"] || worker["step_id"] != step["step_id"]) continue;
            step["worker_ids"].push_back(worker["worker_id"]);
            step["resource_scope"] = "worker_process";
            step["resources"] = worker["resources"];
            if (!worker["resources"].value("owner_interval", false)) {
                for (const auto* key : {"cpu_percent", "gpu_percent", "read_bytes_per_second", "write_bytes_per_second"}) step["resources"][key] = nullptr;
            }
        }
    }
}

}
