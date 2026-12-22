// Deterministic subprocess exercising the actual pool/pipe/cancellation protocol.
#include "r2r/core/worker_pipe_codec.hpp"
#include "r2r/core/worker_cancel.hpp"
#include <chrono>
#include <thread>
#include <string>
#include <unistd.h>
using namespace r2r::core;
int main(int argc, char** argv) {
    int in = -1, out = -1, slot = -1, count = 0;
    std::string shm;
    for (int i = 1; i + 1 < argc; ++i) {
        std::string key = argv[i], value = argv[++i];
        if (key == "--in-fd") in = std::stoi(value);
        else if (key == "--out-fd") out = std::stoi(value);
        else if (key == "--cancel-slot") slot = std::stoi(value);
        else if (key == "--cancel-count") count = std::stoi(value);
        else if (key == "--cancel-shm") shm = value;
    }
    if (in < 0 || out < 0) return 2;
    bool attached = attach_worker_cancel_slot(shm, slot, count);
    WorkerPipeMessage request;
    std::string error;
    while (read_pipe_message(in, request, &error)) {
        auto params = nlohmann::json::parse(request.header.value("params_json", std::string("{}")));
        auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(params.value("delay_ms", 0));
        bool cancelled = false;
        while (std::chrono::steady_clock::now() < until) {
            if (params.value("cancellable", false) && worker_is_cancelled()) { cancelled = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        WorkerPipeMessage response;
        response.header = {{"success", !params.value("fail", false)}, {"data", {
            {"pid", ::getpid()}, {"cpu_cores", request.header.value("cpu_cores", nlohmann::json::array())},
            {"cpu_exclude", request.header.value("cpu_exclude", nlohmann::json::array())}, {"attached", attached}, {"cancelled", cancelled}, {"cancel_count", count}}}};
        if (!write_pipe_message(out, response, &error)) break;
    }
}
