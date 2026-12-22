#pragma once

#include "r2r/types.hpp"
#include <nlohmann/json.hpp>
#include <climits>
#include <chrono>
#include <algorithm>

namespace r2r::hardware {
inline nlohmann::json resource_telemetry_json(const ResourceStatus& resource) {
    using Json = nlohmann::json;
    const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t age=resource.telemetry_sample_steady_ms<0?-1:std::max<int64_t>(0,now-resource.telemetry_sample_steady_ms);
    return {{"schema_version", "r2r.resources.v1"}, {"source", resource.telemetry_source},
        {"sample_age_ms",age<0?Json():Json(age)}, {"fresh",age>=0 && age<=5000},
        {"cpu_usage", resource.cpu_measured ? Json(resource.cpu_usage) : Json()},
        {"ram_usage", resource.ram_measured ? Json(resource.ram_usage) : Json()},
        {"available_ram_mb", resource.ram_measured ? Json(resource.available_ram_mb) : Json()},
        {"vram_usage", resource.vram_measured ? Json(resource.vram_usage) : Json()},
        {"available_vram_mb", resource.vram_measured ? Json(resource.available_vram_mb) : Json()},
        {"xpu_utilization", resource.xpu_utilization},
        {"temperature_c", resource.temperature_measured ? Json(resource.temperature_c) : Json()}};
}
inline ResourceStatus resource_telemetry_from_json(const nlohmann::json& value) {
    ResourceStatus resource;
    if (!value.is_object() || value.value("schema_version", nlohmann::json()) != "r2r.resources.v1") return resource;
    if(value.contains("sample_age_ms") && value["sample_age_ms"].is_number_integer()) {
        const double age=value["sample_age_ms"].get<double>();
        const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if(std::isfinite(age) && age>=0 && age<=now)resource.telemetry_sample_steady_ms=now-static_cast<int64_t>(age);
    }
    auto ratio = [&](const char* name, double& output) {
        if (!value.contains(name) || !value[name].is_number()) return false;
        const double n = value[name].get<double>();
        if (!std::isfinite(n) || n < 0 || n > 1) return false;
        output=n; return true;
    };
    auto memory = [&](const char* name, int& output) {
        if (!value.contains(name) || !value[name].is_number_integer()) return false;
        const auto& n=value[name];
        if (n.is_number_unsigned() ? n.get<uint64_t>() > INT_MAX : n.get<int64_t>() < 0 || n.get<int64_t>() > INT_MAX) return false;
        output=n.get<int>();return true;
    };
    resource.cpu_measured=ratio("cpu_usage",resource.cpu_usage);
    resource.ram_measured=ratio("ram_usage",resource.ram_usage) && memory("available_ram_mb",resource.available_ram_mb);
    resource.vram_measured=ratio("vram_usage",resource.vram_usage) && memory("available_vram_mb",resource.available_vram_mb);
    if(value.contains("temperature_c") && value["temperature_c"].is_number()) {
        const double n=value["temperature_c"].get<double>();
        if(std::isfinite(n) && n>=-50 && n<=250) {resource.temperature_c=n;resource.temperature_measured=true;}
    }
    if(value.contains("xpu_utilization") && value["xpu_utilization"].is_object())
        for(const auto& item:value["xpu_utilization"].items()) {
            if(!item.value().is_number())continue;
            const double n=item.value().get<double>();
            if(std::isfinite(n) && n>=0 && n<=1)resource.xpu_utilization[item.key()]=n;
        }
    if(value.contains("source") && value["source"].is_string())resource.telemetry_source=value["source"].get<std::string>();
    return resource;
}
}  // namespace r2r::hardware
