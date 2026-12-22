#pragma once

#include <string>
#include <map>
#include <vector>
#include <utility>

namespace r2r::hardware {

/**
 * @brief Hardware Monitor Backend Interface
 * Third-party chip manufacturers need to implement this interface and compile it into .so
 */
class IMonitorBackend {
public:
    virtual ~IMonitorBackend() = default;

    // --- Initialization and destruction of ---
    virtual bool init() = 0;
    virtual std::string name() const = 0; // e.g. "Nvidia_Orin_Backend"

    // --- Core surveillance indicator ---

    // Return to <RAM usage (0-1), remaining MB>
    virtual std::pair<double, int> get_system_memory() = 0;

    // Return to <VRAM usage (0-1), remaining MB>
    // Could be the same as system_memory for a unified memory structure
    virtual std::pair<double, int> get_vram() = 0;

    // returns <UnitID, utilization (0-1)>
    // e.g., {"gpu": 0.4, "dla0": 0.8}
    virtual std::map<std::string, double> get_xpu_utilization() = 0;

    // returns CPU's overall utilization factor (0-1)
    virtual double get_cpu_usage() = 0;

    // CPU Temperature ( )
    virtual double get_temperature() = 0;

    // [0,1]; / cannot read back -1, not simulated
    virtual double get_battery_soc() = 0;
};

// Plugin Export Function Type Definition
typedef IMonitorBackend* (*CreateBackendFunc)();
typedef void (*DestroyBackendFunc)(IMonitorBackend*);

} // namespace r2r::hardware
