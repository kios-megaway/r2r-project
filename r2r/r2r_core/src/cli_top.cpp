#include "cli_top.hpp"
#include <algorithm>
#include <chrono>
#include <csignal>
#include <iomanip>
#include <iostream>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace {
volatile std::sig_atomic_t stopped = 0;
void stop_top(int) { stopped = 1; }
struct Terminal {
    termios saved{};
    bool raw = false;
    decltype(&stop_top) previous;
    Terminal() : previous(std::signal(SIGINT, stop_top)) {
        stopped = 0;
        if (tcgetattr(STDIN_FILENO, &saved) == 0) {
            auto mode = saved; mode.c_lflag &= ~(ICANON | ECHO); mode.c_cc[VMIN] = 0; mode.c_cc[VTIME] = 0;
            raw = tcsetattr(STDIN_FILENO, TCSANOW, &mode) == 0;
        }
        std::cout << "\033[?1049h\033[?25l";
    }
    ~Terminal() {
        if (raw) tcsetattr(STDIN_FILENO, TCSANOW, &saved);
        std::signal(SIGINT, previous);
        std::cout << "\033[?25h\033[?1049l" << std::flush;
    }
};
std::string text(std::string value, size_t width) {
    for (auto& c : value) if (static_cast<unsigned char>(c) < 32 || static_cast<unsigned char>(c) == 127) c = '?';
    if (value.size() > width) value = value.substr(0, width > 1 ? width - 1 : 0) + "~";
    return value;
}
std::string metric(const nlohmann::json& row, const char* key, double divisor = 1) {
    if (!row.is_object() || !row.contains(key) || !row[key].is_number()) return "-";
    std::ostringstream out; out << std::fixed << std::setprecision(1) << row[key].get<double>() / divisor; return out.str();
}
}
int r2r::cli::run_top(r2r::core::IDaemonClient& client, std::istream& args, bool json_mode) {
    using Json = nlohmann::json;
    r2r::core::DaemonCommand request; request.command = "resource_snapshot"; request.params = Json::object();
    bool once = json_mode || !isatty(STDOUT_FILENO) || !isatty(STDIN_FILENO), steps = false, gpu = false;
    size_t offset = 0;
    bool next_page = false;
    int interval = 1000; std::string sort = "cpu_percent";
    for (std::string arg; args >> arg;) {
        if (arg == "--once") once = true;
        else if (arg == "--steps") steps = true;
        else if (arg == "--gpu") gpu = true;
        else if (arg == "--session" || arg == "--step" || arg == "--node") {
            std::string value; if (!(args >> std::quoted(value)) || value.empty()) { std::cerr << "Missing filter value\n"; return 2; }
            request.params[arg == "--session" ? "session_id" : arg == "--step" ? "step_id" : "node_uid"] = value;
        } else if (arg == "--offset" || arg == "--limit") {
            std::string value; if (!(args >> value)) return 2;
            try { size_t used; const auto number = std::stoll(value, &used);
                if (used != value.size() || number < 0 || number > (arg == "--limit" ? 1000 : 1000000) || (arg == "--limit" && number == 0)) throw std::invalid_argument("page");
                request.params[arg == "--offset" ? "offset" : "limit"] = number;
            } catch (...) { std::cerr << "Invalid step page offset/limit\n"; return 2; }
        } else if (arg == "--interval") {
            std::string value; if (!(args >> value)) return 2;
            try { size_t used; interval = std::stoi(value, &used); if (used != value.size() || interval < 1000 || interval > 60000) throw std::invalid_argument("interval"); }
            catch (...) { std::cerr << "--interval must be 1000..60000 ms\n"; return 2; }
        } else if (arg == "--sort") {
            std::string value; args >> value;
            if (value == "cpu") sort = "cpu_percent"; else if (value == "memory") sort = "rss_bytes";
            else { std::cerr << "--sort cpu|memory\n"; return 2; }
        } else { std::cerr << "top [--once] [--steps] [--gpu] [--session ID] [--step ID] [--node UID] [--interval MS] [--sort cpu|memory] [--offset N] [--limit N]\n"; return 2; }
    }
    std::unique_ptr<Terminal> terminal; if (!once) terminal = std::make_unique<Terminal>();
    do {
        const auto response = client.send_command(request);
        if (json_mode) { std::cout << response.serialize() << '\n'; return response.success ? 0 : 1; }
        if (!once) std::cout << "\033[H\033[2J";
        if (!response.success) { std::cerr << text(response.message, 180) << '\n'; if (once) return 1; }
        else {
            const auto& data = response.data;
            const auto& node = data.at("node");
            std::cout << "R2R TOP  " << text(data.value("node_uid", ""), 40) << "  sample #" << data["sequence"]
                << "  age " << data["age_ms"] << " ms  collect " << data["collection_us"] << " us\n";
            std::cout << "CPU " << metric(node, "cpu_percent") << "%  RAM available " << metric(node, "memory_available_bytes", 1048576)
                << "/" << metric(node, "memory_total_bytes", 1048576) << " MiB\n";
            std::cout << "q quit | c CPU | m memory | s workers/steps | g GPU | j/k scroll | n/p page   process scope; - unavailable\n";
            next_page = data.value("steps_truncated", false);
            if (steps) std::cout << "Steps " << data.value("steps_offset", 0) << "–"
                << data.value("steps_offset", 0) + data.at("steps").size() << " of " << data.value("steps_total", 0) << '\n';
            if (gpu) {
                std::cout << "GPU: " << text(data.value("gpu_status", "unavailable"), 32);
                for (const auto& device : data.at("gpus"))
                    std::cout << "  #" << device["index"] << " " << metric(device, "gpu_percent") << "% / "
                        << metric(device, "memory_used_bytes", 1048576) << " MiB";
                std::cout << '\n';
            }
            auto rows = data.at(steps ? "steps" : "workers").get<std::vector<Json>>();
            auto score = [&](const Json& row) { const auto resources = row.value("resources", Json()); return resources.is_object() && resources.contains(sort) && resources[sort].is_number() ? resources[sort].get<double>() : -1.0; };
            std::stable_sort(rows.begin(), rows.end(), [&](const Json& a, const Json& b) { return score(a) > score(b); });
            std::cout << std::left << std::setw(9) << (steps ? "STATE" : "PID") << std::setw(8) << "CPU%" << std::setw(11) << "RSS MiB"
                << std::setw(8) << "THR" << std::setw(11) << (gpu ? "GPU%" : "READ KiB/s")
                << std::setw(11) << (gpu ? "VRAM MiB" : "WRITE KiB/s") << "SESSION / STEP\n";
            winsize size{}; ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
            size_t limit = once ? rows.size() : (size.ws_row > 6 ? size.ws_row - 6 : 15);
            offset = std::min(offset, rows.empty() ? size_t(0) : rows.size() - 1);
            for (size_t i = offset; i < std::min(offset + limit, rows.size()); ++i) {
                const auto& row = rows[i]; const auto resources = row.value("resources", Json());
                const auto identity = row.value("session_id", "") + "/" + row.value("step_id", "");
                std::cout << std::setw(9) << text(steps ? row.value("state", "") : std::to_string(row.at("pid").get<int>()), 8)
                    << std::setw(8) << metric(resources, "cpu_percent") << std::setw(11) << metric(resources, "rss_bytes", 1048576)
                    << std::setw(8) << metric(resources, "threads") << std::setw(11) << metric(resources, gpu ? "gpu_percent" : "read_bytes_per_second", gpu ? 1 : 1024)
                    << std::setw(11) << metric(resources, gpu ? "gpu_memory_bytes" : "write_bytes_per_second", gpu ? 1048576 : 1024)
                    << text(identity == "/" ? "idle" : identity, size.ws_col > 60 ? size.ws_col - 60 : 30) << '\n';
            }
            std::cout << std::flush;
        }
        if (once) break;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(interval);
        while (!stopped && std::chrono::steady_clock::now() < deadline) {
            pollfd input{STDIN_FILENO, POLLIN, 0};
            if (poll(&input, 1, 100) > 0 && input.revents & POLLIN) {
                char key; if (read(STDIN_FILENO, &key, 1) == 1) {
                    if (key == 'q' || key == 'Q') stopped = 1;
                    if (key == 'c') sort = "cpu_percent";
                    if (key == 'm') sort = "rss_bytes";
                    if (key == 's') { steps = !steps; offset = 0; }
                    if (key == 'g') gpu = !gpu;
                    if (key == 'n' && steps && next_page) { request.params["offset"] = request.params.value("offset", 0) + request.params.value("limit", 256); offset = 0; }
                    if (key == 'p' && steps) { request.params["offset"] = std::max(0, request.params.value("offset", 0) - request.params.value("limit", 256)); offset = 0; }
                    if (key == 'j') ++offset;
                    if (key == 'k' && offset) --offset;
                }
            }
        }
    } while (!stopped);
    return 0;
}
