#pragma once
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>

namespace r2r::core {
void attribute_step_resources(nlohmann::json& snapshot);
class RuntimeResources {
public:
    explicit RuntimeResources(std::string proc_root = "/proc",
        std::chrono::milliseconds interval = std::chrono::milliseconds(1000));
    static RuntimeResources& instance();
    nlohmann::json snapshot(const std::function<nlohmann::json()>& inventory);
private:
    struct Process {
        uint64_t start = 0, ticks = 0, read = 0, write = 0;
        bool io = false;
        std::string owner;
        std::chrono::steady_clock::time_point time;
    };
    nlohmann::json process(int pid, const std::string& owner,
        std::chrono::steady_clock::time_point now);
    std::string proc_root_;
    std::chrono::milliseconds interval_;
    std::mutex mutex_;
    std::chrono::steady_clock::time_point sampled_{};
    nlohmann::json cache_;
    std::map<int, Process> previous_;
    uint64_t sequence_ = 0, node_total_ = 0, node_idle_ = 0;
};
}
