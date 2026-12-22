// PoC Lev B — Minimum cp 311 pybind signal extension
//
// This is a direct preview of Cost Center 2: Minimise the signal bridge (only emit/wait).
// Python extension of cp311 and** chain of ShmSignalQueue.o + libpython3.11, no chain
// libr2r_core** (libr2r_core chain dead 3.8, drag in ABI conflict).
//
// Proofs that: an independent exec 3.11 process capable of imitating an extension of the signal compiled by cp311,
// And through it, share memory interpenetration numbers with the 3.8 side -- that is, the zenoh signal bridge "can break out of the libr2r_core,
// It is based on the key premise of the complete program ABI's independent compilation.
//
// worker_zenoh_module.cpp: It's got a zenoh session, a complete set of / blob / time, a connection.
// libzenohc with more units; PoC only needs a signal, cutting to a minimum, to clean up the "departure from libr2r_core".

#include "r2r/core/shm_signal_queue.hpp"

#include <pybind11/pybind11.h>
#include <string>

namespace py = pybind11;
using r2r::core::ShmSignalQueue;

// Launch: Opens (if necessary) session sessions and writes a signal. Returns succeed.
static bool poc_emit(const std::string& session_id,
                     const std::string& signal_name,
                     const std::string& payload) {
    ShmSignalQueue* q = ShmSignalQueue::open(session_id, ShmSignalQueue::DEFAULT_CAPACITY, true);
    if (!q) return false;
    bool ok = q->emit(signal_name, payload.data(), payload.size());
    q->close(/*unlink=*/false);
    return ok;
}

// Wait: Only open an already existing segment until the signal or time is over. Received a return payload string, or returned to None.
static py::object poc_wait(const std::string& session_id,
                           const std::string& signal_name,
                           int timeout_ms) {
    ShmSignalQueue* q = ShmSignalQueue::open(session_id, ShmSignalQueue::DEFAULT_CAPACITY, false);
    if (!q) return py::none();
    std::string data;
    bool ok;
    {
        py::gil_scoped_release release;  // Release GIL while blocking and waiting, close to real Worker behavior
        ok = q->wait(signal_name, timeout_ms, &data);
    }
    q->close(false);
    if (!ok) return py::none();
    return py::cast(data);
}

PYBIND11_MODULE(poc_signal_ext, m) {
    m.doc() = "PoC: 最小跨 ABI 信号扩展（只链 ShmSignalQueue，不链 libr2r_core）";
    m.def("emit", &poc_emit,
          py::arg("session_id"), py::arg("signal_name"), py::arg("payload"),
          "向共享内存信号队列发射一个信号");
    m.def("wait", &poc_wait,
          py::arg("session_id"), py::arg("signal_name"), py::arg("timeout_ms"),
          "从共享内存信号队列等待一个信号，收到返回 payload 字符串否则 None");
}
