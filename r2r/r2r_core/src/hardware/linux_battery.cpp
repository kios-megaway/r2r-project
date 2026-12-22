#include "r2r/hardware/linux_battery.hpp"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <string>

namespace r2r::hardware {
namespace {
std::optional<std::string> text(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::string value;
    if (!std::getline(in, value)) return std::nullopt;
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return std::nullopt;
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}
std::optional<double> number(const std::filesystem::path& path) {
    auto value = text(path);
    if (!value) return std::nullopt;
    try {
        size_t used = 0;
        double result = std::stod(*value, &used);
        if (used != value->size() || !std::isfinite(result) || result < 0) return std::nullopt;
        return result;
    } catch (...) { return std::nullopt; }
}
std::optional<double> ratio(const std::filesystem::path& battery, const char* now, const char* full) {
    const auto current = number(battery / now), maximum = number(battery / full);
    if (!current || !maximum || *maximum <= 0 || *current > *maximum) return std::nullopt;
    return *current / *maximum;
}
}
std::optional<double> read_linux_battery_soc(const std::filesystem::path& root) {
    std::error_code error;
    std::optional<double> lowest;
    std::filesystem::directory_iterator it(root, error), end;
    if (error) return std::nullopt;
    for (; it != end; it.increment(error)) {
        if (error) return std::nullopt;
        const auto battery = it->path();
        if (text(battery / "type") != std::optional<std::string>{"Battery"}) continue;
        // Do not treat wireless peripherals/USB accessories as the host battery.
        if (text(battery / "scope") == std::optional<std::string>{"Device"}) continue;
        std::error_code present_error;
        if (std::filesystem::exists(battery / "present", present_error)) {
            auto present = number(battery / "present");
            if (!present || *present != 1) continue;
        } else if (present_error) continue;
        auto soc = number(battery / "capacity");
        if (soc && *soc <= 100) soc = *soc / 100;
        else soc = ratio(battery, "energy_now", "energy_full");
        if (!soc) soc = ratio(battery, "charge_now", "charge_full");
        // Never substitute design capacity or a fabricated 100% reading.
        if (soc) lowest = lowest ? std::min(*lowest, *soc) : *soc;
    }
    if (error) return std::nullopt;
    return lowest;
}
}
