#pragma once

#include <string>
#include <vector>
#include <map>
#include <optional>
#include <mutex>
#include <cstdint>
#include <stdexcept>
#include <nlohmann/json.hpp>

namespace r2r::collab {

// [Refactor] TaskPlan is now a complete JSON object
// Examples of structures:
// {
//   "id": "task_id",
//   "type": "graph",
//   "roles": [...],
//   "steps": [
//      { "step_id": "...", "action": "...", "depends_on": [...] }
//   ]
// }
using TaskPlan = nlohmann::json;

struct TaskRegistryError : std::runtime_error {
    std::string code;
    TaskRegistryError(std::string code, const std::string& message)
        : std::runtime_error(message), code(std::move(code)) {}
};

class TaskRegistry {
public:
    TaskRegistry() = default;
    ~TaskRegistry() = default;

    // Load profile ( support .yaml, .yml, .json)
    bool load_config(const std::string& file_path);

    // Load directly from the JSON string
    bool load_from_json_string(const std::string& json_content);

    // Get Task Scheme ( back to JSON object )
    std::optional<TaskPlan> get_plan(const std::string& task_id);

    // Get all registered jobs ID
    std::vector<std::string> list_tasks();

    // Atomic transactions: parse all sources before replacing the live snapshot.
    // Directories discover YAML/JSON task files recursively, in stable order.
    nlohmann::json load_sources(const std::vector<std::string>& paths, bool replace,
                               std::optional<uint64_t> expected_revision = {}, bool allow_missing = false);
    nlohmann::json reload(uint64_t expected_revision);
    nlohmann::json snapshot(bool include_plans = false);
    nlohmann::json describe(const std::string& id);
    nlohmann::json put(const TaskPlan& plan, uint64_t expected_revision);
    nlohmann::json remove(const std::string& id, uint64_t expected_revision);

    // Explicit empty state. Project reload uses atomic load_sources(..., true)
    // so a malformed replacement cannot leave the previous registry empty.
    void clear();

private:
    // Internal storage: TaskID - > TaskJSON
    std::map<std::string, TaskPlan> registry_;
    std::mutex mutex_;
    uint64_t revision_ = 0;
    std::vector<std::string> sources_;
    std::map<std::string, std::string> origins_;
    void check_revision(std::optional<uint64_t> expected) const;
    nlohmann::json snapshot_locked(bool include_plans) const;
};

} // namespace r2r::collab
