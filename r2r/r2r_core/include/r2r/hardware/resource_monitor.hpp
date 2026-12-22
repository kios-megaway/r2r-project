#pragma once

#include "r2r/types.hpp"
#include "r2r/hardware/monitor_backend.hpp" // Include interfaces
#include <memory>
#include <string>
#include <mutex>
#include <vector> // [Fix] Added vector for prev_cpu_times_

namespace r2r::hardware {

class ResourceMonitor {
public:
    // Construct Functions Accept Plugin Path
    explicit ResourceMonitor(const std::string& plugin_path = "");
    ~ResourceMonitor();

    r2r::ResourceStatus get_status();

    // ( usually determines ) by OS.
    std::string get_os_version();
    std::string get_kernel_version();
    std::string get_cpu_arch();
    int get_total_memory_mb();

private:
    void load_plugin(const std::string& path);

    // [Fix] Declaration of private auxiliary functions performed in .cpp (Fallback Logic)
    std::vector<int64_t> get_linux_cpu_times();
    double read_cpu_usage();
    std::pair<double, int> read_system_memory_stats();
    std::pair<double, int> read_vram_stats();
    double read_battery_soc();

private:
    std::mutex mutex_;
    r2r::ResourceStatus cached_status_;

    // Plugin Thread
    void* plugin_handle_ = nullptr;
    IMonitorBackend* backend_ = nullptr;
    DestroyBackendFunc destroy_func_ = nullptr;

    // Cache by default
    std::vector<int64_t> prev_cpu_times_;
};

} // namespace r2r::hardware
