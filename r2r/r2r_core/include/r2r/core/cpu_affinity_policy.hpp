#pragma once

#include <nlohmann/json.hpp>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

namespace r2r::core {
class CpuAffinityConfigError : public std::invalid_argument {
public:
    using std::invalid_argument::invalid_argument;
};

// The Linux Worker uses cpu_set_t (CPU_SETSIZE == 1024). Validate wire/config
// values without consulting the coordinator's CPUs: availability is node-local.
struct CpuAffinityPolicy {
    static constexpr int max_cpu_id = 1023;
    std::vector<int> cores;
    std::vector<int> excluded;

    static CpuAffinityPolicy parse(const nlohmann::json& object, const std::string& prefix = "") {
        if (!object.is_object()) throw std::invalid_argument("CPU policy requires an object");
        auto read = [&](const char* name) {
            std::vector<int> values;
            const auto field = prefix + name;
            if (!object.contains(field)) return values;
            const auto& input = object.at(field);
            if (!input.is_array()) throw std::invalid_argument(field + " must be an integer array");
            if (input.size() > static_cast<size_t>(max_cpu_id + 1))
                throw std::invalid_argument(field + " contains too many CPUs");
            for (const auto& item : input) {
                if (!item.is_number_integer() ||
                    (item.is_number_unsigned() ? item.get<uint64_t>() > max_cpu_id :
                     item.get<int64_t>() < 0 || item.get<int64_t>() > max_cpu_id))
                    throw std::invalid_argument(field + " requires integer CPU IDs in 0..1023 (no booleans/floats)");
                values.push_back(item.get<int>());
            }
            std::sort(values.begin(), values.end());
            if (std::adjacent_find(values.begin(), values.end()) != values.end())
                throw std::invalid_argument(field + " contains duplicate CPU IDs");
            return values;
        };
        CpuAffinityPolicy policy;
        policy.cores = read("cpu_cores");
        policy.excluded = read("cpu_exclude");
        return policy;
    }
};
} // namespace r2r::core
