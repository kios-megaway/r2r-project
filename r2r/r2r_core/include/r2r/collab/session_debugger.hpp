#pragma once
#include <nlohmann/json.hpp>
#include <functional>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace r2r::collab {
void redact_debug_value(nlohmann::json& value);
// Scheduler-boundary debugger. Parked work owns no worker/pool thread.
// A debugger is allocated only for an explicitly enabled session.
class SessionDebugger {
public:
    using Launch = std::function<void()>;
    explicit SessionDebugger(const nlohmann::json& options);
    static void validate(const nlohmann::json& options);
    bool admit(const std::string& id, bool structural, Launch launch,
               const std::string& definition_id = "");
    void settled(const std::string& id);
    void interrupt(const std::vector<std::string>& ids);
    nlohmann::json control(const std::string& action, const nlohmann::json& params);
    nlohmann::json snapshot() const;
    void close();
    std::chrono::steady_clock::time_point clock() const;
private:
    struct Pending { bool structural; Launch launch; std::string definition; };
    nlohmann::json snapshot_locked() const;
    void update_clock_locked() const;
    mutable std::chrono::steady_clock::time_point last_clock_ = std::chrono::steady_clock::now();
    mutable std::chrono::steady_clock::duration suspended_{};
    mutable std::mutex mutex_;
    std::map<std::string, Pending> pending_;
    std::set<std::string> active_, breakpoints_;
    bool paused_ = false, closed_ = false, stepping_ = false;
    size_t credits_ = 0;
    uint64_t revision_ = 1;
    std::string hit_, selected_;
    std::map<std::string,std::pair<std::string,nlohmann::json>> receipts_;
    std::deque<std::string> receipt_order_;
};
}
