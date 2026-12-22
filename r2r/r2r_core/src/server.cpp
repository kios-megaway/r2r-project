/**
 * @file main.cpp
 * @brief R2R Protocol Node Main Program Entry (v1.2: Enhanced Task Injection Interface)
 */

#include "r2r/core/r2r_context.hpp"
#include "r2r/transport/transport_manager.hpp"
#include "r2r/collab/collaboration_manager.hpp"
#include "r2r/collab/task_scheduler.hpp"
#include "r2r/core/config_loader.hpp"
#include "r2r/collab/task_registry.hpp"
#include "r2r/hardware/resource_monitor.hpp"
#include "r2r/core/plugin_loader.hpp"
#include "r2r/collab/policies/stsa_policy.hpp"
#include "r2r/core/time_manager.hpp"
#include "r2r/transport/websocket_transport.hpp"

#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/base_sink.h>
#include <yaml-cpp/yaml.h>
#include <nlohmann/json.hpp>

#include <iostream>
#include <csignal>
#include <thread>
#include <atomic>
#include <cmath>
#include <sstream>
#include <vector>
#include <filesystem>
#include <cstring>
#include <unistd.h>
#include <cstdlib>
#include <limits.h>

#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>

#include <readline/readline.h>
#include <readline/history.h>

#include <pybind11/embed.h>

namespace py = pybind11;
namespace fs = std::filesystem;
using json = nlohmann::json;

using namespace r2r;
using namespace r2r::core;
using namespace r2r::transport;
using namespace r2r::collab;

// =============================================================================
// Global Variables
// =============================================================================
std::atomic<bool> g_running{true};

static std::shared_ptr<TaskScheduler> g_scheduler_ptr;
static std::shared_ptr<TaskRegistry> g_registry_ptr;
static std::shared_ptr<TransportManager> g_transport_ptr;
static std::shared_ptr<WebsocketTransport> g_ws_ptr;

// =============================================================================
// [core component] Structured log Sink
// =============================================================================
template<typename Mutex>
class StructuredWebsocketSink : public spdlog::sinks::base_sink<Mutex> {
public:
    void set_transport(std::shared_ptr<WebsocketTransport> ws) { ws_ = ws; }
protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        if (!ws_) return;
        spdlog::memory_buf_t payload;
        payload.append(msg.payload.begin(), msg.payload.end());
        std::string raw_msg(payload.data(), payload.size());
        json j;
        j["type"] = "log";
        j["level"] = spdlog::level::to_string_view(msg.level).data();
        j["ts"] = std::chrono::duration_cast<std::chrono::milliseconds>(msg.time.time_since_epoch()).count();
        j["msg"] = raw_msg;
        ws_->broadcast(j.dump());
    }
    void flush_() override {}
private:
    std::shared_ptr<WebsocketTransport> ws_;
};

// =============================================================================
// [ auxiliary function ] Access System State JSON
// =============================================================================
json get_system_state_json(std::shared_ptr<R2RContext> context) {
    auto res = context->get_resource_status();
    auto node_opt = context->graph().get_node(context->manifest().uuid);
    Vector3 pos = node_opt ? node_opt->pose.position : Vector3::Zero();
    auto peers = g_transport_ptr ? g_transport_ptr->get_peers() : std::vector<PeerInfo>{};

    json j;
    j["type"] = "state";
    j["uuid"] = context->manifest().uuid;
    j["ts"] = context->time().get_time_us();
    j["hardware"] = { {"cpu", res.cpu_usage}, {"battery", res.battery_soc}, {"battery_known", res.battery_soc_known()}, {"mem", res.ram_usage} };
    j["pose"] = { {"x", pos.x()}, {"y", pos.y()}, {"z", pos.z()} };
    j["network"] = { {"peers_count", peers.size()}, {"ntp_offset", context->time().get_offset_us()}, {"synced", context->time().is_ntp_synced()} };
    return j;
}

// =============================================================================
// [Assisting Functions] Signals and Networks
// =============================================================================
void signal_handler(int signum) {
    if (signum == SIGINT) {
        spdlog::warn("Caught SIGINT. Cancelling tasks...");
        if (g_scheduler_ptr) g_scheduler_ptr->cancel_all();
    }
}

std::string get_ip_by_interface(const std::string& interface_name) {
    struct ifaddrs *ifaddr, *ifa;
    std::string ip = "";
    if (getifaddrs(&ifaddr) == -1) { spdlog::error("[Main] getifaddrs failed"); return ""; }
    for (ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr) continue;
        if (ifa->ifa_addr->sa_family == AF_INET && std::string(ifa->ifa_name) == interface_name) {
            char host[NI_MAXHOST];
            if (getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in), host, NI_MAXHOST, nullptr, 0, NI_NUMERICHOST) == 0) { ip = host; break; }
        }
    }
    freeifaddrs(ifaddr);
    return ip;
}

std::string get_best_local_ip() {
    struct ifaddrs *ifaddr, *ifa; std::string best_ip = "127.0.0.1"; int best_score = 0;
    if (getifaddrs(&ifaddr) == -1) return best_ip;
    for (ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET) continue;
        char host[NI_MAXHOST];
        if (getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in), host, NI_MAXHOST, nullptr, 0, NI_NUMERICHOST) != 0) continue;
        std::string ip(host); std::string name(ifa->ifa_name);
        if (ip == "127.0.0.1") continue;
        int score = 1;
        if (name.find("eth") == 0 || name.find("en") == 0) score += 10;
        else if (name.find("wlan") == 0 || name.find("wl") == 0) score += 5;
        if (name.find("docker") != std::string::npos) score -= 2;
        if (score > best_score) { best_score = score; best_ip = ip; }
    }
    freeifaddrs(ifaddr);
    return best_ip;
}

// =============================================================================
// [ thread function ] hardware monitoring ( data updates )
// =============================================================================
void real_hardware_monitor(std::shared_ptr<R2RContext> context) {
    r2r::hardware::ResourceMonitor monitor;
    spdlog::info("[Hardware] System: {} ({})", monitor.get_os_version(), monitor.get_cpu_arch());
    auto start_time = std::chrono::steady_clock::now();
    double radius = 5.0;
    while (g_running) {
        auto res = monitor.get_status();
        context->update_resource_status(res);
        auto now = std::chrono::steady_clock::now();
        double t = std::chrono::duration<double>(now - start_time).count();
        SceneNode my_node;
        my_node.uuid = context->manifest().uuid;
        my_node.vector_clock[my_node.uuid] = (uint64_t)t;
        my_node.pose.position = Vector3(radius * std::cos(t * 0.2), radius * std::sin(t * 0.2), 0.0);
        context->graph().update_local(my_node);
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

// =============================================================================
// [core logic] General Command Executor (CLI & WebSocket)
// =============================================================================
/**
 * @brief executes JSON format commands to support parameter injections
 */
json execute_command_json(const json& req, std::shared_ptr<R2RContext> context) {
    // 1. Analysis of basic commands
    std::string cmd;
    std::string args_str;

    if (req.contains("cmd")) cmd = req.value("cmd", "");
    if (req.contains("args")) args_str = req.value("args", "");

    // Default Return Structure
    json res;
    res["type"] = "cmd_result";
    res["cmd"] = cmd;
    res["status"] = "ok";

    if (cmd.empty()) {
        res["status"] = "error";
        res["msg"] = "empty command";
        return res;
    }

    // --- State ---
    if (cmd == "state") {
        return get_system_state_json(context);
    }
    // --- Status ---
    else if (cmd == "status") {
        auto r = context->get_resource_status();
        res["data"] = { {"cpu", r.cpu_usage}, {"bat", r.battery_soc}, {"battery_known", r.battery_soc_known()}, {"uuid", context->manifest().uuid} };
    }
    // --- List ---
    else if (cmd == "list") {
        std::string sub = args_str;
        if (sub == "peers") {
            auto peers = g_transport_ptr->get_peers();
            json j_peers = json::array();
            for(auto& p : peers) { j_peers.push_back({ {"uuid", p.uuid}, {"ip", p.ip}, {"rtt", p.link.rtt_ms} }); }
            res["peers"] = j_peers;
        } else if (sub == "tasks") {
            res["tasks"] = g_registry_ptr->list_tasks();
        } else {
            res["msg"] = "Usage: list [peers|tasks]";
        }
    }
    // --- Task (Named Execution) ---
    else if (cmd == "task") {
        std::string name = args_str;
        json runtime_params = req.value("params", json::object()); // [New] Read Params

        if (!name.empty()) {
             spdlog::info("[Command] Injecting task: {}", name);
             // Step execution
             std::thread([name, runtime_params]() {
                 if(g_scheduler_ptr) g_scheduler_ptr->execute_task(name, runtime_params);
             }).detach();
             res["msg"] = "Task injection started: " + name;
        } else {
            res["status"] = "error";
            res["msg"] = "Missing task name";
        }
    }
    // --- Inject (Dynamic Ad-hoc Plan) --- [New Command]
    else if (cmd == "inject") {
        if (req.contains("plan") && req["plan"].is_object()) {
            json plan = req["plan"];
            json runtime_params = req.value("params", json::object());

            spdlog::info("[Command] Received dynamic ad-hoc plan.");
            std::thread([plan, runtime_params]() {
                if (g_scheduler_ptr) g_scheduler_ptr->execute_dynamic_task(plan, runtime_params);
            }).detach();
            res["msg"] = "Dynamic plan injection started.";
        } else {
            res["status"] = "error";
            res["msg"] = "Missing 'plan' JSON object.";
        }
    }
    // --- Trigger ---
    else if (cmd == "trigger") {
        std::stringstream ss(args_str);
        std::string sig; int delay = 500;
        ss >> sig; if(!ss.eof()) ss >> delay;
        if(!sig.empty()) {
            int64_t target = context->time().get_time_us() + (int64_t)delay * 1000;
            std::string payload = sig + "@" + std::to_string(target);
            g_transport_ptr->broadcast_signal(payload, true);
            res["trigger_signal"] = sig;
            res["target_us"] = target;
            spdlog::info("[Command] Triggered signal {} at {} us", sig, target);
        } else {
            res["status"] = "error";
            res["msg"] = "Missing signal name";
        }
    }
    // --- NTP Sync ---
    else if (cmd == "ntp_sync") {
        std::string server = args_str;
        if (server.empty()) server = "pool.ntp.org";
        auto sync_res = context->time().sync_ntp(server);
        if (sync_res) { res["msg"] = "NTP Sync Success"; res["offset_ms"] = *sync_res; }
        else { res["status"] = "error"; res["msg"] = "NTP Sync Failed"; }
    }
    else {
        res["status"] = "unknown";
        res["msg"] = "Unknown command: " + cmd;
    }
    return res;
}

// =============================================================================
// [Line function] CLI interactive cycle
// =============================================================================
char* r2r_generator(const char* text, int state) { return nullptr; }
char** r2r_completion(const char* text, int start, int end) { return nullptr; }

void cli_loop(std::shared_ptr<R2RContext> context) {
    rl_attempted_completion_function = r2r_completion;

    while (g_running) {
        char* input_raw = readline("\n[R2R Shell] > ");
        if (!input_raw) { g_running = false; break; }

        std::string line(input_raw);
        if (!line.empty()) {
            add_history(input_raw);
            if (line == "quit" || line == "exit") {
                spdlog::info("Exiting via command...");
                g_running = false;
                break;
            }

            // Construct a simulated JSON request object, fit for execute_command_json
            std::stringstream ss(line);
            std::string cmd, args;
            ss >> cmd;
            std::getline(ss, args);
            // remove leading space
            if(!args.empty() && args[0] == ' ') args = args.substr(1);

            json req;
            req["cmd"] = cmd;
            req["args"] = args;

            json j = execute_command_json(req, context);

            if (j["status"] == "unknown") {
                std::cout << "Available commands: state, task, inject, trigger, list, status, ntp_sync, quit" << std::endl;
            } else {
                std::cout << j.dump(2) << std::endl;
            }
        }
        free(input_raw);
    }
}

// =============================================================================
// Main Functions
// =============================================================================
int main(int argc, char** argv) {
    auto console = spdlog::stdout_color_mt("console");
    spdlog::set_default_logger(console);

    std::string config_path = (argc > 1) ? argv[1] : "../config/r2r_config.yaml";
    RuntimeConfig cfg;
    try {
        cfg = RuntimeConfig::load(config_path);
        if (cfg.node.log_level == "debug") spdlog::set_level(spdlog::level::debug);
        else if (cfg.node.log_level == "trace") spdlog::set_level(spdlog::level::trace);
    } catch (const std::exception& e) { spdlog::critical("Failed to load config: {}", e.what()); return -1; }

    spdlog::info(">>> Starting R2R Protocol Node v8.12 (WebSocket Edition) <<<");

    if (cfg.network.interface_ip == "0.0.0.0" || cfg.network.interface_ip == "auto" || cfg.network.interface_ip.empty()) {
        std::string detected_ip;
        if (!cfg.network.interface_name.empty()) {
            detected_ip = get_ip_by_interface(cfg.network.interface_name);
            if (detected_ip.empty()) detected_ip = get_best_local_ip();
        } else { detected_ip = get_best_local_ip(); }
        cfg.network.interface_ip = detected_ip;
        spdlog::info("[Main] Auto-detected IP: {}", detected_ip);
    }

    int ws_port = cfg.network.vis.port;
    if (ws_port <= 0) ws_port = 9090;
    spdlog::info("[Main] WebSocket Service listening on port: {}", ws_port);

    g_ws_ptr = std::make_shared<WebsocketTransport>(ws_port);
    auto ws_sink = std::make_shared<StructuredWebsocketSink<std::mutex>>();
    ws_sink->set_transport(g_ws_ptr);
    spdlog::default_logger()->sinks().push_back(ws_sink);

    if (!cfg.extensions.python_home.empty()) {
        std::string home_str = cfg.extensions.python_home;
        std::wstring home_wstr(home_str.length(), L' ');
        std::mbstowcs(&home_wstr[0], home_str.c_str(), home_str.length());
        Py_SetPythonHome(const_cast<wchar_t*>(home_wstr.data()));
    }

    pybind11::scoped_interpreter guard{};
    {
        py::gil_scoped_acquire acquire;
        py::module_ sys = py::module_::import("sys");
        char result[PATH_MAX];
        ssize_t count = readlink("/proc/self/exe", result, PATH_MAX);
        if (count != -1) {
            std::string exe_path(result, count);
            fs::path lib_path = fs::path(exe_path).parent_path().parent_path() / "lib";
            if (fs::exists(lib_path)) sys.attr("path").attr("insert")(0, lib_path.string());
        }
        sys.attr("path").attr("append")("../lib");
    }
    pybind11::gil_scoped_release release;

    std::signal(SIGINT, signal_handler);

    ContextConfig ctx_config;
    ctx_config.manifest_path = cfg.node.manifest_path;
    ctx_config.cluster_secret = cfg.security.cluster_secret;
    ctx_config.token_ttl = cfg.security.token_ttl_seconds;
    ctx_config.ca_cert_path = cfg.security.ca_cert_path;
    ctx_config.node_cert_path = cfg.security.node_cert_path;
    ctx_config.node_key_path = cfg.security.node_key_path;
    ctx_config.python_primitive_dir = cfg.extensions.python_primitive_dir;
    ctx_config.cpp_primitive_dir = cfg.extensions.cpp_primitive_dir;
    ctx_config.explicit_plugins = cfg.extensions.explicit_plugins;

    auto context = std::make_shared<R2RContext>(ctx_config);
    if (!context->init()) return -1;

    g_ws_ptr->set_message_handler([context](websocketpp::connection_hdl hdl, const std::string& msg) {
        json j_in;
        try { j_in = json::parse(msg); } catch (...) { j_in["cmd"] = msg; } // Fallback
        json j_res = execute_command_json(j_in, context);
        g_ws_ptr->send(hdl, j_res.dump());
    });
    g_ws_ptr->start();

    TransportConfig t_config = cfg.network.transport;
    t_config.interface_ip = cfg.network.interface_ip;

    auto transport = std::make_shared<TransportManager>(t_config, cfg.collab.bidding_window_ms, 0, context);
    transport->set_silent_threshold(cfg.collab.silent_score_threshold);
    g_transport_ptr = transport;

    auto stsa = std::make_shared<StsaPolicy>();
    nlohmann::json pol_conf;
    pol_conf["weights"]["latency"] = cfg.collab.weights.alpha;
    pol_conf["weights"]["energy"] = cfg.collab.weights.beta;
    stsa->init(pol_conf);

    auto collab = std::make_shared<CollaborationManager>(*context, stsa);
    collab->set_local_info(cfg.network.interface_ip, 0);
    collab->set_silent_threshold(cfg.collab.silent_score_threshold);

    collab->set_peer_lookup([transport]() {
        auto full = transport->get_peers(); std::vector<r2r::collab::PeerNode> nodes;
        for(const auto& p : full) nodes.push_back({p.uuid, p.ip, p.grpc_port, p.groups, p.ready, p.starting, p.robot_vendor, p.robot_product, p.robot_name}); return nodes;
    });
    collab->set_bid_sender([transport](const std::string& target_uuid, int, const TaskRequest& req) { return transport->request_bid(target_uuid, req); });
    collab->set_link_status_provider([transport](const std::string& uid) -> std::optional<LinkState> {
        auto peers = transport->get_peers(); for (const auto& p : peers) if (p.uuid == uid) return p.link; return std::nullopt;
    });

    auto task_registry = std::make_shared<TaskRegistry>();
    task_registry->load_sources(cfg.tasks.config_paths,true,{},true);
    g_registry_ptr = task_registry;

    auto scheduler = std::make_shared<TaskScheduler>(*context, *collab, transport, task_registry);
    g_scheduler_ptr = scheduler;

    scheduler->set_monitor_callback([](const json& status_json) { if (g_ws_ptr) g_ws_ptr->broadcast(status_json.dump()); });

    TransportManager::PrimHandler ph = [scheduler](const std::string& prim, const std::string& args, const std::string& uid, const std::vector<r2r::Blob>& blobs) -> ExecutionResult {
        ExecutionContext ctx(uid, "rpc_call"); return scheduler->execute_local_blocking(prim, args, ctx, blobs);
    };
    TransportManager::BidHandler bh = [collab](const TaskRequest& req, const std::string& uid) { return collab->handle_bid_request(req, uid); };
    auto mh = [context]() { std::stringstream ss; ss << context->manifest().raw_node; return ss.str(); };

    transport->set_rpc_handlers(ph, bh, mh);
    transport->set_plan_handler([scheduler](const std::string& sid, const std::string& sch, const std::vector<r2r::proto::DistributedTaskUnit>& units, const nlohmann::json& step_map) { return scheduler->handle_dispatch(sid, sch, units, step_map); });
    transport->set_signal_handler([scheduler](const std::string& uuid, bool ok, const std::string& src) { scheduler->handle_signal(uuid, ok, src);
        if(g_ws_ptr) { json j; j["type"] = "event"; j["name"] = "signal"; j["uuid"] = uuid; j["src"] = src; g_ws_ptr->broadcast(j.dump()); }
    });

    transport->start();
    spdlog::info("Node [{}] running on IP: {}", context->manifest().uuid, cfg.network.interface_ip);

    std::thread driver_thread(real_hardware_monitor, context);
    std::thread cli_thread(cli_loop, context);

    while (g_running) std::this_thread::sleep_for(std::chrono::milliseconds(200));

    std::cout << "\nStopping services..." << std::endl;
    if (driver_thread.joinable()) driver_thread.join();
    transport->stop();
    g_ws_ptr->stop();
    if (cli_thread.joinable()) cli_thread.detach();
    rl_deprep_terminal();
    return 0;
}
