#pragma once
#include <nlohmann/json.hpp>
#include <mutex>
#include <set>
#include <string>
#include <vector>
struct sqlite3;

namespace r2r::collab {
// One authority per persistent node ledger. No expiry-based device unlock.
class DeviceAuthority {
public:
    using Json = nlohmann::json;
    explicit DeviceAuthority(const std::string& path);
    ~DeviceAuthority();
    DeviceAuthority(const DeviceAuthority&) = delete;
    DeviceAuthority& operator=(const DeviceAuthority&) = delete;
    static std::vector<std::string> validate_devices(const Json&);
    Json acquire(const std::string& session, const std::string& step,
                 const std::string& primitive, const Json& devices);
    // Called only after the executor returns. A killed executor never proves stop.
    bool settle(const std::string& activation, const Json& grants, const Json& data,
                bool killed = false, bool not_started = false, bool executor_returned = true);
    void abandon_session(const std::string& session);
    Json held();
    Json action(const std::string& activation);
    Json reconcile(const std::string& activation, const Json& receipt);
private:
    Json action_locked(const std::string&);
    bool valid_receipt(const Json& action, const Json& receipt) const;
    void exec(const char* sql);
    sqlite3* db_ = nullptr;
    int lock_fd_ = -1;
    std::string authority_id_;
    int64_t generation_ = 0;
    std::set<std::string> inflight_;
    std::mutex mutex_;
};
}
