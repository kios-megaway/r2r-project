#pragma once
#include <filesystem>
#include <optional>

namespace r2r::hardware {
// Linux power_supply ABI. No shell, daemon, UPower, or simulated discharge.
// std::nullopt means no applicable battery or no usable measurement.
// Multiple system batteries use the lowest measured SOC (conservative policy).
std::optional<double> read_linux_battery_soc(
    const std::filesystem::path& root = "/sys/class/power_supply");
}
