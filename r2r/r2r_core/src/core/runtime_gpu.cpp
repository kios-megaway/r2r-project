#include <nlohmann/json.hpp>
#include <algorithm>
#include <map>
#include <vector>
#ifdef R2R_HAVE_NVML
#include <nvml.h>
#include <dlfcn.h>
#endif

namespace r2r::core {
void sample_runtime_gpu(nlohmann::json& snapshot) {
    using Json = nlohmann::json;
    snapshot["gpus"] = Json::array();
    snapshot["gpu_status"] = "NVML unavailable";
    for (auto& worker : snapshot["workers"]) {
        worker["resources"]["gpu_memory_bytes"] = nullptr;
        worker["resources"]["gpu_percent"] = nullptr;
    }
#ifdef R2R_HAVE_NVML
    struct Nvml {
        void* library = dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
        bool ready = false;
        decltype(&nvmlShutdown) shutdown = nullptr;
        Nvml() {
            if (!library) return;
            auto init = reinterpret_cast<decltype(&nvmlInit_v2)>(dlsym(library, "nvmlInit_v2"));
            shutdown = reinterpret_cast<decltype(shutdown)>(dlsym(library, "nvmlShutdown"));
            ready = init && shutdown && init() == NVML_SUCCESS;
        }
        ~Nvml() { if (ready) shutdown(); if (library) dlclose(library); }
    };
    static Nvml nvml;
    if (!nvml.ready) return;
    auto symbol = [&](const char* name) { return dlsym(nvml.library, name); };
    auto count_fn = reinterpret_cast<decltype(&nvmlDeviceGetCount_v2)>(symbol("nvmlDeviceGetCount_v2"));
    auto handle_fn = reinterpret_cast<decltype(&nvmlDeviceGetHandleByIndex_v2)>(symbol("nvmlDeviceGetHandleByIndex_v2"));
    auto memory_fn = reinterpret_cast<decltype(&nvmlDeviceGetMemoryInfo)>(symbol("nvmlDeviceGetMemoryInfo"));
    auto util_fn = reinterpret_cast<decltype(&nvmlDeviceGetUtilizationRates)>(symbol("nvmlDeviceGetUtilizationRates"));
    auto processes_fn = reinterpret_cast<decltype(&nvmlDeviceGetComputeRunningProcesses_v3)>(symbol("nvmlDeviceGetComputeRunningProcesses_v3"));
    auto graphics_fn = reinterpret_cast<decltype(&nvmlDeviceGetGraphicsRunningProcesses_v3)>(symbol("nvmlDeviceGetGraphicsRunningProcesses_v3"));
    auto process_util_fn = reinterpret_cast<decltype(&nvmlDeviceGetProcessUtilization)>(symbol("nvmlDeviceGetProcessUtilization"));
    unsigned count = 0;
    if (!count_fn || !handle_fn || count_fn(&count) != NVML_SUCCESS) return;
    snapshot["gpu_status"] = count ? "available" : "no_devices";
    for (unsigned index = 0; index < std::min(count, 64u); ++index) {
        nvmlDevice_t device;
        if (handle_fn(index, &device) != NVML_SUCCESS) continue;
        Json gpu = {{"index", index}, {"gpu_percent", nullptr}, {"memory_total_bytes", nullptr}, {"memory_used_bytes", nullptr}};
        nvmlMemory_t memory{};
        if (memory_fn && memory_fn(device, &memory) == NVML_SUCCESS) { gpu["memory_total_bytes"] = memory.total; gpu["memory_used_bytes"] = memory.used; }
        nvmlUtilization_t utilization{};
        if (util_fn && util_fn(device, &utilization) == NVML_SUCCESS) gpu["gpu_percent"] = utilization.gpu;
        snapshot["gpus"].push_back(gpu);
        std::map<unsigned, uint64_t> memory_by_pid;
        using ProcessQuery = decltype(processes_fn);
        ProcessQuery queries[] = {processes_fn, graphics_fn};
        for (auto query : queries) {
            if (!query) continue;
            unsigned length = 0; const auto status = query(device, &length, nullptr);
            if (status != NVML_ERROR_INSUFFICIENT_SIZE || length > 4096) continue;
            std::vector<nvmlProcessInfo_t> processes(length + 16); length = processes.size();
            if (query(device, &length, processes.data()) != NVML_SUCCESS) continue;
            for (unsigned i = 0; i < length; ++i) if (processes[i].usedGpuMemory != NVML_VALUE_NOT_AVAILABLE)
                memory_by_pid[processes[i].pid] = std::max<uint64_t>(memory_by_pid[processes[i].pid], processes[i].usedGpuMemory);
        }
        std::map<unsigned, nvmlProcessUtilizationSample_t> util_by_pid;
        if (process_util_fn) {
            unsigned length = 0;
            const unsigned long long cutoff = snapshot["sampled_at_us"].get<uint64_t>() > 2000000 ? snapshot["sampled_at_us"].get<uint64_t>() - 2000000 : 0;
            if (process_util_fn(device, nullptr, &length, cutoff) == NVML_ERROR_INSUFFICIENT_SIZE && length <= 4096) {
                std::vector<nvmlProcessUtilizationSample_t> samples(length + 16); length = samples.size();
                if (process_util_fn(device, samples.data(), &length, cutoff) == NVML_SUCCESS)
                    for (unsigned i = 0; i < length; ++i) if (samples[i].timeStamp > util_by_pid[samples[i].pid].timeStamp) util_by_pid[samples[i].pid] = samples[i];
            }
        }
        for (auto& worker : snapshot["workers"]) {
            if (!worker["resources"].value("available", false)) continue;
            const auto pid = worker.at("pid").get<unsigned>(); auto& resources = worker["resources"];
            if (memory_by_pid.count(pid)) resources["gpu_memory_bytes"] = (resources["gpu_memory_bytes"].is_null() ? uint64_t(0) : resources["gpu_memory_bytes"].get<uint64_t>()) + memory_by_pid[pid];
            if (util_by_pid.count(pid)) resources["gpu_percent"] = (resources["gpu_percent"].is_null() ? 0u : resources["gpu_percent"].get<unsigned>()) + util_by_pid[pid].smUtil;
        }
    }
#endif
}
}
