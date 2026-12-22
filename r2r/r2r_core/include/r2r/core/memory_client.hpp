#pragma once
#include <nlohmann/json.hpp>
namespace r2r::core {
nlohmann::json local_memory_request(const nlohmann::json& params);
}
