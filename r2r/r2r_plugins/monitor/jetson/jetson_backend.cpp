#include "r2r/hardware/monitor_backend.hpp"
#include "r2r/hardware/linux_battery.hpp"
#include <iostream>
#include <fstream>
#include <sstream>
#include <vector>
#include <cmath>

// Assumptions are Jetson platforms, read Tegra Stats
// libnvidia-ml.so (NVML) or /sys/devices/gpu.0/load read in actual production

class NvidiaOrinBackend : public r2r::hardware::IMonitorBackend {
public:
    bool init() override {
        // Initialize NVML or check whether the driver exists
        return true;
    }

    std::string name() const override { return "Nvidia_Orin_Tegra_Driver"; }

    std::pair<double, int> get_system_memory() override {
        // Read /proc/ meminfo
        long total = 0, avail = 0;
        std::ifstream f("/proc/meminfo");
        std::string s;
        while(f >> s) {
            if (s == "MemTotal:") f >> total;
            if (s == "MemAvailable:") f >> avail;
        }
        if (total == 0) return {0, 0};
        return { 1.0 - (double)avail/total, (int)(avail/1024) };
    }

    std::pair<double, int> get_vram() override {
        // Jetson is the unified memory structure, VRAM = RAM
        return get_system_memory();
    }

    std::map<std::string, double> get_xpu_utilization() override {
        std::map<std::string, double> util;

        // 1. Read GPU load
        // Jetson path : /sys/devices/gpu.0/load ( value 0-1000)
        std::ifstream gpu_f("/sys/devices/gpu.0/load");
        if (gpu_f.is_open()) {
            double load; gpu_f >> load;
            util["gpu"] = load / 1000.0;
        } else {
            util["gpu"] = 0.0; // Unable to read
        }

        // 2. Read DLA (Deep Learning Accelerator) load
        // Use tegrastats interfaces or specific nv libraries, only simulations
        util["dla0"] = 0.0;
        util["dla1"] = 0.0;

        return util;
    }

    double get_cpu_usage() override {
        // Simplified CPU Read Logic
        return 0.15; // Placeholder
    }

    double get_temperature() override {
        // Read heat zone temperature
        // /sys/devices/virtual/thermal/thermal_zone0/temp
        std::ifstream f("/sys/class/thermal/thermal_zone0/temp");
        if (f.is_open()) {
            int temp; f >> temp;
            return temp / 1000.0;
        }
        return 40.0;
    }

    double get_battery_soc() override {
        // Use the same Linux power_supply measurement as the generic monitor;
        // do not fabricate chassis SOC when no battery is exposed.
        return r2r::hardware::read_linux_battery_soc().value_or(-1.0);
    }
};

// --- Export plant function (must be extern "C") ---

extern "C" {
    r2r::hardware::IMonitorBackend* create_monitor_backend() {
        return new NvidiaOrinBackend();
    }

    void destroy_monitor_backend(r2r::hardware::IMonitorBackend* p) {
        delete p;
    }
}
