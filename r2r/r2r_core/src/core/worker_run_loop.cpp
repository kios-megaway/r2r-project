#include "r2r/core/packaged_runtime.hpp"
/**
 * @file worker_run_loop.cpp
 * @brief constructs a Worker sub-processor main cycle based on Python ABI.
 *
 * This document and Worker run on a ABI link to the corresponding r2r_worker; daemon is not linked to Python.
 * daemon and Worker share memory and conduit communications by name.
 * (shm_signal_queue, shm_ring_buffer, worker_pipe_codec) The layout must be consistent.
 */

#include "r2r/core/worker_run_loop.hpp"
#include "r2r/core/worker_cpu_affinity.hpp"
#include "r2r/core/cpu_affinity_policy.hpp"
#include "r2r/core/worker_blob_store.hpp"
#include "r2r/core/worker_pipe_codec.hpp"
#include "r2r/core/worker_time.hpp"
#include "r2r/core/worker_zenoh_module.hpp"
#include <spdlog/spdlog.h>
#include <unistd.h>
#include <cstdlib>
#include <algorithm>
#include <string>

#include <Python.h>
#include <pybind11/embed.h>
#include <pybind11/stl.h>

// Worker Python Runtime Directory (where r2r_worker_stream.py is located), CMake injection; available
// R2R_PYTHON_RUNTIME_DIR covers.
#ifndef R2R_PYTHON_RUNTIME_DIR_DEFAULT
#define R2R_PYTHON_RUNTIME_DIR_DEFAULT ""
#endif
// r2r_py Extension Module Directory, CMake Injection; can be covered by R2R_PY_MODULE_DIR.
#ifndef R2R_PY_MODULE_DIR_DEFAULT
#define R2R_PY_MODULE_DIR_DEFAULT ""
#endif

namespace py = pybind11;

namespace r2r::core {

void worker_main_loop(int pipe_in_fd, int pipe_out_fd,
                      const std::string& script_dir, int worker_id) {
    std::optional<PackagedRuntime> runtime;
    try {
        runtime = PackagedRuntime::discover();
        if (runtime) runtime->configure_worker(std::to_string(PY_MAJOR_VERSION) + "." + std::to_string(PY_MINOR_VERSION));
    } catch (const std::exception& e) {
        spdlog::critical("[Worker {}] Runtime startup failed: {}", worker_id, e.what());
        _exit(2);
    }
#ifdef R2R_WORKER_PYTHON_HOME
    ::setenv("PYTHONHOME", R2R_WORKER_PYTHON_HOME, 0);
#endif
    PyPreConfig preconfig;
    if (runtime) PyPreConfig_InitIsolatedConfig(&preconfig);
    else PyPreConfig_InitPythonConfig(&preconfig);
    const char* utf8 = std::getenv("PYTHONUTF8");
    preconfig.utf8_mode = (utf8 && std::string(utf8) == "0") ? 0 : 1;
    PyStatus status = Py_PreInitialize(&preconfig);
    if (PyStatus_Exception(status)) Py_ExitStatusException(status);
    if (runtime) {
        PyConfig config;
        PyConfig_InitIsolatedConfig(&config);
        config.install_signal_handlers = 0;
        status = PyConfig_SetBytesString(&config, &config.home, std::getenv("PYTHONHOME"));
        if (!PyStatus_Exception(status)) status = Py_InitializeFromConfig(&config);
        PyConfig_Clear(&config);
        if (PyStatus_Exception(status)) Py_ExitStatusException(status);
    } else {
        Py_Initialize();
    }
    const WorkerCpuAffinity default_cpu_affinity;
    int exit_code = 0;

    try {
        py::gil_scoped_acquire acquire;

        // 3. Add script_dir to sys.path
        py::module_ sys = py::module_::import("sys");
        if (runtime) {
            // Isolated CPython versions differ in how they handle pythonpath_env.
            const std::string paths = std::getenv("PYTHONPATH");
            auto end = paths.size();
            while (end > 0) {
                auto separator = paths.rfind(':', end - 1);
                auto begin = separator == std::string::npos ? 0 : separator + 1;
                if (begin < end) sys.attr("path").attr("insert")(0, paths.substr(begin, end - begin));
                if (separator == std::string::npos) break;
                end = separator;
            }
        }
        sys.attr("path").attr("insert")(0, script_dir);

        // 4. tried to import r2r_py module (best-effort, failed )
        //
        // r2r_py is**host** binding (bindings.cpp exposure Node/OutputStream/InputStream/
        // PrimitiveContext — used for “using Python as the main program to start the entire R2R node”
        // ** never uses **. It's `from r2r import R2RPrimitiveBase`.
        // (python_runtime/r2r/) + injection from below register_worker_zenoh_module
        // Stream/Blob/ signal API, is going to another C++ module r2r_worker_zenoh, has nothing to do with r2r_py.
        //
        // So here the Import failed to perform zero effect on the primitive, just remember debug: named environment worker (if)
        // py311) Failed because only the default r2r_py.so, ABI does not match an Import, normal
        // The phenomenon , is not a mistake. Add the r2r_py.so directory to sys.path and try it again.
        {
            const char* py_mod_env = std::getenv("R2R_PY_MODULE_DIR");
            std::string py_mod_dir = py_mod_env ? py_mod_env : R2R_PY_MODULE_DIR_DEFAULT;
            if (!py_mod_dir.empty()) {
                sys.attr("path").attr("insert")(0, py_mod_dir);
            }
        }
        try {
            py::module_::import("r2r_py");
            spdlog::info("[Worker {}] r2r_py module loaded", worker_id);
        } catch (const std::exception& e) {
            // The failure of the selected host-level binding in the primitive of , without ;ABI does not match the ( name environment ) is normal for , down to debug
            spdlog::debug("[Worker {}] r2r_py 未加载(可选,原语不依赖): {}", worker_id, e.what());
        }

        // 5. Initialise Stream support for Worker
        //    Zenoh session held by C++ (see worker_zenoh_bridge.hpp): pyzenoh's Wheel
        //    PyCMethod_New, which requires CPython 3.9+, cannot report on Python 3.8 for this project.
        try {
            // 5.1 Registered C++ Zenoh Bridge Extension Module
            register_worker_zenoh_module();

            // 5.2 Add sys.path to the Worker running time directory that follows the warehouse.
            const char* runtime_env = std::getenv("R2R_PYTHON_RUNTIME_DIR");
            std::string runtime_dir = runtime_env ? runtime_env : R2R_PYTHON_RUNTIME_DIR_DEFAULT;
            if (!runtime_dir.empty()) {
                sys.attr("path").attr("insert")(0, runtime_dir);
            }

            // 5.3 imports run and Stream API is injected into R2RPrimitiveBase
            py::module_ worker_stream = py::module_::import("r2r_worker_stream");
            worker_stream.attr("install")();

            // 5.4 unconditionally initialize Zenoh sessions (for signal transtask)
            //     is_open() returns true and does not repeat initialization
            //     If there's a stream_context, apply_stream_context() will return to this session.
            try {
                py::object zenoh_module = worker_stream.attr("_zenoh");
                if (!zenoh_module.is_none()) {
                    bool is_open = zenoh_module.attr("is_open")().cast<bool>();
                    if (!is_open) {
                        // Call init_zenoh() to open the session (using global configuration)
                        bool init_ok = worker_stream.attr("init_zenoh")().cast<bool>();
                        if (init_ok) {
                            spdlog::info("[Worker {}] Zenoh session opened for signal support", worker_id);

                        } else {
                            spdlog::warn("[Worker {}] Failed to open Zenoh session, signals will not work", worker_id);
                        }
                    } else {
                        spdlog::debug("[Worker {}] Zenoh session already open", worker_id);
                    }
                    if (zenoh_module.attr("is_open")().cast<bool>()) {
                        // One process-wide subscription, irrespective of whether the
                        // session was opened here or during module initialization.
                        // Per-step wildcard subscriptions leaked and delivered duplicates.
                        if (!zenoh_module.attr("subscribe_signal")("r2r/signal/**").cast<bool>())
                            spdlog::warn("[Worker {}] Signal subscription failed", worker_id);
                    }
                }
            } catch (const std::exception& e) {
                spdlog::warn("[Worker {}] Failed to initialize Zenoh for signals: {}", worker_id, e.what());
            }

            spdlog::info("[Worker {}] Stream 运行时就绪 (C++ Zenoh 会话, runtime_dir={})",
                         worker_id, runtime_dir);
        } catch (const std::exception& e) {
            if (runtime) throw;
            spdlog::warn("[Worker {}] Failed to initialize worker stream: {}", worker_id, e.what());
        }

        py::gil_scoped_release release;

        spdlog::info("[Worker {}] Started, listening on pipe fd={}", worker_id, pipe_in_fd);

        // 5. Main Cycle : Read Task Zoom Execute Zoom Return Results
        while (true) {
            // 5.1 Read a frame request (JSON head + original bytes of several blobs)
            //
            // Frame resolution and loop reading in worker_pipe_codec. Previously handwritten here
            // read takes everything at once is wrong with blob: only 64 KiB is in the pipeline buffer zone.
            // A 2 MB blob must have arrived many times.
            WorkerPipeMessage req_msg;
            std::string pipe_err;
            if (!read_pipe_message(pipe_in_fd, req_msg, &pipe_err)) {
                if (pipe_err == "EOF") {
                    spdlog::info("[Worker {}] Pipe closed, exiting", worker_id);
                } else {
                    spdlog::error("[Worker {}] 读取请求帧失败: {}", worker_id, pipe_err);
                }
                break;
            }

            const nlohmann::json& req_json = req_msg.header;

            // Early " Master Process Agent Stream" Program was here to handle stream_write / stream_read
            // Message type. Worker now holds Zenoh sessions directly (see worker_zenoh_bridge.hpp).
            // The primitive was no longer read and write through the pipeline and the two branches were removed.

            // Request type. Default "execute": the frame in the old format does not have this field,
            // The default value guarantees that the addition of describe does not affect the existing caller.
            std::string request_kind = req_json.value("request", "execute");

            std::string primitive_id = req_json.value("primitive_id", "");
            std::string params_json = req_json.value("params_json", "{}");
            nlohmann::json stream_context = req_json.value("stream_context", nlohmann::json::object());

            // === describe: From description only, not ===
            //
            // Why must Worker: daemon lead process never be initialized Python
            // (fork clashs with pybind11 GIL), so there is no interpreter in the main process.
            // Can import user module. spec can only read here.
            //
            // Deliberately ** does not ** capture the side effects of import: some primitive import numpy takes hundreds
            // milliseconds, that's the reason for lazy loading instead of full extraction at startup, not the problem here.
            if (request_kind == "describe") {
                nlohmann::json res;
                res["success"] = false;
                res["message"] = "";
                res["exit_code"] = 0;
                res["data"] = nlohmann::json::object();

                try {
                    py::gil_scoped_acquire acquire;

                    py::object mod = py::module_::import("primitive_instance_pool").attr("load_primitive_module")(primitive_id);
                    py::object cls = mod.attr("UserPrimitive");

                    py::object spec_obj = py::none();
                    if (py::hasattr(cls, "__r2r_spec__")) {
                        spec_obj = cls.attr("__r2r_spec__");
                    } else {
                        py::object inst = cls();
                        if (py::hasattr(inst, "spec")) spec_obj = inst.attr("spec")();
                    }

                    if (spec_obj.is_none()) {
                        res["success"] = true;
                        res["data"] = nullptr;
                    } else {
                        py::module_::import("r2r.spec_validation").attr("require_valid_spec")(spec_obj, primitive_id);
                        // Full transformation of __r2r_spec__ to JSON
                        // This dictionary should contain all the parameters of the decorator:
                        // - spec: self-presentation in primitive
                        // List of stream output ports declared by - stream_outputs:
                        // List of stream input ports declared by - stream_inputs:
                        // - name, cost, etc.
                        std::string full_spec_str = py::module_::import("json")
                                                       .attr("dumps")(spec_obj)
                                                       .cast<std::string>();
                        nlohmann::json full_spec = nlohmann::json::parse(full_spec_str);

                        // Place complete metadata in data field
                        // TaskScheduler will read spec from data
                        // Read stream port from data["stream_outputs"]/data["stream_inputs"]
                        res["data"] = full_spec;
                        res["success"] = true;
                        res["message"] = "OK";

                        spdlog::debug("[Worker {}] Extracted metadata for {}: has_spec={}, has_stream_outputs={}, has_stream_inputs={}",
                                    worker_id, primitive_id,
                                    full_spec.contains("spec"),
                                    full_spec.contains("stream_outputs"),
                                    full_spec.contains("stream_inputs"));
                    }
                } catch (const py::error_already_set& e) {
                    res["message"] = std::string("Python Exception: ") + e.what();
                    res["exit_code"] = -1;
                } catch (const std::exception& e) {
                    res["message"] = std::string("C++ Exception: ") + e.what();
                    res["exit_code"] = -2;
                }

                WorkerPipeMessage out_msg;
                out_msg.header = res;
                std::string werr;
                if (!write_pipe_message(pipe_out_fd, out_msg, &werr)) {
                    spdlog::error("[Worker {}] 写 describe 应答失败: {}", worker_id, werr);
                    break;
                }
                continue;
            }

            // === preload: Preload original (call init but not execute) ===
            //
            // Use a language that requires long initialization, such as a large model.
            // Runs while waiting for the model to be loaded. Avoids multiple loadings of the same primitive through the example pool mechanism.
            if (request_kind == "preload") {
                WorkerCpuAffinityScope affinity_scope(default_cpu_affinity);
                nlohmann::json res;
                res["success"] = false;
                res["message"] = "";
                res["exit_code"] = 0;
                res["data"] = nlohmann::json::object();

                try {
                    auto cpu = CpuAffinityPolicy::parse(req_json);
                    default_cpu_affinity.apply(cpu.cores, cpu.excluded);
                    py::gil_scoped_acquire acquire;

                    // Import Primitive_instance_pool module
                    py::module_ pool_module = py::module_::import("primitive_instance_pool");
                    py::object pool = pool_module.attr("get_global_instance_pool")();

                    // Get Initialise Configuration
                    nlohmann::json init_config = req_json.value("init_config", nlohmann::json::object());

                    // Convert JSON to Python dict
                    std::string config_str = init_config.dump();
                    py::object py_config = py::module_::import("json").attr("loads")(config_str);

                    // Call the get_or_create of the instance pool (automatically initialized)
                    py::object instance = pool.attr("get_or_create")(
                        primitive_id,
                        py_config,
                        false  // force_reinit = false, reuse already available
                    );

                    // Get instance metadata
                    py::object metadata = instance.attr("get_metadata")();
                    std::string metadata_str = py::module_::import("json")
                                                  .attr("dumps")(metadata)
                                                  .cast<std::string>();
                    res["data"] = nlohmann::json::parse(metadata_str);

                    res["success"] = true;
                    res["message"] = "Preloaded successfully";

                    spdlog::info("[Worker {}] 预加载原语 {} 成功 (耗时: {:.2f}s)",
                                 worker_id, primitive_id,
                                 res["data"].value("elapsed", 0.0));

                } catch (const py::error_already_set& e) {
                    res["message"] = std::string("Python Exception: ") + e.what();
                    res["exit_code"] = -1;
                    spdlog::error("[Worker {}] 预加载原语 {} 失败: {}", worker_id, primitive_id, e.what());
                } catch (const std::exception& e) {
                    res["message"] = std::string("C++ Exception: ") + e.what();
                    res["exit_code"] = -2;
                    spdlog::error("[Worker {}] 预加载原语 {} 失败: {}", worker_id, primitive_id, e.what());
                }

                if (!affinity_scope.restore()) {
                    spdlog::error("[Worker {}] Cannot restore preload thread CPU affinity; retiring Worker", worker_id);
                    close(pipe_in_fd); close(pipe_out_fd);
                    _exit(2); // Do not reuse or hang in model cleanup after a failed restoration.
                }
                WorkerPipeMessage out_msg;
                out_msg.header = res;
                std::string werr;
                if (!write_pipe_message(pipe_out_fd, out_msg, &werr)) {
                    spdlog::error("[Worker {}] 写 preload 应答失败: {}", worker_id, werr);
                    break;
                }
                continue;
            }

            // == sync, corrected by elderman == @elder_man
            //
            // To clean up the environment before task preheating and ensure that all primitives are loaded from scratch.
            if (request_kind == "clear_instances") {
                nlohmann::json res;
                res["success"] = false;
                res["message"] = "";

                try {
                    py::gil_scoped_acquire acquire;

                    // Import Primitive_instance_pool module
                    py::module_ pool_module = py::module_::import("primitive_instance_pool");
                    py::object cleanup_func = pool_module.attr("cleanup_global_instance_pool");

                    // Clear global case pool
                    cleanup_func();

                    res["success"] = true;
                    res["message"] = "Instance pool cleared";

                    spdlog::info("[Worker {}] 实例池已清理", worker_id);

                } catch (const py::error_already_set& e) {
                    res["message"] = std::string("Python Exception: ") + e.what();
                    spdlog::error("[Worker {}] 清理实例池失败: {}", worker_id, e.what());
                } catch (const std::exception& e) {
                    res["message"] = std::string("C++ Exception: ") + e.what();
                    spdlog::error("[Worker {}] 清理实例池失败: {}", worker_id, e.what());
                }

                WorkerPipeMessage out_msg;
                out_msg.header = res;
                std::string werr;
                if (!write_pipe_message(pipe_out_fd, out_msg, &werr)) {
                    spdlog::error("[Worker {}] 写 clear_instances 应答失败: {}", worker_id, werr);
                    break;
                }
                continue;
            }

            if (request_kind == "deliver_signal") {
                // Processing signal delivery requests
                std::string signal_name = req_json.value("signal_name", "");
                nlohmann::json signal_data = req_json.value("signal_data", nlohmann::json::object());
                nlohmann::json signal_metadata = req_json.value("signal_metadata", nlohmann::json::object());

                try {
                    py::gil_scoped_acquire acquire;

                    // Import signal_water module
                    py::module_ signal_module = py::module_::import("signal_waiter");
                    py::object get_waiter = signal_module.attr("get_signal_waiter");
                    py::object waiter = get_waiter();

                    // Convert to Python object
                    std::string data_str = signal_data.dump();
                    std::string meta_str = signal_metadata.dump();
                    py::module_ json_module = py::module_::import("json");
                    py::object py_data = json_module.attr("loads")(data_str);
                    py::object py_meta = json_module.attr("loads")(meta_str);

                    // Can not open message
                    waiter.attr("deliver_signal")(signal_name, py_data, py_meta);

                    std::string uuid_str = signal_metadata.value("signal_uuid", "unknown");
                    spdlog::debug("[Worker {}] Delivered signal '{}' (UUID: {})",
                                 worker_id, signal_name, uuid_str.substr(0, 8));

                } catch (const py::error_already_set& e) {
                    spdlog::error("[Worker {}] Failed to deliver signal '{}': {}",
                                 worker_id, signal_name, e.what());
                } catch (const std::exception& e) {
                    spdlog::error("[Worker {}] Failed to deliver signal '{}': {}",
                                 worker_id, signal_name, e.what());
                }

                // The signal delivery is one-way. There's no need to respond.
                continue;
            }

            spdlog::debug("[Worker {}] Executing: {}", worker_id, primitive_id);

            WorkerCpuAffinityScope affinity_scope(default_cpu_affinity);

            // 5.3 gives the blob input to the process transit station for the Python side to be marked down.
            //
            // If the last step is not the one to send the results because of the anomaly, it will be the last step to get back to the area.
            // The remaining returns to blob will be sent back as a cost step. The cost of emptying is constant.
            // It is not worth relying on "the last step must be finished" to save this time.
            worker_blob_store().clear_return_blobs();
            if (!req_msg.blobs.empty()) {
                size_t total = 0;
                for (const auto& b : req_msg.blobs) total += b.data.size();
                spdlog::debug("[Worker {}] 收到 {} 个入参 blob（共 {} 字节）", worker_id,
                              req_msg.blobs.size(), total);
            }
            worker_blob_store().set_input_blobs(std::move(req_msg.blobs));

            // 5.4 Implementation of Python primitive
            nlohmann::json result_json;
            result_json["success"] = false;
            result_json["message"] = "";
            result_json["exit_code"] = 0;
            result_json["data"] = nlohmann::json::object();

            try {
                auto cpu = CpuAffinityPolicy::parse(req_json);
                default_cpu_affinity.apply(cpu.cores, cpu.excluded);
                py::gil_scoped_acquire acquire;

                // Application of Stream context for this step: declaration of publisher/subscriber.
                // The pub/sub default does not preserve history before executing the primitive subject - Zenoh.
                // Can not delete folder: %s: No such folder
                if (!stream_context.is_null() && !stream_context.empty()) {
                    {
                        py::module_ worker_stream = py::module_::import("r2r_worker_stream");

                        // Output is separated from input: port name is only unique in the direction, by array
                        // On both sides are "0", "1"... a synthetic dictionary will cover each other.
                        auto to_py_dict = [](const nlohmann::json& node) {
                            py::dict d;
                            if (node.is_object()) {
                                for (auto& [key, value] : node.items()) {
                                    d[py::str(key)] = py::str(value.get<std::string>());
                                }
                            }
                            return d;
                        };

                        py::dict output_topics = to_py_dict(
                            stream_context.value("output_topics", nlohmann::json::object()));
                        py::dict input_topics = to_py_dict(
                            stream_context.value("input_topics", nlohmann::json::object()));

                        // The transfer mode ( "shm"/ "zenoh") is composed of two separate tables, identical to the topic table.
                        // The default is all going to Zenoh.
                        py::dict output_transports = to_py_dict(
                            stream_context.value("output_transports", nlohmann::json::object()));
                        py::dict input_transports = to_py_dict(
                            stream_context.value("input_transports", nlohmann::json::object()));
                        py::dict output_ready_ids = py::module_::import("json").attr("loads")(
                            stream_context.value("output_ready_ids", nlohmann::json::object()).dump());
                        py::dict input_ready_ids = to_py_dict(
                            stream_context.value("input_ready_ids", nlohmann::json::object()));

                        py::object ok = worker_stream.attr("apply_stream_context")(
                            stream_context.value("session_id", ""),
                            stream_context.value("step_id", ""),
                            output_topics, input_topics,
                            output_transports, input_transports,
                            output_ready_ids, input_ready_ids,
                            stream_context.value("defer_endpoints", false));

                        if (!ok.cast<bool>()) {
                            throw std::runtime_error("Stream context declaration failed (session=" +
                                stream_context.value("session_id", "unknown") + ", step=" +
                                stream_context.value("step_id", "unknown") + ")");
                        } else {
                            // The number of streams that actually walk SHM. Here's ** the stated intent.**
                            // Zenoh will be returned if you run a connection failure. The actual value is checked for transport_of().
                            size_t shm_n = 0;
                            for (auto& item : output_transports) {
                                if (item.second.cast<std::string>() == "shm") shm_n++;
                            }
                            for (auto& item : input_transports) {
                                if (item.second.cast<std::string>() == "shm") shm_n++;
                            }
                            spdlog::debug(
                                "[Worker {}] Stream 上下文就绪: session={}, step={}, {} out / {} in, {} 声明走 SHM",
                                worker_id,
                                stream_context.value("session_id", "unknown"),
                                stream_context.value("step_id", "unknown"),
                                output_topics.size(), input_topics.size(), shm_n);
                        }
                    }
                }

                // Get or create examples of primitives from the instance pool
                py::module_ instance_pool_mod = py::module_::import("primitive_instance_pool");
                py::object get_pool = instance_pool_mod.attr("get_global_instance_pool");
                py::object pool = get_pool();

                // Extract init_config (if it exists)
                py::object init_config = py::none();
                if (req_json.contains("init_config") && !req_json["init_config"].is_null()) {
                    std::string config_str = req_json["init_config"].dump();
                    init_config = py::module_::import("json").attr("loads")(config_str);
                }

                // Fetching or Creating Examples (Autoprocessing Init)
                py::object primitive_instance = pool.attr("get_or_create")(
                    primitive_id,
                    init_config
                );
                default_cpu_affinity.apply(cpu.cores, cpu.excluded);

                // Note: PrimitiveInstance packaging, not the example of the primitive itself.
                // execute Call automatically updates statistical information by packaging

                // Injecting a signal component into the primitive instance
                try {
                    // Import signal_water
                    py::module_ signal_module = py::module_::import("signal_waiter");
                    py::object get_waiter = signal_module.attr("get_signal_waiter");
                    py::object waiter = get_waiter();

                    // Get an example of the primitive (from packaging)
                    py::object actual_primitive = primitive_instance.attr("primitive");

                    // Injection of _signal_waiter
                    actual_primitive.attr("_signal_waiter") = waiter;

                    // Injecting _session_id and _step_id (if they exist)
                    if (req_json.contains("session_id")) {
                        actual_primitive.attr("_session_id") = req_json["session_id"].get<std::string>();
                        spdlog::debug("[Worker {}] Injected _session_id: {}", worker_id, req_json["session_id"].get<std::string>());
                    }
                    if (req_json.contains("step_id")) {
                        actual_primitive.attr("_step_id") = req_json["step_id"].get<std::string>();
                        spdlog::debug("[Worker {}] Injected _step_id: {}", worker_id, req_json["step_id"].get<std::string>());
                    }

                    // Do not set here _signal_router as None!
                    // The execute_wrapper() side of Python will call _subject_signal_router() to start it correctly
                    // If it is forced to be None here, it will overwhelm the initialization of Python side

                    spdlog::debug("[Worker {}] Injected signal components into primitive", worker_id);
                } catch (const std::exception& e) {
                    spdlog::warn("[Worker {}] Failed to inject signal components: {}", worker_id, e.what());
                }

                // Call execute method (through the Example Pool Packer)
                py::object params_dict = py::module_::import("json").attr("loads")(params_json);
                py::object result_obj;

                // PrimitiveInstance.execute() will automatically update statistical information and call the original execute
                const auto execution_start = std::chrono::steady_clock::now();
                result_obj = primitive_instance.attr("execute")(params_dict);
                result_json["execution_ms"] = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - execution_start).count();

                // Parsing Return Value (dict)
                if (result_obj.contains("success")) {
                    result_json["success"] = result_obj["success"].cast<bool>();
                }
                if (result_obj.contains("message")) {
                    result_json["message"] = result_obj["message"].cast<std::string>();
                }
                if (result_obj.contains("checkpoint") && !result_obj["checkpoint"].is_none()) {
                    auto raw=py::module_::import("json").attr("dumps")(result_obj["checkpoint"]).cast<std::string>();
                    result_json["checkpoint"]=nlohmann::json::parse(raw);
                }
                if (result_obj.contains("data") && !result_obj["data"].is_none()) {
                    // Serialized Python dict - > JSON String - > nlohmann::json
                    std::string data_str = py::module_::import("json").attr("dumps")(result_obj["data"]).cast<std::string>();
                    result_json["data"] = nlohmann::json::parse(data_str);
                }

                // Direct release mode: Worker has released data through Zenoh without the need to collect returns
                // Remove collection logic of sstream_outputs

            } catch (const py::error_already_set& e) {
                result_json["success"] = false;
                result_json["message"] = std::string("Python Exception: ") + e.what();
                result_json["exit_code"] = -1;
                spdlog::error("[Worker {}] Python exception: {}", worker_id, e.what());
            } catch (const std::exception& e) {
                result_json["success"] = false;
                result_json["message"] = std::string("C++ Exception: ") + e.what();
                result_json["exit_code"] = -2;
                spdlog::error("[Worker {}] C++ exception: {}", worker_id, e.what());
            }

            // Release the flow of this step and align the life cycle of the flow with the steps.
            //
            // Worker is reused: multiple steps will be carried by the same process and passed by port name
            // Address (the array is constant to "0"). If not released here, the next step
            // Port "0" will hit the entry left over from this step and will be used as a direct e. g. skipping the declaration --
            // So the new step follows the old topic, and the data is written into a stream that no one can read anymore, one on the other.
            // I don't get it. Every E2E in history runs on only one task, so it's never been exposed.
            //
            // before sending the result: this is when the primitive subject is finished and no more reading and writing streams.
            // The session itself is retained (release_streams does not move session_), and the subsequent steps are repeated.
            // No need for GIL - bridge without touching Python.
            worker_zenoh_bridge().release_streams();

            // 5.5 Sends results (blob for JSON head + output)
            //
            // Take back the blob must be here and emptied whether it succeeds or fails: the blob store is
            // In the case of individual cases within the Worker process, the residuals will be returned as their own output in the next step.
            WorkerPipeMessage res_msg;
            res_msg.header = result_json;
            res_msg.blobs = worker_blob_store().take_return_blobs();
            worker_blob_store().clear_input_blobs();

            if (!res_msg.blobs.empty()) {
                spdlog::debug("[Worker {}] 随结果返回 {} 个 blob", worker_id, res_msg.blobs.size());
            }

            if (!affinity_scope.restore()) {
                spdlog::error("[Worker {}] Cannot restore CPU affinity; retiring Worker", worker_id);
                close(pipe_in_fd); close(pipe_out_fd);
                _exit(2);
            }
            std::string write_err;
            if (!write_pipe_message(pipe_out_fd, res_msg, &write_err)) {
                spdlog::error("[Worker {}] 写结果帧失败: {}", worker_id, write_err);
                break;
            }

            spdlog::debug("[Worker {}] Task completed", worker_id);
        }

        spdlog::info("[Worker {}] Exiting main loop", worker_id);

        // Clear all primitive examples in the case pool
        try {
            py::gil_scoped_acquire acquire;
            py::module_ instance_pool_mod = py::module_::import("primitive_instance_pool");
            py::object cleanup_fn = instance_pool_mod.attr("cleanup_global_instance_pool");
            cleanup_fn();
            spdlog::info("[Worker {}] Cleaned up primitive instance pool", worker_id);
        } catch (const std::exception& e) {
            // When Ctrl+C stops, SIGINT is sent to the entire process group (with worker subprocesses) on the side of Python
            // Interrupt the ongoing cleanup and throw out the KeyboardInterrupt -- this is a normal shut-off path, not a mistake.
            // Just bring it down to info, and the rest of the real cleanup failed still to report error.
            std::string msg = e.what();
            if (msg.find("KeyboardInterrupt") != std::string::npos)
                spdlog::info("[Worker {}] 关停中断（正常）", worker_id);
            else
                spdlog::error("[Worker {}] Failed to cleanup instance pool: {}", worker_id, msg);
        }

    } catch (const std::exception& e) {
        spdlog::error("[Worker {}] Fatal error: {}", worker_id, e.what());
        exit_code = 2;
    }

    // Close the Zenoh session and give the Zenoh the opportunity to notify the network of the offline.
    // Here's the C++ bridge and not the Python cleanup():
    // One is that there is no need to get a GIL (here GIL has been released and Python is not necessarily healthy under an abnormal path).
    // Two is that the _exit(0) below skips all the dialysis functions and waits for the TCP timeout without turning on the initiative.
    worker_zenoh_bridge().close();

    close(pipe_in_fd);
    close(pipe_out_fd);
    _exit(exit_code);
}

}  // namespace r2r::core
