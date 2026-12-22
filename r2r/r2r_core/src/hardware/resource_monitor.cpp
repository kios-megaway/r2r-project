#include "r2r/hardware/resource_monitor.hpp"
#include "r2r/hardware/linux_battery.hpp"
#include <spdlog/spdlog.h>
#include <dlfcn.h> // Dynamic Link Library Loading
#include <fstream>
#include <sstream>
#include <numeric>
#include <unistd.h>
#include <sys/utsname.h>
#include <filesystem>
#include <cstring>
#include <climits>
#include <cmath>

namespace r2r::hardware {

// =============================================================================
// Construction and Resolution ( Plugin Loading Management )
// =============================================================================

ResourceMonitor::ResourceMonitor(const std::string& plugin_path) {
    // 1. Attempt to load plugins
    if (!plugin_path.empty()) {
        load_plugin(plugin_path);
    }

    // 2. Resource requirements for initializing default regression logic without loading plugins
    if (!backend_) {
        spdlog::info("[Hardware] Using Default Linux Generic Monitor (Fallback)");
        prev_cpu_times_ = get_linux_cpu_times();
    }
}

ResourceMonitor::~ResourceMonitor() {
    // Destroy Backend Examples
    if (backend_ && destroy_func_) {
        destroy_func_(backend_);
        backend_ = nullptr;
    }
    // Close the dynamic library handle
    if (plugin_handle_) {
        dlclose(plugin_handle_);
        plugin_handle_ = nullptr;
    }
}

void ResourceMonitor::load_plugin(const std::string& path) {
    spdlog::info("[Hardware] Loading monitor plugin: {}", path);

    // Clean up old resources (if any)
    if (backend_ && destroy_func_) {
        destroy_func_(backend_);
        backend_ = nullptr;
    }
    if (plugin_handle_) {
        dlclose(plugin_handle_);
        plugin_handle_ = nullptr;
    }

    // 1. Open .so file
    // RRTLD_NOW: Parsing symbol immediately
    // RTLD_LOCAL: symbol does not export to other libraries ( to prevent conflicts of naming )
    plugin_handle_ = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!plugin_handle_) {
        spdlog::error("[Hardware] Failed to load plugin: {}", dlerror());
        return;
    }

    // 2. Retrieving plant function symbol
    // Note: The function name here must match the name exported from extern "C" in the backend plugin
    auto create_func = (CreateBackendFunc)dlsym(plugin_handle_, "create_monitor_backend");
    destroy_func_ = (DestroyBackendFunc)dlsym(plugin_handle_, "destroy_monitor_backend");

    if (!create_func || !destroy_func_) {
        spdlog::error("[Hardware] Plugin missing factory symbols (create/destroy_monitor_backend)");
        dlclose(plugin_handle_);
        plugin_handle_ = nullptr;
        return;
    }

    // 3. Create backend examples
    backend_ = create_func();
    if (!backend_ || !backend_->init()) {
        spdlog::error("[Hardware] Backend init failed or returned null");
        if (backend_ && destroy_func_) destroy_func_(backend_);
        backend_ = nullptr;
        dlclose(plugin_handle_);
        plugin_handle_ = nullptr;
        return;
    }

    spdlog::info("[Hardware] Backend loaded successfully: {}", backend_->name());
}

// =============================================================================
// Core collection logic (get_status)
// =============================================================================

r2r::ResourceStatus ResourceMonitor::get_status() {
    std::lock_guard<std::mutex> lock(mutex_);
    r2r::ResourceStatus status;
    status.available_vram_mb = -1;
    status.vram_usage = -1;
    status.temperature_c = -1;

    if (backend_) {
        // --- policy A: Delegated to the manufacturer plugin ---

        // 1. RAM
        auto ram = backend_->get_system_memory();
        status.ram_usage = ram.first;
        status.available_ram_mb = ram.second;

        // 2. Visibility
        auto vram = backend_->get_vram();
        status.vram_usage = vram.first;
        status.available_vram_mb = vram.second;

        // 3. Numerical Usage (CPU & XPU)
        status.cpu_usage = backend_->get_cpu_usage();
        status.xpu_utilization = backend_->get_xpu_utilization();

        // 4. Other environmental indicators
        status.telemetry_source = backend_->name();
        status.temperature_c = backend_->get_temperature();
        status.battery_soc = backend_->get_battery_soc();

    } else {
        // Generic Linux telemetry uses procfs and available device sysfs counters.

        // 1. Memory ( Parsing /proc/meminfo)
        auto ram_stats = read_system_memory_stats();
        status.ram_usage = ram_stats.first;
        status.available_ram_mb = ram_stats.second;

        // Dedicated GPU memory remains unknown when the driver exposes no counters.
        auto vram_stats = read_vram_stats();
        status.vram_usage = vram_stats.first;
        status.available_vram_mb = vram_stats.second;

        // 3. CPU ( parsing /proc/stat)
        status.cpu_usage = read_cpu_usage();

        status.telemetry_source = "linux_proc_sysfs";
        std::error_code error;
        const std::filesystem::path drm("/sys/class/drm");
        for (std::filesystem::directory_iterator it(drm,error), end; it!=end && !error; it.increment(error)) {
            const auto name=it->path().filename().string();
            if(name.rfind("card",0)!=0 || name.size()==4 || name.find_first_not_of("0123456789",4)!=std::string::npos)continue;
            std::ifstream load(it->path()/"device/gpu_busy_percent");
            double utilization;
            if(load>>utilization && std::isfinite(utilization) && utilization>=0 && utilization<=100)
                status.xpu_utilization[it->path().filename().string()]=utilization/100;
        }
        error.clear();
        const std::filesystem::path thermal("/sys/class/thermal");
        for (std::filesystem::directory_iterator it(thermal,error), end; it!=end && !error; it.increment(error)) {
            std::ifstream input(it->path()/"temp");
            double millidegrees;
            if(input>>millidegrees && std::isfinite(millidegrees) && millidegrees>=0 && millidegrees<=250000)
                status.temperature_c=std::max(status.temperature_c,millidegrees/1000);
        }
        status.battery_soc = read_battery_soc();
    }

    auto valid_ratio=[](double n){return std::isfinite(n) && n>=0 && n<=1;};
    status.cpu_measured=valid_ratio(status.cpu_usage);
    status.ram_measured=valid_ratio(status.ram_usage) && status.available_ram_mb>=0;
    status.vram_measured=valid_ratio(status.vram_usage) && status.available_vram_mb>=0;
    status.temperature_measured=std::isfinite(status.temperature_c) && status.temperature_c>=0 && status.temperature_c<=250;
    for(auto it=status.xpu_utilization.begin();it!=status.xpu_utilization.end();)
        if(!valid_ratio(it->second))it=status.xpu_utilization.erase(it);else ++it;

    // Plugins follow the same contract; invalid readings remain unknown.
    if (!status.battery_soc_known()) status.battery_soc = -1.0;
    status.telemetry_sample_steady_ms=std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    cached_status_ = status;
    return status;
}

// =============================================================================
// Default Back Implementation (Fallback Implementations)
// =============================================================================

// --- CPU ---
std::vector<int64_t> ResourceMonitor::get_linux_cpu_times() {
    std::vector<int64_t> times;
    std::ifstream file("/proc/stat");
    if (file.is_open()) {
        std::string line;
        std::getline(file, line); // The first line is usually "cpu..."
        std::istringstream ss(line);
        std::string label;
        ss >> label;
        if (label == "cpu") {
            int64_t val;
            while (ss >> val) times.push_back(val);
        }
    }
    return times;
}

double ResourceMonitor::read_cpu_usage() {
    auto curr_times = get_linux_cpu_times();
    if (curr_times.size()<4 || prev_cpu_times_.size()<4 || curr_times.size()!=prev_cpu_times_.size()) {
        prev_cpu_times_=curr_times;
        return -1.0;
    }

    // guest and guest_nice are already included in user/nice by Linux.
    const size_t fields=std::min<size_t>(8,curr_times.size());
    const int64_t prev_idle=prev_cpu_times_[3]+(fields>4?prev_cpu_times_[4]:0);
    const int64_t curr_idle=curr_times[3]+(fields>4?curr_times[4]:0);
    const int64_t prev_total=std::accumulate(prev_cpu_times_.begin(),prev_cpu_times_.begin()+fields,int64_t(0));
    const int64_t curr_total=std::accumulate(curr_times.begin(),curr_times.begin()+fields,int64_t(0));

    int64_t total_diff = curr_total - prev_total;
    int64_t idle_diff = curr_idle - prev_idle;

    prev_cpu_times_ = curr_times;

    if (total_diff<=0 || idle_diff<0 || idle_diff>total_diff)return -1.0;

    double usage = 1.0 - (double)idle_diff / total_diff;
    return usage < 0.0 ? 0.0 : usage;
}

// --- Memory ---
std::pair<double, int> ResourceMonitor::read_system_memory_stats() {
    std::ifstream file("/proc/meminfo");
    long total_kb = 0;
    long available_kb = -1;
    std::string line;

    while (std::getline(file, line)) {
        std::istringstream ss(line);
        std::string label;
        ss >> label;
        if (label == "MemTotal:") ss >> total_kb;
        else if (label == "MemAvailable:") ss >> available_kb;

        if (total_kb > 0 && available_kb >= 0) break;
    }

    if(total_kb<=0 || available_kb<0 || available_kb>total_kb || available_kb/1024>INT_MAX)return {-1.0,-1};

    double usage = 1.0 - (double)available_kb / total_kb;
    return {usage, (int)(available_kb / 1024)};
}

std::pair<double, int> ResourceMonitor::read_vram_stats() {
    uint64_t total=0,used=0;
    size_t devices=0;
    std::error_code error;
    const std::filesystem::path drm("/sys/class/drm");
    for(std::filesystem::directory_iterator it(drm,error),end;it!=end && !error;it.increment(error)) {
        // Connector directories point at the same device; only count cardN.
        const auto name=it->path().filename().string();
        if(name.rfind("card",0)!=0 || name.size()==4 || name.find_first_not_of("0123456789",4)!=std::string::npos)continue;
        uint64_t card_total=0,card_used=0;
        std::ifstream total_file(it->path()/"device/mem_info_vram_total");
        std::ifstream used_file(it->path()/"device/mem_info_vram_used");
        if(total_file>>card_total && used_file>>card_used && card_total>0 && card_used<=card_total) {
            // A node-wide scalar must not add disjoint GPU memory arenas.
            if(++devices>1)return {-1,-1};
            total=card_total;used=card_used;
        }
    }
    if(!total)return {-1,-1};
    return {double(used)/total,int(std::min<uint64_t>((total-used)/(1024*1024),INT_MAX))};
}

// --- Misc ---
double ResourceMonitor::read_battery_soc() {
    return read_linux_battery_soc().value_or(-1.0);
}

// =============================================================================
// Static Info (Static Info)
// This information usually doesn't change as it is running, so just read the OS information.
// =============================================================================

std::string ResourceMonitor::get_os_version() {
    std::ifstream file("/etc/os-release");
    std::string line;
    while (std::getline(file, line)) {
        if (line.find("PRETTY_NAME=") == 0) {
            std::string name = line.substr(12);
            // Remove quotes
            if (name.size() >= 2 && name.front() == '"' && name.back() == '"') {
                return name.substr(1, name.size() - 2);
            }
            return name;
        }
    }
    return "Linux (Generic)";
}

std::string ResourceMonitor::get_kernel_version() {
    struct utsname buffer;
    if (uname(&buffer) == 0) return std::string(buffer.release);
    return "Unknown";
}

std::string ResourceMonitor::get_cpu_arch() {
    struct utsname buffer;
    if (uname(&buffer) == 0) return std::string(buffer.machine);
    return "Unknown";
}

int ResourceMonitor::get_total_memory_mb() {
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_size = sysconf(_SC_PAGE_SIZE);
    return (pages * page_size) / (1024 * 1024);
}

} // namespace r2r::hardware
