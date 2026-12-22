#pragma once
#include <mutex>
#include <string>
#include <sys/types.h>
#include <nlohmann/json.hpp>

namespace r2r::core {
// One persistent coordinator process; RPC loss never causes automatic execution replay.
class WorkflowServiceProcess {
public:
    ~WorkflowServiceProcess();
    void start(const std::string& config, const std::string& python, const std::string& root);
    nlohmann::json request(const std::string& method, const nlohmann::json& params);
    void stop();
private:
    nlohmann::json exchange(const nlohmann::json& message);
    std::mutex mutex_;
    int fd_ = -1;
    pid_t pid_ = -1;
    bool healthy_ = false;
};
}
