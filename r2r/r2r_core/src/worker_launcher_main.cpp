/**
 * @file worker_launcher_main.cpp
 * @brief daemon started the independent Worker portal through exec.
 *
 * Sets the SIGPIPE to attach the cancellation sign by paragraph name and the time offset to share the memory and then enters the worker_main_loop.
 *
 * Start parameters are constructed by PythonWorkerProcess: :start():
 *   --in-fd N command input conduit fd
 *   --out-fd N Outcome Output Pipefd
 *   --worker-id Kworker slot number
 *   --script-dir DIR   Python Source Directory
 *   --cancel-shm NAME Unnamed Mark shared memory section
 *   --cancel-slot K Undo Index
 *   Total number of --cancel-count N cancelled slots
 *   --time-shm NAME Time offset shared memory memory name, empty
 * Environmental variables R2R_ZENOH_CONFIG, R2R_PY_MODULE_DIR, R2R_PYTHON_RUNTIME_DIR cross-exec succession.
 */

#include "r2r/core/python_process_pool.hpp"
#include "r2r/core/packaged_runtime.hpp"
#include <iostream>
#include "r2r/core/native_primitive.hpp"
#include "r2r/core/worker_cancel.hpp"
#include "r2r/core/worker_time.hpp"

#include <spdlog/spdlog.h>

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

// Very simple parameter resolution: --key value. Missing default returns.
const char* arg_val(int argc, char** argv, const char* key, const char* def = nullptr) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], key) == 0) return argv[i + 1];
    }
    return def;
}

int arg_int(int argc, char** argv, const char* key, int def) {
    const char* v = arg_val(argc, argv, key, nullptr);
    if (!v) return def;
    try { return std::stoi(v); } catch (...) { return def; }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (r2r::core::PackagedRuntime::prepare_libraries(argc, argv)) return 0;
    } catch (const std::exception& e) {
        std::cerr << "Runtime library selection failed: " << e.what() << '\n';
        return 2;
    }

    // CLI only output a summary of logs below the error level by daemon; leave the information here to check the worker startup.
    spdlog::set_level(spdlog::level::info);

    // exec no longer inherits the SIGPIPE disposition set up by daemon, and must ignore it:
    // write will trigger SIGPIPE, the default action kill process. Ignored after write returns to EPIPE,
    // The error path is handled properly by the daemon fork-era ignore_sigpipe.
    std::signal(SIGPIPE, SIG_IGN);

    const int in_fd = arg_int(argc, argv, "--in-fd", -1);
    const int out_fd = arg_int(argc, argv, "--out-fd", -1);
    const int worker_id = arg_int(argc, argv, "--worker-id", -1);
    const char* script_dir = arg_val(argc, argv, "--script-dir", "");
    const char* cancel_shm = arg_val(argc, argv, "--cancel-shm", "");
    const int cancel_slot = arg_int(argc, argv, "--cancel-slot", -1);
    const int cancel_count = arg_int(argc, argv, "--cancel-count", 0);
    const char* time_shm = arg_val(argc, argv, "--time-shm", "");

    if (in_fd < 0 || out_fd < 0 || worker_id < 0 || !script_dir[0]) {
        spdlog::error("[r2r_worker] 缺少必需参数（--in-fd/--out-fd/--worker-id/--script-dir）");
        return 2;
    }

    // 1. attach Unnamed Section (anonymized mapping after exec, reconnected by name)
    if (cancel_shm[0] && cancel_slot >= 0 && cancel_count > 0) {
        if (!r2r::core::attach_worker_cancel_slot(cancel_shm,
                                                  static_cast<size_t>(cancel_slot),
                                                  static_cast<size_t>(cancel_count))) {
            // Non-lethal: worker_is_cancelled constant false, defunctional but still capable of running when attach fails
            spdlog::warn("[r2r_worker {}] attach 取消段失败，取消功能不可用", worker_id);
        }
    }

    // 2. attach Named Time Offset (optional; default time degradation to uncorrected system clocks, consistent with old behaviour)
    if (time_shm[0]) {
        if (!r2r::core::attach_worker_time_slot(time_shm)) {
            spdlog::warn("[r2r_worker {}] attach 时间段失败，时间退化为未校正系统时钟", worker_id);
        }
    }

    spdlog::info("[r2r_worker {}] 启动：in_fd={} out_fd={} script_dir={}",
                 worker_id, in_fd, out_fd, script_dir);

    // 3. enters the same main cycle as the fork era (Py_Initialize + Registered zenoh + Injecting stream + command)
    #ifdef R2R_NATIVE_WORKER
    r2r::core::native_worker_main_loop(in_fd, out_fd, script_dir, worker_id);
#else
    r2r::core::worker_main_loop(in_fd, out_fd, script_dir, worker_id);
#endif

    // The main cycle returns only when the pipe EOF / is fatally wrong
    spdlog::info("[r2r_worker {}] 主循环退出", worker_id);
    return 0;
}
