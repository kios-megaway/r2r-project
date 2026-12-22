#pragma once
#include "r2r/core/primitive_catalog.hpp"
#include "r2r/core/python_process_pool.hpp"
#include "r2r/core/primitives.hpp"
#include <functional>
#include <mutex>

namespace r2r::core {
struct PrimitiveDistributionOptions {
    bool enabled = false;
    size_t max_bytes = 64 * 1024 * 1024;
    size_t max_files = 1024;
    size_t max_peers = 3;
    std::vector<EnvironmentScan> python_directories;
    std::vector<PoolEnvironment> python_environments;
    std::string cpp_directory;
    RobotModel robot;
};

class PrimitiveDistribution {
public:
    using Peers = std::function<std::vector<std::string>()>;
    using Fetch = std::function<ExecutionResult(const std::string&, const nlohmann::json&)>;
    PrimitiveDistribution(PrimitiveCatalog& catalog, Peers peers, Fetch fetch);
    void configure(PrimitiveDistributionOptions options);
    ExecutionResult export_package(const nlohmann::json& request);
    ExecutionResult ensure(const std::string& reference, const nlohmann::json& required = nlohmann::json());
private:
    ExecutionResult install(const std::string& reference, const nlohmann::json& required,
                            const ExecutionResult& package);
    PrimitiveCatalog& catalog_;
    Peers peers_;
    Fetch fetch_;
    PrimitiveDistributionOptions options_;
    std::mutex install_mutex_, export_mutex_;
};
}
