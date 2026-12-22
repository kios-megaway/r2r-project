#pragma once

#include "r2r/core/worker_zenoh_bridge.hpp"

namespace r2r::core {

/**
 * Global Zenoh Bridge instance within the Worker process (one Zenoh session per process)
 */
WorkerZenohBridge& worker_zenoh_bridge();

/**
 * Register r2r_worker_zenoh module to the current Python interpreter
 *
 * You must call after Py_Initialize(), if you hold GIL.
 *
 * Note: PYBIND11_EMBEDD_MODULE is deliberately not used here. The macro relies on static initializers.
 * And the static initializer is called pybind11_fail when Py_IsInitialized() is real.
 * Because the r2r_py Extension module is linked to libr2r_core.so, external interpreter import r2r_py
 * When the interpreter is initialized, static registration will result in failure.
 * Effective only in the Worker subprocess.
 */
void register_worker_zenoh_module();

}  // namespace r2r::core
