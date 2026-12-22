#pragma once
#include <nlohmann/json.hpp>
#include <mutex>
#include <optional>
#include <string>
struct sqlite3;
namespace r2r::core {
class TaskLaunchLedger {
public:
    explicit TaskLaunchLedger(const std::string& path);
    ~TaskLaunchLedger();
    std::optional<nlohmann::json> lookup(const std::string& id);
    // true exactly once; durable reservation precedes all execution effects.
    bool reserve(const std::string& id,const nlohmann::json& identity,const nlohmann::json& receipt);
    void complete(const std::string& id,const nlohmann::json& receipt);
private:
    sqlite3* db_=nullptr;
    std::mutex mutex_;
};
}
