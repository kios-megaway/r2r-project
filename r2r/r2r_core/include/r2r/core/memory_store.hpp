#pragma once
#include <nlohmann/json.hpp>
#include <mutex>
#include <stdexcept>
#include <string>
struct sqlite3;
namespace r2r::core {
class MemoryError : public std::runtime_error {
public:
    const std::string code;
    MemoryError(std::string code, const std::string& message)
        : std::runtime_error(message), code(std::move(code)) {}
};
class MemoryStore {
public:
    explicit MemoryStore(const std::string& path);
    ~MemoryStore();
    MemoryStore(const MemoryStore&) = delete;
    MemoryStore& operator=(const MemoryStore&) = delete;
    nlohmann::json call(const nlohmann::json& params);
private:
    sqlite3* db_ = nullptr;
    std::mutex mutex_;
};
}
