#pragma once
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace r2r::core {
struct ResourceStoreError : std::runtime_error {
    std::string code;
    ResourceStoreError(std::string code, const std::string& message)
        : std::runtime_error(message), code(std::move(code)) {}
};
// Node-local immutable resource packages; importing never executes a loader.
class ResourceStore {
public:
    explicit ResourceStore(std::filesystem::path root = {});
    static std::filesystem::path default_root();
    nlohmann::json import_package(const std::filesystem::path& source, const std::string& request_id,
                                  const std::function<bool()>& cancelled = {});
    nlohmann::json get(const std::string& package_id) const;
    nlohmann::json list(size_t offset = 0, size_t limit = 100) const;
private:
    std::filesystem::path root_;
};
}
