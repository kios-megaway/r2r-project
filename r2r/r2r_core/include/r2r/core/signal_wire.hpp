#pragma once
#include <atomic>
#include <chrono>
#include <nlohmann/json.hpp>
#include <unistd.h>

namespace r2r::core {
// Shared by Python/native Workers and scheduler control nodes. Data remains the
// public payload; envelope identity prevents duplicate transport delivery from
// refreshing a fact's TTL or reset window.
inline nlohmann::json signal_wire(const std::string& session, const std::string& step,
                                 const std::string& name, const nlohmann::json& data) {
    static std::atomic<uint64_t> sequence{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return {{"schema_version", "r2r.signal.v2"}, {"session_id", session}, {"step_id", step},
        {"signal_name", name}, {"event_id", std::to_string(getpid())+"-"+std::to_string(now)+"-"+std::to_string(++sequence)}, {"data", data}};
}
} // namespace r2r::core
