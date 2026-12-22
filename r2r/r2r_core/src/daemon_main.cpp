#include "r2r/core/scheduling_contract.hpp"
#include "r2r/core/primitive_distribution.hpp"
#include "r2r/core/local_credentials.hpp"
#include "r2r/core/packaged_runtime.hpp"
#include "r2r/core/workflow_service.hpp"
/**
 * @file daemon_main.cpp
 * @brief R2R Daemon Main entrance
 *
 * background service , does not read stdin, receiving commands via Unix Domain Socket and WebSocket.
 * Supporting multi-process Python primitive to implement , to avoid GIL jamming and collapse spills.
 */

#include "r2r/core/native_primitive.hpp"
#include "r2r/core/r2r_context.hpp"
#include "r2r/core/daemon_server.hpp"
#include "r2r/core/config_loader.hpp"
#include "r2r/core/msg_types.hpp"
#include "r2r/core/time_manager.hpp"
#include "r2r/core/time_barrier.hpp"
#include "r2r/core/python_process_pool.hpp"
#include "r2r/core/process_cpu_affinity.hpp"
#include "r2r/core/shm_ring_buffer.hpp"
#include "r2r/transport/transport_manager.hpp"
#include "r2r/collab/collaboration_manager.hpp"
#include "r2r/collab/task_scheduler.hpp"
#include "r2r/core/job_manager.hpp"
#include "r2r/collab/task_registry.hpp"
#include "r2r/collab/policies/stsa_policy.hpp"
#include "r2r/hardware/resource_monitor.hpp"

#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <nlohmann/json.hpp>
#include <csignal>
#include <atomic>
#include <thread>
#include <fstream>
#include <filesystem>
#include <functional>
#include <ctime>
#include <random>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>
#include <cstring>

using namespace r2r;
using namespace r2r::core;
using namespace r2r::transport;
using namespace r2r::collab;

std::atomic<bool> g_running{true};

static std::shared_ptr<DaemonServer> g_daemon_server;
static std::shared_ptr<TaskScheduler> g_scheduler;
static std::shared_ptr<TimeBarrier> g_time_barrier;

std::atomic<int> g_signal{0};

// Only sign(s) and all the rest will be given to the main thread. Signal processing functions cannot lock, log, join:
// There was a direct call to the spdlog / cancel_all / DaemonServer::stop, multiple arrivals at the same time.
// SIGTERM was distributed to different threads, each entering stop(), and the main thread card died in WebSocketServer::stop.
// On join, daemon never exits and remains in possession of the port (gdb mooring: signal_handler → stopjoin).
// The main cycle checks every 500ms mark once and the response delay is acceptable.
void signal_handler(int signum) {
    if (signum == SIGINT || signum == SIGTERM) {
        g_signal.store(signum);
        g_running.store(false);
    }
}

std::string get_ip_by_interface(const std::string& interface_name) {
    struct ifaddrs *ifaddr, *ifa;
    std::string ip = "";
    if (getifaddrs(&ifaddr) == -1) return "";
    for (ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr) continue;
        if (ifa->ifa_addr->sa_family == AF_INET && std::string(ifa->ifa_name) == interface_name) {
            char host[NI_MAXHOST];
            if (getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in), host, NI_MAXHOST, nullptr, 0, NI_NUMERICHOST) == 0) {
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
        if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET) continue;
        char host[NI_MAXHOST];
        if (getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in), host, NI_MAXHOST, nullptr, 0, NI_NUMERICHOST) != 0) continue;
        std::string ip(host);
        std::string name(ifa->ifa_name);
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

// Select one of its own IP within the specified CIDR segment. Fitable DHCP: leases change IP, but do not change the , segment
// The AF_INET web card, which is located inside the network, is more stable than writing a dead IP.
// Internet card with highest score IP (repeated with eth/en priority, docker right down).
// Returning an empty = failed to hit the ( engine without the illegal IP) or CIDR format of the network - the caller is considered a fatal ( refused to start the ).
std::string get_ip_in_cidr(const std::string& cidr) {
    auto slash = cidr.find('/');
    if (slash == std::string::npos) return "";  // Not CIDR
    std::string base_str = cidr.substr(0, slash);
    std::string prefix_str = cidr.substr(slash + 1);
    int prefix = -1;
    try { prefix = std::stoi(prefix_str); } catch (...) { return ""; }
    if (prefix < 0 || prefix > 32) return "";  // Prefix length is illegal

    struct in_addr base_addr;
    if (inet_pton(AF_INET, base_str.c_str(), &base_addr) != 1) return "";  // Network address is illegal
    uint32_t base = ntohl(base_addr.s_addr);
    // prefix = 0 hours mask = 0 (any match), avoiding undefined behaviour < <32
    uint32_t mask = (prefix == 0) ? 0u : (~0u << (32 - prefix));

    struct ifaddrs* ifaddr;
    if (getifaddrs(&ifaddr) == -1) return "";
    std::string best_ip;
    int best_score = -1;
    for (struct ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET) continue;
        char host[NI_MAXHOST];
        if (getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in), host, NI_MAXHOST,
                        nullptr, 0, NI_NUMERICHOST) != 0) continue;
        std::string ip(host);
        if (ip == "127.0.0.1") continue;
        struct in_addr a;
        if (inet_pton(AF_INET, ip.c_str(), &a) != 1) continue;
        if ((ntohl(a.s_addr) & mask) != (base & mask)) continue;  // It's not on the web.
        // : was hit by a card to score between ( and get_best_local_ip for ).
        std::string name(ifa->ifa_name);
        int score = 1;
        if (name.find("eth") == 0 || name.find("en") == 0) score += 10;
        else if (name.find("wlan") == 0 || name.find("wl") == 0) score += 5;
        if (name.find("docker") != std::string::npos) score -= 2;
        if (score > best_score) { best_score = score; best_ip = ip; }
    }
    freeifaddrs(ifaddr);
    return best_ip;
}

void hardware_monitor_thread(std::shared_ptr<R2RContext> context) {
    r2r::hardware::ResourceMonitor monitor;
    spdlog::info("[HardwareMonitor] System: {} ({})", monitor.get_os_version(), monitor.get_cpu_arch());

    while (g_running) {
        context->update_resource_status(monitor.get_status());
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

// The sole suffix of the machine -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
// = <config uuid>@< machine randomly suffixed > to resolve the conflict between uuid that migrate to multiple machines:
// uuid from config/manifest will move with project export/import and deploy the same project to N.
// The machine uuid is exactly the same, and the heart beats itself as filters, leaving each other behind, grouping each other. The suffocating is in the ** machine.
// Local, non-engineered files (~/.config/r2r/machine_id)**, stable and constant (not like ip for net change)
// Changed, lasting after first generation. By daemon, you read / generation (not dependent on shell), you cover all start-up paths.
//
// Different from state_file_path: this is the only part of the machine,** socket_path_hash**--
// All daemon examples shared the same machine identity (the same machine is the same machine). ~/.config (configuration nature)
// Not ~/.local/state (Run status).
static std::string machine_id_path() {
    if (const char* env = std::getenv("R2R_MACHINE_ID_FILE"); env && *env) return env;
    std::string base;
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) base = xdg;
    else if (const char* home = std::getenv("HOME"); home && *home) base = std::string(home) + "/.config";
    else base = "/tmp";
    std::error_code ec;
    std::filesystem::create_directories(base + "/r2r", ec);
    return base + "/r2r/machine_id";
}

// Read (where files exist) or first generate a 8 bit hex machine suffix and persistent. Any IO failure is downgraded to
// Memory random value (this operation is valid, not durable) - never refuse to start because a document cannot be written.
static std::string load_or_create_machine_id() {
    const std::string path = machine_id_path();
    // Existing read-and-read trim
    {
        std::ifstream f(path);
        if (f) {
            std::string id; std::getline(f, id);
            // trim End-of-A-Blank
            size_t a = id.find_first_not_of(" \t\r\n");
            size_t b = id.find_last_not_of(" \t\r\n");
            if (a != std::string::npos) id = id.substr(a, b - a + 1); else id.clear();
            if (!id.empty()) return id;
        }
    }
    // Generate 8 bit hex (4 byte random) and revert to gen_node_uuid mode
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<int> dis(0, 15);
    static const char* hex = "0123456789abcdef";
    std::string id;
    for (int i = 0; i < 8; ++i) id += hex[dis(gen)];
    // Endurance (best-effort)
    std::ofstream f(path);
    if (f) { f << id << "\n"; }
    else spdlog::warn("[Daemon] 无法写机器标识文件 {}（本次用内存态随机后缀，重启会变）", path);
    return id;
}

// Prolonged state of work -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
// CLI loads /-to-penetrate projects in the status file, and the next time the autoloading of ( takes unconditional priority over argv config);
// If you are not able to do so, return to the argv/ empty state.
//
// **A single copy of the machine** (no more socket_path Hash): Node identity, current project is "one owner per machine"
// The semantic of daemon (consistent with Machine_id). This way the status written by project load is read with any startup mode
// The state is the same document -- whether run.sh can't pass the title config, can read the real project that was last loaded, identity.
// Establishes from the real project manifest. Console Multi-daemon is a rare scenario that , covers with R2R_STATE_FILE env.
static std::string state_file_path() {
    if (const char* env = std::getenv("R2R_STATE_FILE"); env && *env) return env;
    std::string base;
    if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg && *xdg) base = xdg;
    else if (const char* home = std::getenv("HOME"); home && *home) base = std::string(home) + "/.local/state";
    else base = "/tmp";
    std::error_code ec;
    std::filesystem::create_directories(base + "/r2r", ec);
    return base + "/r2r/current_project.json";
}

// state only remembers " config_path, the current project of ". ** no longer has node_uuid**: node identity =
// ♪ Project uuid ♪ ♪ Machine Suffix ♪ ♪ Both parts have independent, authoritative sources ♪ uuid from
// Project manifest to start, machine suffix from ~/.config/r2r/machine_id. Previously state saved
// Node_uuid was the old design before the machine suffocation mechanism. It's redundant and harmful: it'll take the last time.
// The solidified identity was brought to the true uuid of the next start-up, covered by the project, resulting in the closure of the occupied bits of the identity.
struct PersistedState {
    std::string config_path;
};

static bool read_state(const std::string& path, PersistedState& out) {
    std::ifstream f(path);
    if (!f) return false;
    try {
        nlohmann::json j; f >> j;
        out.config_path = j.value("config_path", "");
        return true;
    } catch (...) { return false; }
}

static void write_state(const std::string& path, const std::string& config_path) {
    std::ofstream f(path);
    if (!f) { spdlog::warn("[Daemon] 无法写状态文件 {}（下次启动不会自动加载本工程）", path); return; }
    std::time_t t = std::time(nullptr);
    char iso[32]; std::strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S", std::localtime(&t));
    nlohmann::json j;
    j["config_path"] = config_path;
    j["loaded_at"] = iso;
    f << j.dump(2) << "\n";
}

// Port data type environment: Check strength, project .msg directory, organ section table.
// Each project loads up, and must inherit the environment before the worker pool in ****-worker inherits the environment while fork.
// Both sides (C++ registry for daemon and / worker r2r.msg) must see the same group.
// Registration form first reset: Toggle the project without leaving a custom type for the previous project.
static void apply_type_env(const RuntimeConfig& pc) {
    static const std::string base_msg_path = [] {
        const char* e = std::getenv("R2R_MSG_PATH");
        return std::string(e ? e : "");
    }();
    auto mode = r2r::core::type_check_mode_from_string(pc.extensions.type_check);
    r2r::core::set_type_check_mode(mode);
    ::setenv("R2R_TYPE_CHECK", r2r::core::to_string(mode).c_str(), 1);

    auto& reg = r2r::core::MsgTypeRegistry::global();
    reg.reset();
    std::string msg_path = base_msg_path;
    for (const auto& d : pc.extensions.msg_dirs) {
        reg.add_root(d);
        msg_path += (msg_path.empty() ? "" : ":") + d;
    }
    if (msg_path.empty()) ::unsetenv("R2R_MSG_PATH");
    else ::setenv("R2R_MSG_PATH", msg_path.c_str(), 1);

    // SHM ring capacity follows the project: scale the production end segment, hang the end of the section, and no consistency between the two ends
    if (pc.extensions.shm_capacity_mb > 0)
        ::setenv("R2R_SHM_CAPACITY_MB", std::to_string(pc.extensions.shm_capacity_mb).c_str(), 1);
    else
        ::unsetenv("R2R_SHM_CAPACITY_MB");

    if (pc.extensions.blob_threshold_kb >= 0)
        ::setenv("R2R_BLOB_THRESHOLD_KB", std::to_string(pc.extensions.blob_threshold_kb).c_str(), 1);
    else
        ::unsetenv("R2R_BLOB_THRESHOLD_KB");

    std::vector<std::string> joints;
    try {
        if (!pc.node.manifest_path.empty() && std::filesystem::exists(pc.node.manifest_path))
            joints = ManifestParser::load(pc.node.manifest_path).robot_joints;
    } catch (...) {}  // No, no, no, no, no, no.
    if (joints.empty()) ::unsetenv("R2R_ROBOT_JOINTS");
    else ::setenv("R2R_ROBOT_JOINTS", nlohmann::json(joints).dump().c_str(), 1);

    for (const auto& e : reg.load_errors()) spdlog::error("[Types] {}", e);
    for (const auto& e : reg.check_resolved()) spdlog::error("[Types] {}", e);
    std::string roots;
    for (const auto& r : reg.roots()) roots += (roots.empty() ? "" : ", ") + r;
    spdlog::info("[Types] 类型检查 {}，已加载 {} 个消息类型（{}），关节表 {} 个", r2r::core::to_string(mode),
                 reg.names().size(), roots, joints.size());
}

int main(int argc, char** argv) {
    try {
        if (r2r::core::PackagedRuntime::prepare_libraries(argc, argv)) return 0;
    } catch (const std::exception& e) {
        std::cerr << "Runtime library selection failed: " << e.what() << '\n';
        return 2;
    }

    // Initialization Log
    auto console = spdlog::stdout_color_mt("console");
    spdlog::set_default_logger(console);
    spdlog::set_level(spdlog::level::info);

    spdlog::info("==========================================================");
    spdlog::info("  R2R Daemon {} - Multi-process Python Worker Edition", R2R_RUNTIME_VERSION);
    spdlog::info("==========================================================");

    std::optional<r2r::core::PackagedRuntime> packaged_runtime;
    try {
        packaged_runtime = r2r::core::PackagedRuntime::discover();
        if (packaged_runtime) {
            packaged_runtime->configure_daemon();
            if (packaged_runtime->default_site().empty())
                spdlog::warn("Default Python dependencies are not installed. Run {}/setup.sh before using them.",
                             packaged_runtime->root.string());
        }
    } catch (const std::exception& e) {
        spdlog::critical("Runtime startup failed: {}", e.what());
        return 2;
    }

    // === Starts Configuration Parsing: Project > Empty === Remembered in argv[1] > Status File
    // Process-level network / port /socket derived from this deconstructed cfg (fixed once activated; project to reload /)
    // Do not change the network - this is the premise of keeping WebSocket/Zenoh/identity.
    // The port /socket was ignored while running while loading the runaway daemon.
    // Project content (manifest/tasks/primitive/environment) is rotated/reloaded while the load_project is running.
    // Parsing priority: **state remembers project > argv config > empty**.
    // stat (no longer asking for argv to be empty): project load after once, state remembers the real project,
    // And then, whatever happens to run.sh, config, starts with state real work -- identity from manifest.
    // Creates (before transfer->start) the r2r_default_node identity of the ranking config completely avoided.
    // The trade-off: the visible `run.sh `other project' will also be covered by the state, and the project will be replaced by `project load ' (it updates state).
    std::string startup_cfg_path;
    RuntimeConfig cfg;
    bool have_startup_cfg = false;
    std::string argv_cfg_path, workflow_config, workflow_python = "python3", workflow_root;
    bool explicit_workflow_python = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--workflow-config" || arg == "--workflow-python" || arg == "--workflow-root") {
            if (i + 1 >= argc) { spdlog::error("{} requires a value", arg); return 2; }
            auto value = std::string(argv[++i]);
            if (arg == "--workflow-config") workflow_config = value;
            else if (arg == "--workflow-python") { workflow_python = value; explicit_workflow_python = true; }
            else workflow_root = value;
        } else if (arg.rfind("--", 0) == 0 || !argv_cfg_path.empty()) {
            spdlog::error("Unexpected daemon argument: {}", arg); return 2;
        } else argv_cfg_path = arg;
    }
    auto workflow_service = std::make_shared<r2r::core::WorkflowServiceProcess>();


    // The state machine is a whole package, not related to any argv, read it first.
    const std::string state_path = state_file_path();
    PersistedState pstate;
    bool have_state = read_state(state_path, pstate);

    // 1) state has valid engineering to use it unconditionally.
    if (have_state && !pstate.config_path.empty()) {
        if (std::filesystem::exists(pstate.config_path)) {
            try {
                cfg = RuntimeConfig::load(pstate.config_path);
                startup_cfg_path = pstate.config_path;
                have_startup_cfg = true;
                if (!argv_cfg_path.empty())
                    spdlog::info("[Daemon] state 记住的工程优先于命令行 config（换工程用 project load）");
                spdlog::info("[Daemon] 从状态文件恢复工程: {}", startup_cfg_path);
            } catch (const CpuAffinityConfigError& e) {
                spdlog::critical("[Daemon] Invalid CPU configuration: {}", e.what());
                return 2;
            } catch (const std::exception& e) {
                spdlog::warn("[Daemon] 状态记的工程无效（回退命令行/空态）: {}", e.what());
            }
        } else {
            spdlog::warn("[Daemon] 状态记的工程目录不存在（回退命令行/空态）: {}", pstate.config_path);
        }
    }

    // 2) does not have a valid state → command line argv config (bottom, including position r2r_config.yaml).
    if (!have_startup_cfg && !argv_cfg_path.empty()) {
        try {
            cfg = RuntimeConfig::load(argv_cfg_path);
            startup_cfg_path = argv_cfg_path;
            have_startup_cfg = true;
        } catch (const CpuAffinityConfigError& e) {
            spdlog::critical("[Daemon] Invalid CPU configuration: {}", e.what());
            return 2;
        } catch (const std::exception& e) {
            spdlog::error("[Daemon] 启动配置加载失败（回退空态）: {}", e.what());
        }
    }
    // 3) doesn't have any have_startup_cfg==false to walk empty.
    if (!have_startup_cfg) {
        // Space: a default value for process-level network security (vis.port not initialized for default RuntimeConfig).
        cfg = RuntimeConfig{};
        cfg.network.vis.port = 30928;
        cfg.network.transport.zenoh_listen_port = 7447;
        cfg.daemon.socket_path = "/tmp/r2r_daemon.sock";
        spdlog::info("[Daemon] 空态启动（无工程）。用 `r2r project load <目录>` 挂载工程。");
    }
    if (cfg.node.log_level == "debug") spdlog::set_level(spdlog::level::debug);
    else if (cfg.node.log_level == "trace") spdlog::set_level(spdlog::level::trace);

    std::vector<int> launch_cpu_cores;
    try {
        launch_cpu_cores = ProcessCpuAffinity::current();
        ProcessCpuAffinity::validate(cfg.extensions.worker_cpu_cores);
        ProcessCpuAffinity::set_current(cfg.daemon.cpu_cores);
    } catch (const std::exception& error) {
        spdlog::critical("[Daemon] Invalid CPU allocation: {}", error.what());
        return 2;
    }

    // IP Detection
    if (cfg.network.interface_ip.find('/') != std::string::npos) {
        // The CIDR web segment (adaptation DHCP: distribution of the web segment instead of writing a dead IP).
        // Uncut or formatted illegal, lethal :config clearly wrote the web but did not match the , silently tied to the wrong web in multiple machines.
        // , will not be directly connected to the cluster and will refuse to start it, clearly exposing ( users to B).
        std::string cidr = cfg.network.interface_ip;
        std::string detected_ip = get_ip_in_cidr(cidr);
        if (detected_ip.empty()) {
            spdlog::critical("[Daemon] interface_ip 网段 '{}' 未匹配到本机 IP(或 CIDR 格式非法）"
                             "——拒绝启动。请检查网段配置与本机网络。", cidr);
            return -1;
        }
        cfg.network.interface_ip = detected_ip;
        spdlog::info("[Daemon] 网段 {} 命中本机 IP: {}", cidr, detected_ip);
    } else if (cfg.network.interface_ip == "0.0.0.0" || cfg.network.interface_ip == "auto" || cfg.network.interface_ip.empty()) {
        std::string detected_ip;
        if (!cfg.network.interface_name.empty()) {
            detected_ip = get_ip_by_interface(cfg.network.interface_name);
            if (detected_ip.empty()) detected_ip = get_best_local_ip();
        } else {
            detected_ip = get_best_local_ip();
        }
        cfg.network.interface_ip = detected_ip;
        spdlog::info("[Daemon] Auto-detected IP: {}", detected_ip);
    }

    // visible multiend listening (network.zenoh.listen), interface_ip must be attached to: Worker
    // tcp/<interface_ip>:<port>, if it's not on the listening list, it won't connect to the daemon, Python all failed in the primitive.
    if (!cfg.network.transport.zenoh_listen.empty()) {
        const std::string want = cfg.network.interface_ip;
        bool covered = false;
        for (const auto& ep : cfg.network.transport.zenoh_listen) {
            std::string host = ep;
            if (auto slash = host.find('/'); slash != std::string::npos) host = host.substr(slash + 1);
            if (auto colon = host.rfind(':'); colon != std::string::npos && ep.find('/') != std::string::npos)
                host = host.substr(0, colon);
            if (host == want || host == "0.0.0.0") { covered = true; break; }
        }
        if (!covered) {
            spdlog::critical("[Daemon] network.zenoh.listen 未包含 interface_ip '{}'——Worker 回连本机 daemon 用的就是它，"
                             "拒绝启动。请把 interface_ip 加进 listen，或把 interface_ip 改成 listen 里的某个地址。", want);
            return -1;
        }
    }

    // Signal processing
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // === Key : Daemon process not initialized Python interpreter ===
    // Python avoids fork+pybind11 GIL conflicts only by initializing , in worker subprocesses

    // === Node Identity uuid: uuid > generation of the project to be performed manifest, spell machine suffix ===
    // Node_uuid (the field has been removed) no longer read from state: all pre-identity prefixes will begin with ** current project**
    // The first of these projects is the construction of the project (the restoration of the /argv project by cfg.node.manifest_path).
    // Avoids the last solid identity covering the real project. Once it is established, the running project will be changed/reloaded.
    // Zenoh peering, cluster view relies on ).
    std::string node_uuid;
    if (have_startup_cfg && !cfg.node.manifest_path.empty()) {
        try { node_uuid = ManifestParser::load(cfg.node.manifest_path).uuid; } catch (...) {}
    }

    // Adding machine sole suffix: node_uuid → node_uuid@<machine_id> to stop projecting from source to
    // uuid, a multi-gauge conflict (see note on load_or_create_machine_id).
    // The complete complication goes all the way through ctx_config.node_uuid Context manifest().uuid.
    // Zenoh key / peer Table / bid / status writeback without change downstream.
    //   - node_uuid is empty (empty start-up, no manifest) and is produced by Context, and that one has a suffix?
    //     Not: Context generated node_xxxx is randomly unique and does not need a suffix; therefore, only uuid of ** is defined as an empty **.
    //   - find('@') Guard: state1 reads the last completed mark, which has been spelled out, without repeating it.
    {
        const std::string machine_id = load_or_create_machine_id();
        if (!node_uuid.empty() && !machine_id.empty() &&
            node_uuid.find('@') == std::string::npos) {
            node_uuid += "@" + machine_id;
            spdlog::info("[Daemon] 节点标识加机器后缀: {}", node_uuid);
        }
    }

    // R2R Context.** Core component (crdt/time/auth/signal_router) was built here only once**
    // The reloading of / will never rebuild them - the key to identity protection at the node. manifest_path will leave empty space for empty structures;
    // The project content (including manifest) is always loaded by the following load_project_content (start with the same path as at the time of operation).
    ContextConfig ctx_config;
    ctx_config.node_uuid = node_uuid;
    ctx_config.cluster_secret = cfg.security.cluster_secret;
    ctx_config.token_ttl = cfg.security.token_ttl_seconds;
    ctx_config.require_auth = cfg.security.require_auth;
    ctx_config.role = cfg.security.role;
    ctx_config.ca_uuid = cfg.security.ca_uuid;
    ctx_config.encrypt = cfg.security.encrypt;
    ctx_config.local_auth = cfg.security.local_auth;
    ctx_config.ca_cert_path = cfg.security.ca_cert_path;
    ctx_config.node_cert_path = cfg.security.node_cert_path;
    ctx_config.node_key_path = cfg.security.node_key_path;
    // Each resident step occupies a scheduler thread. The pool is constructed only
    // once, while project reloads can raise the Worker limit; cover the hard node
    // cap (32) plus short scheduling work, not just the initial project's cap.
    ctx_config.thread_pool_size = 32 + 4;
    // manifest_path intentionally leaves blank: Core pre-emptive and project content filled out by load_project_content.

    auto context = std::make_shared<R2RContext>(ctx_config);
    if (!context->init()) {
        spdlog::critical("Failed to initialize R2R context");
        return -1;
    }
    context->set_project_state(0);
    node_uuid = context->manifest().uuid;   // Backfill (generation of final identity provided by /manifest)

    // Exporting **'s final node **( with a machine suffix from the real project manifest) to the environment , for fork
    // worker subprocesse inherited from Python in primitive os.environ["R2R_NODE_UUID"] read in line with cluster
    // Identity. Previously run.sh prereads from $CONFIG human uuid, but that could be both a false identity of the seating configuration.
    // There is a lack of machine suffix, which is not consistent with the real identity of daemon.
    // This post is part of our special coverage Global Voices 2011.
    ::setenv("R2R_NODE_UUID", node_uuid.c_str(), 1);
    // Load Encryption: Drop the session key to 0600 files on startup for workker reading (worker is from fork)
    // KeyManager, does not exist, and semi-dryers are unable to walk away from the key. The key rotates the ). Path to KeyManager
    // The (keys change is to rewrite ) and export it to the environment for worker succession.
    if (cfg.security.encrypt) {
        std::string key_file;
        if (const char* env = std::getenv("R2R_KEY_FILE"); env && *env) {
            key_file = env;
        } else {
            std::string base;
            if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) base = xdg;
            else if (const char* home = std::getenv("HOME"); home && *home) base = std::string(home) + "/.config";
            else base = "/tmp";
            // Each socket , avoids co-locating multiple daemon over each other.
            std::string tag = node_uuid;
            for (auto& c : tag) if (c == '/' || c == '@' || c == ':') c = '_';
            key_file = base + "/r2r/keys_" + tag;
        }
        context->keys().set_key_file(key_file);
        ::setenv("R2R_KEY_FILE", key_file.c_str(), 1);
        spdlog::info("[Daemon] encryption on, session keys at {}", key_file);
    }

    // CA key rotation timer (role=ca only and start on start). To point issue new key, node each
    // Found kid changes automatically taking new keys by heartbeat. Interval trapes to a minimum of 60s: Too short to have a new key.
    // prune (only the nearest 3 for the rotation window). Use g_runing as exit condition, line sleep to stop responding in a timely manner.
    std::thread key_rotation_thread;
    if (cfg.security.role == "ca" && cfg.security.key_rotation_enabled) {
        int interval_s = cfg.security.key_rotation_interval_s;
        if (interval_s < 60) {
            spdlog::warn("[Daemon] key_rotation_interval_s={} 过短，夹到 60s", interval_s);
            interval_s = 60;
        }
        spdlog::info("[Daemon] CA key rotation enabled, every {}s", interval_s);
        key_rotation_thread = std::thread([context, interval_s]() {
            int elapsed = 0;
            while (g_running) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                if (!g_running) break;
                if (++elapsed >= interval_s) {
                    elapsed = 0;
                    uint32_t kid = context->keys().issue_new_key();
                    spdlog::info("[Daemon] auto-rotated session key -> id={}", kid);
                }
            }
        });
    }

    // Fixed process-level network parameters (for the load_project_content group worker zenoh configuration, project switching, unchanged).
    const std::string fixed_local_ip = cfg.network.interface_ip;
    const int fixed_zenoh_port = cfg.network.transport.zenoh_listen_port;

    // Initialise Transfer Layer
    TransportConfig t_config = cfg.network.transport;
    t_config.interface_ip = cfg.network.interface_ip;

    auto transport = std::make_shared<TransportManager>(t_config, cfg.collab.bidding_window_ms, 0, context);
    transport->set_silent_threshold(cfg.collab.silent_score_threshold);

    // Initialise Collaboration Manager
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
        std::vector<PeerNode> nodes;
        for (const auto& p : full) nodes.push_back({p.uuid, p.ip, p.grpc_port, p.groups, p.ready, p.starting, p.robot_vendor, p.robot_product, p.robot_name});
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

    // Initialization of the task registry and scheduler (registry content is filled out by load_project_content and only objects are created here).
    auto task_registry = std::make_shared<TaskRegistry>();

    auto scheduler = std::make_shared<TaskScheduler>(*context, *collab, transport, task_registry);
    scheduler->configure_devices(state_path+".devices.sqlite3");
    g_scheduler = scheduler;

    // Set the task status to monitor the callback
    scheduler->set_monitor_callback([](const nlohmann::json& status) {
        std::string s_status = status.value("status", "UNKNOWN");
        std::string s_step = status.value("step_id", "?");
        std::string s_node = status.value("node_uid", "?");

        if (s_status == "COMPLETED") {
            spdlog::info("\033[1;32m[TaskMonitor] Step {} DONE by node {}\033[0m", s_step, s_node);
        } else if (s_status == "FAILED") {
            spdlog::error("\033[1;31m[TaskMonitor] Step {} FAILED by node {}\033[0m", s_step, s_node);
        } else if (s_status == "RUNNING") {
            spdlog::info("\033[1;33m[TaskMonitor] Step {} STARTED on node {}\033[0m", s_step, s_node);
        }
    });

    // Tie the transfer layer back.
    TransportManager::PrimHandler ph = [scheduler](const std::string& prim, const std::string& args, const std::string& uid, const std::vector<r2r::Blob>& blobs) -> ExecutionResult {
        ExecutionContext ctx(uid, "rpc_call");
        return scheduler->execute_local_blocking(prim, args, ctx, blobs);
    };

    TransportManager::BidHandler bh = [collab](const TaskRequest& req, const std::string& uid) {
        return collab->handle_bid_request(req, uid);
    };

    auto mh = [context]() {
        std::stringstream ss;
        ss << context->manifest().raw_node;
        return ss.str();
    };

    transport->set_rpc_handlers(ph, bh, mh);

    transport->set_plan_handler([scheduler](const std::string& sid, const std::string& sch, const std::vector<r2r::proto::DistributedTaskUnit>& units, const nlohmann::json& step_map) {
        return scheduler->handle_dispatch(sid, sch, units, step_map);
    });

    // Setup blob Request Processor
    transport->set_blob_request_handler([scheduler](const std::string& session_id, const std::string& step_id) {
        return scheduler->get_step_blobs(session_id, step_id);
    });

    // Cluster barrier. It has to be built before set_signal_handler -- it's going to hang on to the same signal entrance.
    auto time_barrier = std::make_shared<TimeBarrier>(context, transport);
    g_time_barrier = time_barrier;

    // The signal should be fed to both the dispatcher and the barrier.
    //
    // Why don't you reset the signal processing that's already on the scheduler: it only thinks it's sent the steps uuid.
    // The state of reporting and dependency is satisfied. The CLI hand-on wait_for name is ignored. The barrier requires
    // "'s signal of any name is accounted for by ". The two are different from each other and can be distributed at a single entry point.
    transport->set_signal_handler([scheduler, time_barrier](const std::string& uuid, bool ok, const std::string& src) {
        scheduler->handle_signal(uuid, ok, src);
        time_barrier->on_signal(uuid, ok, src);
    });

    // Commencing transtask level.
    transport->start();
    spdlog::info("[Daemon] Transport started, node UUID: {}", context->manifest().uuid);

    // Initialize Daemon Server
    DaemonConfig daemon_config;
    daemon_config.unix_socket_path = cfg.daemon.socket_path;
    daemon_config.memory_path=state_path+".memory.sqlite3";
    ::setenv("R2R_DAEMON_SOCKET",cfg.daemon.socket_path.c_str(),1);
    daemon_config.websocket_config.port = cfg.network.vis.port > 0 ? cfg.network.vis.port : 8765;
    daemon_config.websocket_config.host = cfg.network.vis.host;
    // Embedded deployments may restrict the management WebSocket to loopback.
    if (const char* host = std::getenv("R2R_WEBSOCKET_HOST"); host && *host) {
        const std::string bind_host(host);
        if (bind_host != "127.0.0.1" && bind_host != "::1") {
            spdlog::critical("R2R_WEBSOCKET_HOST must be a loopback address");
            return 1;
        }
        daemon_config.websocket_config.host = bind_host;
    }
    daemon_config.enable_websocket = true;
    daemon_config.enable_unix_socket = true;

    auto daemon_server = std::make_shared<DaemonServer>(daemon_config);
    transport->set_memory_handler([server=std::weak_ptr<DaemonServer>(daemon_server)](const nlohmann::json& params) {
        auto live=server.lock();
        if(!live)throw r2r::core::MemoryError("MEMORY_UNAVAILABLE","memory daemon stopped");
        return live->memory_command(params);
    });
    scheduler->set_monitor_callback([ds=daemon_server.get()](const nlohmann::json& event) {ds->broadcast_task_event(event);});

    // Process management (Job layer). Job triggers are normal every time.
    // execute_task; JobManager is informed by journal of the final return of the session.
    r2r::core::JobHooks job_hooks;
    job_hooks.submit = [scheduler](const std::string& task, const nlohmann::json& args,
                                   std::string* sid, std::string* err) {
        const bool ok = scheduler->execute_task(task, args, sid);
        if (!ok && err) *err = "任务未能启动（原因见 daemon 日志）";
        return ok;
    };
    job_hooks.cancel = [scheduler](const std::string& sid) { scheduler->cancel_session(sid); };
    job_hooks.session_running = [](const std::string& sid) {
        auto& pool = PythonProcessPool::instance();
        return pool.is_initialized() && pool.running_count(sid) > 0;
    };
    job_hooks.has_task = [task_registry](const std::string& t) { return task_registry->get_plan(t).has_value(); };
    job_hooks.is_ca = [ctx = context.get()] { return ctx->config().role == "ca"; };
    job_hooks.on_event = [ds = daemon_server.get()](const nlohmann::json& e) {
        spdlog::info("[Job] {} {} {}", e.value("job_id", std::string()), e.value("event", std::string()), e.dump());
        nlohmann::json le = e;
        le["source"] = "job";
        ds->broadcast_log_event(le);
    };
    auto job_manager = std::make_shared<r2r::core::JobManager>(job_hooks);
    scheduler->journal().set_session_end_handler([jm = job_manager.get()](const r2r::collab::SessionSummary& s) {
        jm->on_session_end(s.session_id, s.status, s.first_error_detail);
    });
    daemon_server->set_job_manager(job_manager);
    g_daemon_server = daemon_server;

    // Local access rights: When local_auth opens, generate random token that write to 0600 files,
    // CLI reads and injects __token from the same file. Sensitive commands (shutdown/inject_plan/...) must match.
    // The token file path is exported to R2R_LOCAL_TOKEN_FILE, which is read by CLI (one copy per socket).
    if (cfg.security.local_auth) {
        const std::string tok_path = r2r::core::local_token_path(cfg.daemon.socket_path);
        std::string token;
        try {
            token = r2r::core::write_local_token(tok_path);
        } catch (const std::exception& error) {
            spdlog::critical("[Daemon] Cannot initialize local authentication: {}", error.what());
            return 1;
        }

        daemon_server->set_local_token(token);
        ::setenv("R2R_LOCAL_TOKEN_FILE", tok_path.c_str(), 1);  // Subprocess for daemon fork
        spdlog::info("[Daemon] local_auth on, token at {}", tok_path);
    }

    daemon_server->initialize_services(
        context,
        transport,
        collab,
        scheduler,
        task_registry,
        time_barrier
    );

    // The original log by-pass WebSocket forwards (probe command).
    // worker, through the Zenoh r2r/task/log/** journal, analyzes transport and here it is broadcast to CLI.
    // Transport->start() has been adjusted above, but log_callback_ was empty (on_primitive_log)
    // Direct return), effective now -- just pick it up before the log arrives. Capture with a raw pointer.
    // daemon_server (which is the life cycle of the process, and transport before it is analyzed).
    {
        auto ds = daemon_server.get();
        transport->set_log_handler([ds](const nlohmann::json& log_entry) {
            ds->broadcast_log_event(log_entry);
        });
    }

    // File transfer receiver + column directory (the remote side of the transfer command). Capture the daemon_server to parse the @ (project root).
    {
        auto ds = daemon_server.get();
        // Resolving the remote path to the absolute path: @ prefixed = to the parent's directory of this node (current_config)
        // <proj>/config/node.yaml → <proj>. @'s relative path is forced to remain in the project root (to guard against ../ crossing);
        // Not @ path as it is (absolute/relative to CWD) release - user ego (decision 2).
        auto resolve_remote_path = [ds](const std::string& in, std::string* err) -> std::string {
            namespace fs = std::filesystem;
            std::error_code ec;
            if (in.rfind("@", 0) == 0) {
                std::string cfg = ds->current_project_config();
                if (cfg.empty()) { if (err) *err = "远端为空态（未加载工程），@ 无法解析"; return ""; }
                fs::path root = fs::path(cfg).parent_path().parent_path();  // <proj>/config/x.yaml → <proj>
                std::string rel = in.substr(1);
                while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
                fs::path target = fs::weakly_canonical(root / rel, ec);
                // Cross-crossing: The target must remain under engineering.
                std::string rs = target.string(), rr = fs::weakly_canonical(root, ec).string();
                if (rs.rfind(rr, 0) != 0) { if (err) *err = "路径逃出工程根（禁止 ../ 穿越）: " + in; return ""; }
                return rs;
            }
            // ~ / ~/ expands the $HOME at the cost node (distant) of daemon.
            std::string p = in;
            if (p == "~" || p.rfind("~/", 0) == 0) {
                const char* home = std::getenv("HOME");
                if (home && *home) p = std::string(home) + p.substr(1);
                else { if (err) *err = "远端 $HOME 未设置，无法解析 ~"; return ""; }
            }
            return fs::weakly_canonical(fs::absolute(p, ec), ec).string();
        };

        transport->set_recv_file_handler(
            [resolve_remote_path](const std::string& path, bool force, const r2r::Blob& blob) -> nlohmann::json {
                namespace fs = std::filesystem;
                nlohmann::json r; std::error_code ec;
                std::string err;
                std::string dst = resolve_remote_path(path, &err);
                if (dst.empty()) { r["success"] = false; r["message"] = err; return r; }
                if (fs::exists(dst, ec) && !force) {
                    r["success"] = false; r["message"] = "目标已存在（加 --force 覆盖）: " + dst; return r;
                }
                fs::path p(dst);
                if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
                std::ofstream ofs(dst, std::ios::binary);
                if (!ofs) { r["success"] = false; r["message"] = "无法写入: " + dst; return r; }
                ofs.write(reinterpret_cast<const char*>(blob.data.data()),
                          static_cast<std::streamsize>(blob.data.size()));
                ofs.close();
                r["success"] = true;
                r["written_path"] = dst;
                r["bytes"] = blob.data.size();
                r["message"] = "已写入 " + dst + "（" + std::to_string(blob.data.size()) + " 字节）";
                spdlog::info("[Transfer] 收到文件 → {} ({} 字节)", dst, blob.data.size());
                return r;
            });

        transport->set_list_dir_handler(
            [resolve_remote_path](const std::string& path) -> nlohmann::json {
                namespace fs = std::filesystem;
                nlohmann::json r; std::error_code ec;
                std::string err;
                // Complete: Empty path is @ (project root).
                std::string dir = resolve_remote_path(path.empty() ? "@/" : path, &err);
                nlohmann::json entries = nlohmann::json::array();
                if (!dir.empty() && fs::is_directory(dir, ec)) {
                    for (const auto& de : fs::directory_iterator(dir, ec)) {
                        nlohmann::json e;
                        e["name"] = de.path().filename().string();
                        e["is_dir"] = de.is_directory(ec);
                        entries.push_back(e);
                    }
                }
                r["resolved_path"] = dir;
                r["entries"] = entries;
                if (dir.empty()) r["message"] = err;
                return r;
            });

        // pull Receiver: Read path files and plug them into out_blob (for local extraction). Similarly, @ + is protected from crossing.
        transport->set_send_file_handler(
            [resolve_remote_path](const std::string& path, r2r::Blob& out) -> nlohmann::json {
                namespace fs = std::filesystem;
                nlohmann::json r; std::error_code ec;
                std::string err;
                std::string src = resolve_remote_path(path, &err);
                if (src.empty()) { r["success"] = false; r["message"] = err; return r; }
                if (!fs::exists(src, ec) || fs::is_directory(src, ec)) {
                    r["success"] = false; r["message"] = "远端文件不存在或是目录: " + src; return r;
                }
                std::ifstream ifs(src, std::ios::binary);
                if (!ifs) { r["success"] = false; r["message"] = "远端无法读取: " + src; return r; }
                out.name = fs::path(src).filename().string();
                out.data.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
                r["success"] = true;
                r["source_path"] = src;
                r["bytes"] = out.data.size();
                r["message"] = "读取 " + src + "（" + std::to_string(out.data.size()) + " 字节）";
                spdlog::info("[Transfer] pull 请求 → 发送 {} ({} 字节)", src, out.data.size());
                return r;
            });

        // Re-use __file_open__ / __file_read__ / __list_tree__ for current file transfer
        // The same @/ parsing + anti-traffic logic: the injector is fine, handler is in file_transfer.cpp.
        transport->set_path_resolver(
            [resolve_remote_path](const std::string& path, std::string* err) -> std::string {
                return resolve_remote_path(path, err);
            });
    }

    // Capability directory Python spec extractor (process level, set once; build itself does not import, the first describe to use it).
    daemon_server->catalog().set_python_resolver(
        [](const std::string& pid, const std::string& env,
           std::string* err) -> std::optional<nlohmann::json> {
            auto res = PythonProcessPool::instance().describe(pid, env);
            if (!res.success) { if (err) *err = res.message; return std::nullopt; }
            return res.data;
        });
    // catalog addresses are stable (daemon_server members, build changes only) and set_catalog is set up once.
    scheduler->set_catalog(&daemon_server->catalog());
    collab->set_primitive_resolver([&](const std::string& reference) {
        auto& catalog=daemon_server->catalog();
        if(reference.find('@')==std::string::npos)return catalog.contains(reference);
        auto spec=catalog.describe(reference);
        return spec && spec->spec_declared;
    });

    collab->set_primitive_admission([&](const TaskRequest& request) {
        std::string error;
        const auto spec = daemon_server->catalog().describe(request.model_selector, &error);
        if (!error.empty() || !spec) throw std::invalid_argument(error.empty() ? "local primitive declaration unavailable" : error);
        r2r::core::require_robot_admission(spec->compatible, context->manifest().robot, request.requirements);
    });

    collab->set_decision_adjustment([&](const TaskRequest& request,const ResourceStatus& resources,PolicyDecision& decision) {
        const auto spec=daemon_server->catalog().describe(request.model_selector);
        if(!spec || spec->scheduling.is_null())return;
        const auto contract=r2r::core::SchedulingContract::from_json(spec->scheduling);
        const auto estimate=context->scheduling_profiles().predict(
            r2r::core::primitive_reference(spec->id,spec->version),
            daemon_server->catalog().environment_of(request.model_selector),spec->to_json(),resources);
        if(estimate.samples<3 || !std::isfinite(estimate.upper_ms) || estimate.upper_ms<=0)return;
        // Keep the existing hard filters and profile preference. Observed slow
        // execution can lower a bid, never make an inadmissible node eligible.
        const double deadline=std::min(request.max_latency_ms,contract.deadline_ms);
        decision.score*=std::clamp(deadline/estimate.upper_ms,0.0,1.0);
        decision.metadata["online_execution"]={{"upper_ms",estimate.upper_ms},{"samples",estimate.samples}};
    });

    auto primitive_distribution = std::make_shared<r2r::core::PrimitiveDistribution>(
        daemon_server->catalog(),
        [connection = std::weak_ptr<TransportManager>(transport), context] {
            std::vector<std::string> nodes;
            auto transport = connection.lock();
            if(!transport)return nodes;
            for (const auto& peer : transport->get_peers())
                if (peer.ready && peer.uuid != context->manifest().uuid) nodes.push_back(peer.uuid);
            return nodes;
        },
        [connection = std::weak_ptr<TransportManager>(transport), context](const std::string& peer, const nlohmann::json& request) {
            auto transport = connection.lock();
            if(!transport)return r2r::core::ExecutionResult::error("primitive distribution transport is closed");
            return transport->call_remote_primitive(peer, "__primitive_package_v1__", request.dump(), context->manifest().uuid);
        });
    transport->set_primitive_package_handler([primitive_distribution](const nlohmann::json& request) {
        return primitive_distribution->export_package(request);
    });

    // ─ Load project contents (the only path to be shared at start-up and/or reload) _ _ _ _ _ _ _ _ _ _ _
    // Change project content only: worker pool reconstruction (change directory of + cleanup sys.modules), manifest local reloading,
    // registry Clear +, catalog Rebuild. ** does not touch ** process level components (transport/socket/ws/ identity /)
    // Network port. Returns {success,message,name,uuid,tasks,coverage}.
    // Startup_case: true → does not write state when loading (argv/ place/state restored) at startup;
    // Starts the post-fix false and then CLI project load comes in and lasts until the project is remembered. Lambda presses
    // Quote capture it.
    bool startup_phase = true;
    auto load_project_content =
        [&, ds = daemon_server.get()](const std::string& config_path, bool /*force*/) -> nlohmann::json {
        context->set_project_state(0);
        primitive_distribution->configure({});
        // A failed partial load must not advertise a ready node or "preserved state".
        struct LoadGuard {
            r2r::core::R2RContext* ctx;
            ~LoadGuard() { if (ctx->project_starting()) ctx->set_project_state(2); }
        } load_guard{context.get()};
        nlohmann::json result;
        try {
            RuntimeConfig pc = RuntimeConfig::load(config_path);
            if(pc.extensions.primitive_distribution.enabled && cfg.security.local_auth && !cfg.security.require_auth)
                throw std::invalid_argument("primitive_distribution requires security.require_auth when local_auth is enabled");
            if (pc.daemon.cpu_cores != cfg.daemon.cpu_cores)
                throw std::invalid_argument("daemon.cpu_cores is a startup setting; restart the daemon to change it");
            const auto worker_cpu_cores = pc.extensions.worker_cpu_cores.empty()
                ? launch_cpu_cores : pc.extensions.worker_cpu_cores;
            ProcessCpuAffinity::validate(worker_cpu_cores);
            r2r::collab::TaskRegistry staged_tasks;
            staged_tasks.load_sources(pc.tasks.config_paths,true,{},true);
            // Validate in a disposable native process before changing live state.
            auto native = r2r::core::discover_native_packages(pc.extensions.cpp_primitive_dir);
            for (auto& item : native) item.second.spec=r2r::core::probe_native_package(item.second);


            // 1. worker pool: Clean /dev/shm remnants Group zenoh configuration (with a fixed process-level network) reconstructed.
            std::vector<std::string> swept; ShmRingBuffer::sweep_stale(&swept);
            nlohmann::json zc;
            // Workers communicate through their owner daemon. Client sessions
            // let that daemon route between Workers without peer-to-peer links
            // or discovery; inheriting peer mode breaks this owner-only topology.
            zc["mode"] = "client";
            nlohmann::json eps = nlohmann::json::array();
            for (const auto& ep : pc.network.transport.zenoh_endpoints) eps.push_back(ep);
            // Every Worker has an explicit route through its own daemon, even
            // when project config supplies other peer/router endpoints.
            const std::string owner_ip = fixed_local_ip.empty() ? "127.0.0.1" : fixed_local_ip;
            const std::string owner_endpoint = "tcp/" + owner_ip + ":" + std::to_string(fixed_zenoh_port);
            if (std::find(eps.begin(), eps.end(), nlohmann::json(owner_endpoint)) == eps.end()) eps.push_back(owner_endpoint);
            zc["connect"]["endpoints"] = eps;

            // Pool size strategy (dynamic expansion): a (background) step will permanently occupy a worker no
            // Release, and if the number of permanent steps in a task goes beyond the size of the pool, the steps beyond will be hungry.
            // **Running as needed**: start only fork baseline, acquire missing workker and below ceiling
            // Temporary fork to the upper limit. The upper limit may be large without the need for a permanent presence in the memory.
            //   - visible worker_pool_size(>0) or R2R_WORKER_COUNT → ** stationary pool **:
            //     baseline=max= is non-persistent (full backward compatibility with old behaviour).
            //   - Unvisible Assigned ** Dynamic **:baseline=worker_pool_min as required
            //     worker_pool_max。
            int baseline, effective_max;
            int wc = pc.extensions.worker_pool_size;
            bool wc_explicit = (pc.extensions.worker_pool_size > 0);
            if (const char* ev = std::getenv("R2R_WORKER_COUNT"); ev) {
                try { wc = std::stoi(ev); wc_explicit = true; } catch (...) {}
            }
            if (wc_explicit && wc > 0) {
                // Fixed pool: clamp to [min,max], baseline=max=
                baseline = std::clamp(wc, pc.extensions.worker_pool_min, pc.extensions.worker_pool_max);
                effective_max = baseline;
            } else {
                // Dynamic: Baseline = min (at least 1), upper limit = max
                baseline = std::max(1, pc.extensions.worker_pool_min);
                effective_max = std::max(baseline, pc.extensions.worker_pool_max);
            }

            std::vector<r2r::core::PoolEnvironment> pool_envs;
            for (const auto& e : pc.extensions.environments) {
                r2r::core::PoolEnvironment pe;
                pe.name = e.name; pe.python_worker_bin = e.python_worker_bin;
                pe.venv_site = e.venv_site; pe.python_home = e.python_home;
                pe.primitive_dir = e.primitive_dir; pe.pool_size = e.pool_size;
                pool_envs.push_back(std::move(pe));
            }
            for (const auto& item : native) {
                r2r::core::PoolEnvironment env;
                env.name = item.second.environment();
                env.python_worker_bin = r2r::core::native_worker_binary();
                env.primitive_dir = item.second.root.string();
                env.on_demand = true;
                pool_envs.push_back(std::move(env));
            }
            apply_type_env(pc);
            auto& pool = PythonProcessPool::instance();
            if (pool.is_initialized()) pool.shutdown();   // worker sys.modules (the only way)
            if (!pool.init(pc.extensions.python_primitive_dir, baseline, zc.dump(), pool_envs, effective_max,
                           pc.extensions.worker_idle_timeout_ms, pc.extensions.worker_pool_max, worker_cpu_cores)) {
                result["success"] = false; result["message"] = "worker 池初始化失败"; return result;
            }
            pool.set_cancel_kill_timeout_ms(pc.extensions.worker_cancel_kill_timeout_ms);
            r2r::core::set_native_packages(std::move(native));

            // 2. manifest Reload in situ (UUID crucified), registry clear + load.
            ContextConfig nc;
            nc.manifest_path = pc.node.manifest_path;
            nc.python_primitive_dir = pc.extensions.python_primitive_dir;
            nc.cpp_primitive_dir = pc.extensions.cpp_primitive_dir;
            nc.explicit_plugins = pc.extensions.explicit_plugins;
            if (!context->reload_manifest(nc)) {
                result["success"] = false; result["message"] = "manifest 重载失败"; return result;
            }
            task_registry->load_sources(pc.tasks.config_paths,true,{},true);

            // 3. catalog rebuilds the + journal directory (the default list tops).
            std::vector<r2r::core::EnvironmentScan> scans;
            scans.push_back({"", pc.extensions.python_primitive_dir});
            for (const auto& e : pc.extensions.environments)
                if (!e.primitive_dir.empty()) scans.push_back({e.name, e.primitive_dir});
            ds->catalog().build(scans);
            r2r::core::PrimitiveDistributionOptions distribution;
            distribution.enabled = pc.extensions.primitive_distribution.enabled;
            distribution.max_bytes = pc.extensions.primitive_distribution.max_bytes;
            distribution.max_files = pc.extensions.primitive_distribution.max_files;
            distribution.max_peers = pc.extensions.primitive_distribution.max_peers;
            distribution.python_directories = scans;
            distribution.python_environments = pool_envs;
            r2r::core::PoolEnvironment default_environment;
            default_environment.python_home = pc.extensions.python_home;
            distribution.python_environments.push_back(default_environment);
            distribution.cpp_directory = pc.extensions.cpp_primitive_dir;
            distribution.robot = context->manifest().robot;
            primitive_distribution->configure(std::move(distribution));
            collab->set_primitive_provisioner(pc.extensions.primitive_distribution.enabled
                ? std::function<bool(const r2r::collab::TaskRequest&)>([primitive_distribution](const auto& request) {
                    auto result = primitive_distribution->ensure(request.model_selector, request.primitive_lock);
                    if (!result.success) spdlog::warn("[PrimitiveDistribution] {}: {}", result.message, result.data.dump());
                    return result.success;
                }) : std::function<bool(const r2r::collab::TaskRequest&)>{});
            scheduler->journal().set_log_dir(pc.tasks.journal_dir);
            if(!pc.tasks.journal_dir.empty())scheduler->enable_replica_recovery(pc.tasks.journal_dir + "/replica-recovery");

            // Endurance (next automatic loading) - ** Only at running time (CLI project load) **.
            // Automatic loading (argv/ place/state recovery) during startup does not write: otherwise, r2r_config.yaml
            // At first, you write yourself down as a "current project" that pollutes the state, covers the user's real load of work.
            // " remembers the project " only if the user has taken the initiative to update project load, after daemon has run.
            if (!startup_phase) {
                write_state(state_path, config_path);
            }

            auto cov = ds->catalog().coverage();
            result["success"] = true;
            result["message"] = "工程已加载: " + config_path;
            result["uuid"] = node_uuid;
            result["tasks"] = task_registry->list_tasks();
            result["coverage"] = cov;
            context->set_project_state(1);
            spdlog::info("[Daemon] 工程加载完成: {} | 原语 {} | 任务 {}",
                         config_path, cov.value("total", 0), task_registry->list_tasks().size());

            // Job Layer: Rebuild as a new project jobs.yaml (old Job is already in reloading in cmd_load_project).
            // Run-time status (enabled overlay, history, crashloop) exists in the daemon status directory by project subfile.
            {
                std::vector<std::string> jerr;
                const std::string jpath = r2r::core::JobManager::jobs_path_for(config_path);
                auto specs = r2r::core::JobManager::parse_yaml(jpath, jerr);
                const std::string sdir = std::filesystem::path(state_file_path()).parent_path().string();
                const std::string spath = sdir + "/jobs_state." +
                    std::to_string(std::hash<std::string>{}(config_path) % 1000000007ULL) + ".json";
                auto lerr = job_manager->load(std::move(specs), spath, r2r::core::JobManager::real_clock());
                jerr.insert(jerr.end(), lerr.begin(), lerr.end());
                result["jobs_file"] = jpath;
                if (!jerr.empty()) result["job_errors"] = jerr;
            }
            return result;
        } catch (const std::exception& e) {
            result["success"] = false;
            result["message"] = std::string("工程加载失败（节点未就绪，请重新加载工程）: ") + e.what();
            spdlog::error("[Daemon] {}", result["message"].get<std::string>());
            return result;
        }
    };
    daemon_server->set_project_load_handler(load_project_content);

    // If there is a project (argv or status file restored) at startup, follow the same load path.
    // Note: manifest/tasks file missing = legal empty state (user unengineered), load_project_content
    // Internal processing, returning to success, so this is not an error. Only config itself has failed to decipher it.
    // success=false is the only way to be able to alert (rather than scary warning) and to be quiet.
    if (have_startup_cfg) {
        auto r = load_project_content(startup_cfg_path, /*force=*/true);
        if (r.value("success", false)) {
            daemon_server->set_current_project(startup_cfg_path);
        } else {
            spdlog::info("[Daemon] 未加载工程，以空态启动。用 `r2r project load <目录>` 挂载工程。");
        }
    }
    // End of start-up phase: Then the load that came in through CLI project load is written_state.
    // This time, the ), which automatically loads the ( at the time of startup, does not write about , to avoid the location configuration contamination of the state.
    if (!have_startup_cfg) context->set_project_state(1); // legal empty project
    startup_phase = false;

    // The exit path of the shutdown command. If you do not register, it will only close the port, keep the process.
    // The response is still success - this was revealed when the three nodes called for "closing all nodes."
    // The same thing as signal_handler does, so Ctrl-C is in line with shutdown.
    daemon_server->set_shutdown_callback([]() {
        spdlog::info("[Daemon] Shutdown command received, exiting main loop");
        g_running.store(false);
        // Not here cancel_all: When the main route exits, the Job layer is suspended in reverse order on a permanent task, before the global detour is cancelled.
        if (g_time_barrier) g_time_barrier->stop();
    });

    if (!workflow_config.empty()) {
        try {
            if (workflow_root.empty()) {
                workflow_root = packaged_runtime ? packaged_runtime->root.string()
                                                 : std::string(R2R_WORKFLOW_SOURCE_ROOT);
            }
            if (!explicit_workflow_python && packaged_runtime) {
                workflow_python = packaged_runtime->interpreters.at(packaged_runtime->default_python).string();
            } else if (!explicit_workflow_python) {
                std::ifstream version(std::filesystem::path(workflow_root) / "VERSION");
                std::string line;
                while (std::getline(version, line)) {
                    if (line.rfind("default_python=", 0) != 0) continue;
                    auto bundled = std::filesystem::path(workflow_root) / "python" / line.substr(15) / "bin/python3";
                    if (std::filesystem::exists(bundled)) workflow_python = bundled.string();
                }
            }
            workflow_service->start(std::filesystem::absolute(workflow_config).string(), workflow_python, workflow_root);
            daemon_server->set_workflow_handler([workflow_service](const std::string& method, const nlohmann::json& params) {
                return workflow_service->request(method, params);
            });
        } catch (const std::exception& e) {
            spdlog::critical("Workflow service startup failed: {}", e.what());
            return 2;
        }
    }

    if (!daemon_server->start()) {
        spdlog::critical("Failed to start DaemonServer");
        return -1;
    }

    job_manager->start_thread();

    // Commencing hardware monitoring threads.
    std::thread hw_monitor_thread(hardware_monitor_thread, context);

    spdlog::info("[Daemon] All services started, entering main loop...");
    spdlog::info("[Daemon] Unix Socket: {}", daemon_config.unix_socket_path);
    spdlog::info("[Daemon] WebSocket: {}:{}", daemon_config.websocket_config.host, daemon_config.websocket_config.port);

    // Main cycle
    while (g_running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    // Cleaning
    if (int sig = g_signal.load()) spdlog::warn("Caught signal {}, shutting down...", sig);
    spdlog::info("[Daemon] Shutting down...");

    // The Job layer stops on a permanent task (each at maximum level of stop_grace_s) in reverse order of the after, then cancels the bottom of the field.
    workflow_service->stop();
    job_manager->shutdown();

    // What was originally done in the signal processing function is moved here (only once on the main route).
    // The barrier has to be stopped: the command line that is blocking in the wait_until / barrier will be connected all the time.
    // If you don't stop, you wait until you wait for the natural overtime (default 30 seconds) before you really quit.
    if (g_scheduler) g_scheduler->cancel_all();
    time_barrier->stop();

    if (hw_monitor_thread.joinable()) hw_monitor_thread.join();
    if (key_rotation_thread.joinable()) key_rotation_thread.join();

    // Call the barrier and then stop daemon: Otherwise the waiting that's still blocked will slow down the command line.
    // The normal path (shutdown command) cannot go to signal_handler, so it has to be repeated here.
    time_barrier->stop();
    daemon_server->stop();
    transport->stop();

    PythonProcessPool::instance().shutdown();

    spdlog::info("[Daemon] Shutdown complete");
    return 0;
}
