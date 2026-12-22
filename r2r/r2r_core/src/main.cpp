/**
 * @file main.cpp
 * @brief R2R protocol node master program ( pure CLI version with task injection and status printing of )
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

#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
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

std::atomic<bool> g_running{true};

static std::shared_ptr<TaskScheduler> g_scheduler_ptr;
static std::shared_ptr<TaskRegistry> g_registry_ptr;
static std::shared_ptr<TransportManager> g_transport_ptr;

void signal_handler(int signum) {
    if (signum == SIGINT) {
        spdlog::warn("Caught SIGINT. Cancelling tasks...");
        if (g_scheduler_ptr) {
            g_scheduler_ptr->cancel_all();
        }
    }
}

std::string get_ip_by_interface(const std::string& interface_name) {
    struct ifaddrs *ifaddr, *ifa;
    std::string ip = "";

    if (getifaddrs(&ifaddr) == -1) {
        spdlog::error("[Main] getifaddrs failed");
        return "";
    }

    for (ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr) continue;
        if (ifa->ifa_addr->sa_family == AF_INET && std::string(ifa->ifa_name) == interface_name) {
            char host[NI_MAXHOST];
            int s = getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in),
                                host, NI_MAXHOST, nullptr, 0, NI_NUMERICHOST);
            if (s == 0) {
                ip = host;
                break;
            }
        }
    }
    freeifaddrs(ifaddr);
    return ip;
}

std::string get_best_local_ip() {
    struct ifaddrs *ifaddr, *ifa;
    std::string best_ip = "127.0.0.1";
    int best_score = 0;

    if (getifaddrs(&ifaddr) == -1) return best_ip;

    for (ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr) continue;
        if (ifa->ifa_addr->sa_family == AF_INET) {
            char host[NI_MAXHOST];
            int s = getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in),
                                host, NI_MAXHOST, nullptr, 0, NI_NUMERICHOST);
            if (s != 0) continue;

            std::string ip(host);
            std::string name(ifa->ifa_name);
            if (ip == "127.0.0.1") continue;

            int score = 1;
            if (name.find("eth") == 0 || name.find("en") == 0) score += 10;
            else if (name.find("wlan") == 0 || name.find("wl") == 0) score += 5;
            if (name.find("docker") != std::string::npos) score -= 2;

            if (score > best_score) {
                best_score = score;
                best_ip = ip;
            }
        }
    }
    freeifaddrs(ifaddr);
    return best_ip;
}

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

char* r2r_generator(const char* text, int state) {
    static std::vector<std::string> matches;
    static size_t match_index = 0;

    if (state == 0) {
        matches.clear();
        match_index = 0;
        std::string text_str(text);
        std::string line(rl_line_buffer);
        size_t first_space = line.find(' ');
        bool is_command = (first_space == std::string::npos) || (rl_point <= first_space);
        std::vector<std::string> candidates;

        if (is_command) {
            candidates = {"status", "list", "task", "inject", "signal", "trigger", "help", "quit", "exit", "ntp_sync"};
        } else {
            std::string prefix(rl_line_buffer, first_space);
            std::stringstream ss(prefix);
            std::string cmd; ss >> cmd;
            if (cmd == "task") {
                if (g_registry_ptr) candidates = g_registry_ptr->list_tasks();
            } else if (cmd == "list") {
                candidates = {"peers", "tasks", "nodes", "node"};
            }
        }
        for (const auto& s : candidates) {
            if (s.find(text_str) == 0) matches.push_back(s);
        }
    }
    if (match_index < matches.size()) return strdup(matches[match_index++].c_str());
    return nullptr;
}

char** r2r_completion(const char* text, int start, int end) {
    rl_attempted_completion_over = 1;
    return rl_completion_matches(text, r2r_generator);
}

// [ core ] CLI cycle
void cli_loop(std::shared_ptr<R2RContext> context, const RuntimeConfig& cfg) {
    rl_attempted_completion_function = r2r_completion;
    rl_bind_key('\t', rl_complete);
    rl_catch_signals = 0;

    while (g_running) {
        char* input_raw = readline("\n[R2R Shell] > ");
        if (!input_raw) { g_running = false; break; }

        std::string line(input_raw);
        if (!line.empty()) add_history(input_raw);
        free(input_raw);
        if (!g_running) break;

        std::stringstream ss(line);
        std::string cmd; ss >> cmd;
        if (cmd.empty()) continue;

        if (cmd == "quit" || cmd == "exit") {
            spdlog::info("Exiting via command...");
            g_running = false;
            break;
        }
        else if (cmd == "help" || cmd == "?") {
            std::cout << "-----------------------------------------------------\n"
                      << "  R2R Protocol CLI v8.13 (Enhanced Edition)\n"
                      << "-----------------------------------------------------\n"
                      << "  task <name> [json_params]: Run registered task w/ opt params\n"
                      << "  inject <json_plan>       : Run ad-hoc dynamic task plan\n"
                      << "  signal <uuid> [1/0]      : Broadcast simple signal\n"
                      << "  trigger <name> [delay_ms]: Broadcast sync signal\n"
                      << "  list tasks [--all]       : List tasks\n"
                      << "  list peers [--all]       : List peers\n"
                      << "  status                   : Show node status\n"
                      << "  ntp_sync                 : Force NTP sync\n"
                      << "-----------------------------------------------------" << std::endl;
        }
        else if (cmd == "status") {
            auto res = context->get_resource_status();
            auto node_opt = context->graph().get_node(context->manifest().uuid);
            Vector3 pos = node_opt ? node_opt->pose.position : Vector3::Zero();
            spdlog::info("UUID: {}", context->manifest().uuid);
            spdlog::info("IP: {} (Interface: {})", cfg.network.interface_ip, cfg.network.interface_name);
            if (res.battery_soc_known())
                spdlog::info("BAT: {:.1f}%, CPU: {:.1f}%", res.battery_soc*100, res.cpu_usage*100);
            else spdlog::info("BAT: unknown, CPU: {:.1f}%", res.cpu_usage*100);
            spdlog::info("POS: [{:.2f}, {:.2f}, {:.2f}]", pos.x(), pos.y(), pos.z());
            spdlog::info("Time Offset: {} us (NTP Synced: {})",
                         context->time().get_offset_us(),
                         context->time().is_ntp_synced() ? "YES" : "NO");
        }
        else if (cmd == "ntp_sync") {
            std::string server; ss >> server;
            if (server.empty()) server = "pool.ntp.org";
            auto res = context->time().sync_ntp(server);
            if (res) std::cout << "NTP Sync Success. Offset: " << *res << " ms\n";
            else std::cout << "NTP Sync Failed.\n";
        }
        else if (cmd == "list") {
            std::string subcmd; ss >> subcmd;
            bool show_all = false;
            std::string arg;
            while (ss >> arg) { if (arg == "--all" || arg == "-a") show_all = true; }

            if (subcmd == "node") {
                std::cout << "\n--- Local Node Info ---\n";
                auto my_res = context->get_resource_status();
                std::cout << fmt::format("UUID : {}\n", context->manifest().uuid);
                if (show_all) std::cout << context->manifest().raw_node << std::endl;
            }
            else if (subcmd == "peers") {
                auto peers = g_transport_ptr->get_peers();
                spdlog::info("Found {} active peers", peers.size());
                for(const auto& p : peers) {
                    std::cout << fmt::format(" - [{}] {} | RTT: {:.1f}ms\n", p.uuid, p.ip, p.link.rtt_ms);
                    if (show_all) {
                        auto man_opt = g_transport_ptr->get_remote_manifest(p.uuid);
                        if (man_opt) std::cout << "   Manifest: " << *man_opt << "\n";
                    }
                }
            }
            else if (subcmd == "tasks") {
                auto tasks = g_registry_ptr->list_tasks();
                for(const auto& t : tasks) std::cout << " - " << t << "\n";
            }
            else {
                std::cout << "Usage: list [node|peers|tasks] [--all]\n";
            }
        }
        // [ modified ] task command: support params
        else if (cmd == "task") {
            std::string task_name;
            ss >> task_name;

            // Read the remaining string as JSON parameter
            std::string json_str;
            std::getline(ss, json_str);

            json params = json::object();
            if (!json_str.empty()) {
                try {
                    // Skip possible opening spaces
                    size_t first = json_str.find_first_not_of(' ');
                    if (std::string::npos != first) {
                        params = json::parse(json_str.substr(first));
                    }
                } catch (const std::exception& e) {
                    spdlog::error("Invalid JSON params: {}", e.what());
                    continue;
                }
            }

            if (!task_name.empty()) {
                std::string sub_arg;
                // Simple info check that ( does not use params) if it's info.
                if (task_name == "info" || json_str.find("info") != std::string::npos) {
                     // Legacy support simplified
                }

                spdlog::info("Injecting task: {} with params: {}", task_name, params.dump());
                std::thread([task_name, params]() {
                    if (g_scheduler_ptr) g_scheduler_ptr->execute_task(task_name, params);
                }).detach();
            } else {
                spdlog::warn("Usage: task <task_name> [json_params]");
            }
        }
        // ['s new ] inject command: Direct injection of Plan
        else if (cmd == "inject") {
            std::string json_str;
            std::getline(ss, json_str);

            json plan;
            try {
                size_t first = json_str.find_first_not_of(' ');
                if (std::string::npos == first) throw std::runtime_error("Empty plan");
                plan = json::parse(json_str.substr(first));
            } catch (const std::exception& e) {
                spdlog::error("Invalid Plan JSON: {}", e.what());
                continue;
            }

            spdlog::info("Injecting Ad-hoc Plan...");
            std::thread([plan]() {
                if (g_scheduler_ptr) g_scheduler_ptr->execute_dynamic_task(plan);
            }).detach();
        }
        else if (cmd == "signal") {
            std::string uuid; int status = 1;
            ss >> uuid; if (!ss.eof()) ss >> status;
            if (!uuid.empty()) {
                g_transport_ptr->broadcast_signal(uuid, status == 1);
                spdlog::info("Broadcasted: {} ({})", uuid, status);
            }
        }
        else if (cmd == "trigger") {
            std::string signal_name; int delay_ms = 500;
            ss >> signal_name; if (!ss.eof()) ss >> delay_ms;
            if (!signal_name.empty()) {
                int64_t target_us = context->time().get_time_us() + (int64_t)delay_ms * 1000;
                std::string payload = signal_name + "@" + std::to_string(target_us);
                g_transport_ptr->broadcast_signal(payload, true);
                spdlog::info("Triggered {} at {} (us)", signal_name, target_us);
            }
        }
        else {
            std::cout << "Unknown command: " << cmd << "\n";
        }
    }
}

int main(int argc, char** argv) {
    auto console = spdlog::stdout_color_mt("console");
    spdlog::set_default_logger(console);

    std::string config_path = (argc > 1) ? argv[1] : "../config/r2r_config.yaml";
    RuntimeConfig cfg;
    try {
        cfg = RuntimeConfig::load(config_path);
        if (cfg.node.log_level == "debug") spdlog::set_level(spdlog::level::debug);
        else if (cfg.node.log_level == "trace") spdlog::set_level(spdlog::level::trace);
    } catch (const std::exception& e) {
        spdlog::critical("Failed to load config: {}", e.what());
        return -1;
    }

    spdlog::info(">>> Starting R2R Protocol Node v8.13 (CLI Edition) <<<");

    if (cfg.network.interface_ip == "0.0.0.0" || cfg.network.interface_ip == "auto" || cfg.network.interface_ip.empty()) {
        std::string detected_ip;
        if (!cfg.network.interface_name.empty()) {
            detected_ip = get_ip_by_interface(cfg.network.interface_name);
            if (detected_ip.empty()) detected_ip = get_best_local_ip();
        } else {
            detected_ip = get_best_local_ip();
        }
        cfg.network.interface_ip = detected_ip;
        spdlog::info("[Main] Auto-detected IP: {}", detected_ip);
    }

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
        auto full = transport->get_peers();
        std::vector<r2r::collab::PeerNode> nodes;
        for(const auto& p : full) nodes.push_back({p.uuid, p.ip, p.grpc_port, p.groups, p.ready, p.starting, p.robot_vendor, p.robot_product, p.robot_name});
        return nodes;
    });
    collab->set_bid_sender([transport](const std::string& target_uuid, int, const TaskRequest& req) {
        return transport->request_bid(target_uuid, req);
    });
    collab->set_link_status_provider([transport](const std::string& uid) -> std::optional<LinkState> {
        auto peers = transport->get_peers();
        for (const auto& p : peers) if (p.uuid == uid) return p.link;
        return std::nullopt;
    });

    auto task_registry = std::make_shared<TaskRegistry>();
    task_registry->load_sources(cfg.tasks.config_paths,true,{},true);
    g_registry_ptr = task_registry;

    auto scheduler = std::make_shared<TaskScheduler>(*context, *collab, transport, task_registry);
    g_scheduler_ptr = scheduler;

    // [ New ] Task Print (Monitor Callback)
    // Print directly to the console with spdlog when the task status changes, without WebSocket
    scheduler->set_monitor_callback([](const json& status) {
        // Beautiful print job status
        std::string s_status = status.value("status", "UNKNOWN");
        std::string s_step = status.value("step_id", "?");
        std::string s_node = status.value("node_uid", "?");

        if (s_status == "COMPLETED") {
            spdlog::info("\033[1;32m[Task Monitor] Step {} DONE by node {}\033[0m", s_step, s_node);
        } else if (s_status == "FAILED") {
            spdlog::error("\033[1;31m[Task Monitor] Step {} FAILED by node {}\033[0m", s_step, s_node);
        } else if (s_status == "RUNNING") {
            spdlog::info("\033[1;33m[Task Monitor] Step {} STARTED on node {}\033[0m", s_step, s_node);
        }
    });

    TransportManager::PrimHandler ph = [scheduler](const std::string& prim, const std::string& args, const std::string& uid, const std::vector<r2r::Blob>& blobs) -> ExecutionResult {
        ExecutionContext ctx(uid, "rpc_call"); return scheduler->execute_local_blocking(prim, args, ctx, blobs);
    };
    TransportManager::BidHandler bh = [collab](const TaskRequest& req, const std::string& uid) { return collab->handle_bid_request(req, uid); };

    auto mh = [context]() {
        std::stringstream ss;
        ss << context->manifest().raw_node;
        return ss.str();
    };

    transport->set_rpc_handlers(ph, bh, mh);

    transport->set_plan_handler([scheduler](const std::string& sid, const std::string& sch, const std::vector<r2r::proto::DistributedTaskUnit>& units, const nlohmann::json& step_map) {
        return scheduler->handle_dispatch(sid, sch, units, step_map);
    });

    transport->set_signal_handler([scheduler](const std::string& uuid, bool ok, const std::string& src) {
        scheduler->handle_signal(uuid, ok, src);
    });

    transport->start();
    spdlog::info("Node [{}] running on IP: {}", context->manifest().uuid, cfg.network.interface_ip);

    std::thread driver_thread(real_hardware_monitor, context);
    std::thread cli_thread(cli_loop, context, cfg);

    while (g_running) std::this_thread::sleep_for(std::chrono::milliseconds(200));

    std::cout << "\nStopping services..." << std::endl;
    if (driver_thread.joinable()) driver_thread.join();
    transport->stop();
    if (cli_thread.joinable()) cli_thread.detach();
    rl_deprep_terminal();

    return 0;
}
