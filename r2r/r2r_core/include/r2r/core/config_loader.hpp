#pragma once

#include <string>
#include <vector>
#include <cstdlib>   // getenv
#include <yaml-cpp/yaml.h>
#include <filesystem>
#include <spdlog/spdlog.h>
#include "r2r/types.hpp"
#include "r2r/core/cpu_affinity_policy.hpp"

namespace r2r::core {

struct RuntimeConfig {
    struct {
        std::string manifest_path;
        std::string log_level;
    } node;

    struct {
        std::string interface_ip;
        std::string interface_name;

        r2r::TransportConfig transport;

        struct { int port = 30928; std::string host = "127.0.0.1"; } vis;
    } network;

    r2r::collab::CollabConfig collab;

    // Named Environment: Allows different primitives to run in different Python versions of + venv.
    // name is cited in the primitive spec environment field; daemon is then used as a group for each environment
    // worker of the implementable + venv, which uses the primitive of the statement of the environment.
    struct EnvironmentDef {
        std::string name;               // Environmental name (primitive spec.environment quote)
        std::string python_worker_bin;  // worker Executable Path (e. g. bin/r2r_worker_py311); empty = default
        std::string venv_site;          // The site-packages absolute path of venv determines the PYTHONPATH of worker
        std::string python_home;        // PYTHONHOME for optional worker
        int pool_size = 0;              // >0 fixed; 0 follows the global fixed/dynamic mode
        // A directory of the primitive of the environment. Here's the primitive. daemon is the location of the file.
        // The directory extrapolates the running-time environment. There are primitive_dir keys to use it visibly; none extrapolates as agreed
        // <config_dir>/.../venvs/<name>/primitives/ (agreement better than configuration). Empty = default when agreement fails.
        std::string primitive_dir;
    };

    struct {
        std::vector<std::string> explicit_plugins;
        std::string python_primitive_dir;
        std::string cpp_primitive_dir;
        std::string python_home;
        // Worker Pool Configuration
        std::vector<int> worker_cpu_cores; // Empty uses the daemon launch allocation.
        int worker_pool_size = 0;  // >0 fixes the default bucket; 0 enables demand growth
        int worker_pool_min = 1;   // Minimal number of workingrs
        int worker_pool_max = 16;  // Node-wide cap across all Python environments (1..32)
        int worker_idle_timeout_ms = 60000; // Surplus idle Worker retirement; 0 disables it
        // Removes the upper limit of the post-literate self-eject, and exceeds the time limit of SIGKILL (final KILLED). RPC is not affected by this value.
        int worker_cancel_kill_timeout_ms = 5000;
        // Port data type check strength: strict | warn | off
        std::string type_check = "strict";
        // Project self-defined .msg root directory (<root>/<pkg>/msg/*.msg). default <config_dir>/.../msgs
        std::vector<std::string> msg_dirs;
        // Cyclical capacity (MiB) of SHM streams at the same node. 0 = ShmRingBuffer::kDefaultCapacity (4 MiB).
        // A single frame requires a < ring capacity (recommended to be half); a write() error is thrown in excess. A R2R_SHM_CAPACITY_MB pass to Worker.
        int shm_capacity_mb = 0;
        // @r2r.blob field exceeds this size (KiB) by side, with only reference in frame. 1 = Worker default (1024), 0 = closed.
        // R2R_BLOB_THRESHOLD_KB passed to Worker.
        int blob_threshold_kb = -1;
        struct {
            bool enabled = false;
            size_t max_bytes = 64 * 1024 * 1024;
            size_t max_files = 1024;
            size_t max_peers = 3;
        } primitive_distribution;
        // Named Python environments; an empty list uses the default environment.
        std::vector<EnvironmentDef> environments;
    } extensions;

    struct {
        std::string config_path; // legacy single source
        std::vector<std::string> config_paths; // resolved task files/directories

        /**
         * JSONL session journal directory, resolved relative to the configuration file.
         *
         * An empty value selects memory-only history. The default logs/sessions retains
         * events for inspection after Daemon restarts.
         */
        std::string journal_dir = "logs/sessions";
    } tasks;

    struct {
        // Unix socket path. The configuration is to allow one socket each of the multiple daemon.
        // (Present for multiple nodes E2E); CLI side point R2R_DAEMON_SOCKET at the corresponding node.
        std::string socket_path = "/tmp/r2r_daemon.sock";
        std::vector<int> cpu_cores;
    } daemon;

    struct {
        std::string cluster_secret;
        int token_ttl_seconds;
        std::string ca_cert_path;
        std::string node_cert_path;
        std::string node_key_path;
        // Zenoh RPC ID verification switch, default false.
        // Upon opening, the Envelope RPC (bid/dispatch/signal-deliver/ user's primitive) must be used
        // cluster_secret calculates the HMAC signature, otherwise it is denied. binary frame (blob/file) is at this stage
        // Do not verify (see zenoh_transport.cpp on_rpc_query)
        bool require_auth = false;

        // The CA Key System -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
        // Node role: ca= key issuer, node= common node (to ca_uuid key). Default node.
        std::string role = "node";
        // node side points to uuid at the CA node (the kid change is the key when the CA is found on the heartbeat). Empty = automatically recognizes
        // The role=ca node of the heartbeat.
        std::string ca_uuid;

        // The load is encrypted -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
        // Except for finding (heart beating) and key (__key_request__), the remaining Zenoh flows do AES-256-GCM.
        // Default false is backward compatible. true is required to have a key issued by CA and this node is received, otherwise it cannot be communicated.
        bool encrypt = false;

        // Local access rights (socket/WS) -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
        // The management command defaults to require the current user 's token, CLI and SDK to read automatically by Socket.
        bool local_auth = true;

        // The CA key automatically rotates -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
        // Read only role=ca. CA background timers every intelval_s seconds issue
        // node found kid changes by heart rate automatically taking new keys (the rotation window keeps the latest 3 in constant traffic).
        // Default level: not worthy of manual `r2r key issue`. interval should not be too short.
        // Otherwise, the node will be caught by the prune before the new key is taken - the smallest of which will be caught in the 60s.
        bool key_rotation_enabled = false;
        int key_rotation_interval_s = 3600;
    } security;

    struct {
        bool enabled;
        std::string ntp_server;
        int sync_interval_s;
        int request_timeout_ms;
    } time_sync;

    /**
     * Resolve configuration paths independently of the process working directory.
     *
     * Empty and absolute paths are preserved. A leading ${R2R_ROOT} expands using
     * the environment, falling back to base_dir. Other relative paths are resolved
     * against the configuration file directory.
     */
    static std::string resolve_path(const std::string& raw,
                                    const std::filesystem::path& base_dir) {
        if (raw.empty()) return raw;

        // ${R2R_ROOT} prefix expansion: facilitate re-direction of entire trees with environmental variables in deployment
        const std::string kRootVar = "${R2R_ROOT}";
        std::string value = raw;
        if (value.rfind(kRootVar, 0) == 0) {
            const char* root_env = std::getenv("R2R_ROOT");
            std::filesystem::path root = root_env ? std::filesystem::path(root_env) : base_dir;
            std::string rest = value.substr(kRootVar.size());
            while (!rest.empty() && (rest.front() == '/' || rest.front() == '\\')) {
                rest.erase(rest.begin());
            }
            return std::filesystem::weakly_canonical(root / rest).string();
        }

        std::filesystem::path p(value);
        if (p.is_absolute()) {
            return std::filesystem::weakly_canonical(p).string();
        }

        // weakly_canonical does not require a path to exist. It can be used safely for an output path.
        return std::filesystem::weakly_canonical(base_dir / p).string();
    }

    static std::vector<int> read_cpu_cores(const YAML::Node& node, const std::string& field) {
        if (!node.IsDefined()) return {};
        const auto message = field + " must be an array of distinct integer CPU IDs in 0..1023";
        if (!node.IsSequence()) throw CpuAffinityConfigError(message);
        nlohmann::json values = nlohmann::json::array();
        for (const auto& item : node) {
            if (!item.IsScalar() || item.Tag() == "!" || item.Tag() == "tag:yaml.org,2002:str")
                throw CpuAffinityConfigError(message);
            try { values.push_back(item.as<int>()); }
            catch (const YAML::Exception&) { throw CpuAffinityConfigError(message); }
        }
        try { return CpuAffinityPolicy::parse({{"cpu_cores", values}}).cores; }
        catch (const std::invalid_argument&) { throw CpuAffinityConfigError(message); }
    }

    static RuntimeConfig load(const std::string& path) {
        if (!std::filesystem::exists(path)) {
            throw std::runtime_error("Config file not found: " + path);
        }

        // All relative paths are based on the directory where the profile is located
        std::filesystem::path config_dir =
            std::filesystem::weakly_canonical(std::filesystem::absolute(path)).parent_path();

        YAML::Node config;
        try {
            config = YAML::LoadFile(path);
        } catch (const std::exception& e) {
            throw std::runtime_error("Failed to parse config file: " + std::string(e.what()));
        }

        RuntimeConfig rc;

        // Node
        // The default value is relative to the directory where the profile is located (manifest is usually the same directory as the configuration).
        // Default manifest = default.yaml (empty capacity), does not point to any specific organic type.
        if (config["node"]) {
            rc.node.manifest_path = resolve_path(
                config["node"]["manifest_path"].as<std::string>("default.yaml"), config_dir);
            rc.node.log_level = config["node"]["log_level"].as<std::string>("info");
        } else {
            rc.node.manifest_path = resolve_path("default.yaml", config_dir);
            rc.node.log_level = "info";
        }

        // Network
        if (config["network"]) {
            auto net = config["network"];
            rc.network.interface_ip = net["interface_ip"].as<std::string>("0.0.0.0");

            if (net["interface_name"]) {
                rc.network.interface_name = net["interface_name"].as<std::string>();
            }

            // Zenoh Configuration Parsing
            if (net["zenoh"]) {
                if (net["zenoh"]["mode"]) {
                    rc.network.transport.zenoh_mode = net["zenoh"]["mode"].as<std::string>();
                }
                if (net["zenoh"]["connect"]) {
                    for (const auto& ep : net["zenoh"]["connect"]) {
                        rc.network.transport.zenoh_endpoints.push_back(ep.as<std::string>());
                    }
                }
                // Visible listening endpoints (for multiple card forwarding nodes) can be found in TransportConfig::zenoh_listen.
                if (net["zenoh"]["listen"]) {
                    const auto& ls = net["zenoh"]["listen"];
                    if (ls.IsSequence())
                        for (const auto& ep : ls) rc.network.transport.zenoh_listen.push_back(ep.as<std::string>());
                    else if (ls.IsScalar())
                        rc.network.transport.zenoh_listen.push_back(ls.as<std::string>());
                }
                // Listen port configuration: running multiple daemon (multi-node E2E)
                // The death of the port will fail the second daemon bind
                if (net["zenoh"]["listen_port"]) {
                    rc.network.transport.zenoh_listen_port =
                        net["zenoh"]["listen_port"].as<int>(7447);
                }
                rc.network.transport.zenoh_link_lease_ms =
                    net["zenoh"]["link_lease_ms"].as<int>(3000);
                // [Moved] bidding_window_ms removed from here
            } else {
                rc.network.transport.zenoh_mode = "peer";
            }

            if (rc.network.transport.zenoh_mode != "peer" && rc.network.transport.zenoh_mode != "client")
                throw std::invalid_argument("network.zenoh.mode must be peer or client; deploy zenohd separately for router mode");
            if (rc.network.transport.zenoh_mode == "client" && rc.network.transport.zenoh_endpoints.empty())
                throw std::invalid_argument("network.zenoh.connect must contain an endpoint in client mode");
            if (rc.network.transport.zenoh_link_lease_ms < 1000 || rc.network.transport.zenoh_link_lease_ms > 60000)
                throw std::invalid_argument("network.zenoh.link_lease_ms must be 1000..60000");
            if (auto monitor = net["link_monitor"]) {
                rc.network.transport.link_monitor_enabled = monitor["enabled"].as<bool>(true);
                rc.network.transport.link_probe_interval_ms = monitor["interval_ms"].as<int>(5000);
                rc.network.transport.link_probe_timeout_ms = monitor["timeout_ms"].as<int>(300);
            }
            if (auto transfer = net["file_transfer"])
                rc.network.transport.file_transfer_window = transfer["window"].as<int>(1);
            const auto& transport_options = rc.network.transport;
            if (transport_options.link_probe_interval_ms < 1000 || transport_options.link_probe_interval_ms > 300000 ||
                transport_options.link_probe_timeout_ms < 50 || transport_options.link_probe_timeout_ms > 2000 ||
                transport_options.link_probe_timeout_ms >= transport_options.link_probe_interval_ms ||
                transport_options.file_transfer_window < 1 || transport_options.file_transfer_window > 8)
                throw std::invalid_argument("network: interval_ms must be 1000..300000, timeout_ms 50..2000 and below interval_ms, file_transfer.window 1..8");

            if (net["visualization"]) {
                rc.network.vis.port = net["visualization"]["port"].as<int>(30928);
                rc.network.vis.host = net["visualization"]["host"].as<std::string>("127.0.0.1");
                if (rc.network.vis.host.empty())
                    throw std::invalid_argument("network.visualization.host must be a nonempty bind address");
            }
        }

        // Collab
        if (config["collaboration"]) {
            auto col = config["collaboration"];
            if (col["stsa_weights"]) {
                auto w = col["stsa_weights"];
                rc.collab.weights.alpha = w["latency"].as<double>(0.3);
                rc.collab.weights.beta = w["energy"].as<double>(0.2);
                rc.collab.weights.gamma = w["semantic"].as<double>(0.2);
                rc.collab.weights.delta = w["mobility"].as<double>(0.2);
                rc.collab.weights.epsilon = w["reliability"].as<double>(0.1);
            }
            if (col["safety"]) {
                rc.collab.min_battery_soc = col["safety"]["min_battery_soc"].as<double>(0.15);
            }
            if (col["silent_threshold"]) {
                rc.collab.silent_score_threshold = col["silent_threshold"].as<double>();
            }
            // [New] Parse bidding_window_ms here
            if (col["bidding_window_ms"]) {
                rc.collab.bidding_window_ms = col["bidding_window_ms"].as<int>();
            }
        }

        // Extensions
        if (config["extensions"]) {
            auto ext = config["extensions"];
            if (ext["plugins"]) {
                for (const auto& p : ext["plugins"]) {
                    rc.extensions.explicit_plugins.push_back(p.as<std::string>());
                }
            }
            rc.extensions.python_primitive_dir = resolve_path(
                ext["python_primitive_dir"].as<std::string>("../primitives/python"), config_dir);
            rc.extensions.cpp_primitive_dir = resolve_path(
                ext["cpp_primitive_dir"].as<std::string>("../primitives/cpp"), config_dir);
            if (ext["python_home"]) {
                rc.extensions.python_home = resolve_path(ext["python_home"].as<std::string>(), config_dir);
            }
            if (auto distribution = ext["primitive_distribution"]) {
                if (!distribution.IsMap()) throw std::invalid_argument("extensions.primitive_distribution must be a mapping");
                auto& options = rc.extensions.primitive_distribution;
                if (distribution["enabled"]) options.enabled = distribution["enabled"].as<bool>();
                auto limit = [&](const char* key, size_t fallback, size_t maximum) {
                    if (!distribution[key]) return fallback;
                    const auto value = distribution[key].as<int64_t>();
                    if (value <= 0 || static_cast<uint64_t>(value) > maximum)
                        throw std::invalid_argument(std::string("Invalid primitive_distribution.") + key);
                    return static_cast<size_t>(value);
                };
                options.max_bytes = limit("max_bytes", options.max_bytes, 256 * 1024 * 1024);
                options.max_files = limit("max_files", options.max_files, 4096);
                options.max_peers = limit("max_peers", options.max_peers, 8);
            }
            rc.extensions.worker_cpu_cores = read_cpu_cores(ext["worker_cpu_cores"], "extensions.worker_cpu_cores");
            // Worker Pool Configuration
            if (ext["worker_pool_size"]) {
                rc.extensions.worker_pool_size = ext["worker_pool_size"].as<int>(0);
            }
            if (ext["worker_pool_min"]) {
                rc.extensions.worker_pool_min = ext["worker_pool_min"].as<int>(1);
            }
            if (ext["worker_pool_max"]) {
                rc.extensions.worker_pool_max = ext["worker_pool_max"].as<int>(16);
            }
            if (ext["worker_idle_timeout_ms"]) {
                rc.extensions.worker_idle_timeout_ms = ext["worker_idle_timeout_ms"].as<int>(60000);
            }
            if (rc.extensions.worker_pool_min < 1 || rc.extensions.worker_pool_max > 32 ||
                rc.extensions.worker_pool_max < rc.extensions.worker_pool_min ||
                rc.extensions.worker_idle_timeout_ms < 0)
                throw std::invalid_argument("Invalid Worker min/max/idle timeout (1 <= min <= max <= 32)");
            if (ext["worker_cancel_kill_timeout_ms"]) {
                rc.extensions.worker_cancel_kill_timeout_ms = ext["worker_cancel_kill_timeout_ms"].as<int>(5000);
            }
            if (ext["type_check"]) {
                rc.extensions.type_check = ext["type_check"].as<std::string>("strict");
            }
            if (ext["blob_threshold_kb"]) {
                rc.extensions.blob_threshold_kb = ext["blob_threshold_kb"].as<int>(-1);
            }
            if (ext["shm_capacity_mb"]) {
                rc.extensions.shm_capacity_mb = ext["shm_capacity_mb"].as<int>(0);
            }
            if (ext["msg_dirs"] && ext["msg_dirs"].IsSequence()) {
                for (const auto& d : ext["msg_dirs"])
                    rc.extensions.msg_dirs.push_back(resolve_path(d.as<std::string>(), config_dir));
            }
            // Name environment. Without this key, the list is empty Only default environment, zero new behaviour.
            if (ext["environments"] && ext["environments"].IsSequence()) {
                for (const auto& e : ext["environments"]) {
                    EnvironmentDef env;
                    env.name = e["name"] ? e["name"].as<std::string>("") : "";
                    if (env.name.empty()) {
                        spdlog::warn("[Config] environments 项缺少 name，跳过");
                        continue;
                    }
                    if (e["python_worker_bin"])
                        env.python_worker_bin = resolve_path(
                            e["python_worker_bin"].as<std::string>(), config_dir);
                    if (e["venv_site"])
                        env.venv_site = resolve_path(e["venv_site"].as<std::string>(), config_dir);
                    if (e["python_home"])
                        env.python_home = resolve_path(e["python_home"].as<std::string>(), config_dir);
                    env.pool_size = e["pool_size"] ? e["pool_size"].as<int>(0) : 0;

                    // Catalogue of primitive. Visible primitive_dir priority;
                    // Otherwise extrapolate <config_dir>/../venvs/<name>/primitives/ as agreed.
                    if (e["primitive_dir"]) {
                        env.primitive_dir = resolve_path(e["primitive_dir"].as<std::string>(), config_dir);
                    } else {
                        env.primitive_dir = resolve_path("../venvs/" + env.name + "/primitives", config_dir);
                    }

                    // The executable does not exist warn and does not appear in the list (lets process pools see only the available environment).
                    if (!env.python_worker_bin.empty() &&
                        !std::filesystem::exists(env.python_worker_bin)) {
                        spdlog::warn("[Config] 环境 '{}' 的 worker 可执行体不存在，跳过该环境: {}",
                                     env.name, env.python_worker_bin);
                        continue;
                    }
                    // venv does not exist but only as a whistle-blower (the import period is a real failure), and it is not blocked.
                    if (!env.venv_site.empty() && !std::filesystem::exists(env.venv_site)) {
                        spdlog::warn("[Config] 环境 '{}' 的 venv site-packages 不存在（import 期会失败）: {}",
                                     env.name, env.venv_site);
                    }
                    // The list of primitives does not exist but merely warns (possibly not env create) and is not blocked.
                    if (!env.primitive_dir.empty() && !std::filesystem::exists(env.primitive_dir)) {
                        spdlog::warn("[Config] 环境 '{}' 的原语目录不存在（该环境暂无原语可路由）: {}",
                                     env.name, env.primitive_dir);
                    }
                    spdlog::info("[Config] 命名环境 '{}': worker={} venv={} primitive_dir={} pool_size={}",
                                 env.name, env.python_worker_bin, env.venv_site,
                                 env.primitive_dir, env.pool_size);
                    rc.extensions.environments.push_back(std::move(env));
                }
            }
        } else {
            rc.extensions.python_primitive_dir = resolve_path("../primitives/python", config_dir);
            rc.extensions.cpp_primitive_dir = resolve_path("../primitives/cpp", config_dir);
        }

        // A project may register many tasks, in one file or separate files.
        if (config["tasks"] && config["tasks"]["config_paths"]) {
            if(config["tasks"]["config_path"])throw std::runtime_error("use tasks.config_path or config_paths, not both");
            const auto paths=config["tasks"]["config_paths"];
            if(!paths.IsSequence() || paths.size()==0)throw std::runtime_error("tasks.config_paths must be a nonempty list");
            for(const auto& item:paths)rc.tasks.config_paths.push_back(resolve_path(item.as<std::string>(),config_dir));
            rc.tasks.config_path=rc.tasks.config_paths.front();
        } else {
            const auto value=config["tasks"] && config["tasks"]["config_path"]
                ?config["tasks"]["config_path"].as<std::string>():std::string("tasks.yaml");
            rc.tasks.config_path=resolve_path(value,config_dir);
            rc.tasks.config_paths={rc.tasks.config_path};
        }

        // A session log directory. A visible blank string closes the descent --
        // It is a legitimate option (e.g. a read-only file system) and therefore does not force a return to the default value.
        if (config["tasks"] && config["tasks"]["journal_dir"]) {
            std::string raw = config["tasks"]["journal_dir"].as<std::string>();
            rc.tasks.journal_dir = raw.empty() ? "" : resolve_path(raw, config_dir);
        } else {
            rc.tasks.journal_dir = resolve_path("logs/sessions", config_dir);
        }

        // Daemon
        // socket path ** without resolve_path**: It's a socket, not a file in a warehouse.
        // Always play /tmp, which solves the problem by sorting the profile directory.
        if (config["daemon"] && config["daemon"]["socket_path"]) {
            rc.daemon.socket_path = config["daemon"]["socket_path"].as<std::string>();
        }

        if (config["daemon"])
            rc.daemon.cpu_cores = read_cpu_cores(config["daemon"]["cpu_cores"], "daemon.cpu_cores");

        // Security
        if (config["security"]) {
            rc.security.cluster_secret = config["security"]["cluster_secret"].as<std::string>("r2r_default_secret");
            rc.security.token_ttl_seconds = config["security"]["token_ttl_seconds"].as<int>(3600);
            rc.security.ca_cert_path = resolve_path(
                config["security"]["ca_cert"].as<std::string>("../certs/ca.crt"), config_dir);
            rc.security.node_cert_path = resolve_path(
                config["security"]["node_cert"].as<std::string>("../certs/node.crt"), config_dir);
            rc.security.node_key_path = resolve_path(
                config["security"]["node_key"].as<std::string>("../certs/node.key"), config_dir);
            rc.security.require_auth = config["security"]["require_auth"].as<bool>(false);
            rc.security.role = config["security"]["role"].as<std::string>("node");
            rc.security.ca_uuid = config["security"]["ca_uuid"].as<std::string>("");
            rc.security.encrypt = config["security"]["encrypt"].as<bool>(false);
            rc.security.local_auth = config["security"]["local_auth"].as<bool>(true);
            rc.security.key_rotation_enabled = config["security"]["key_rotation_enabled"].as<bool>(false);
            rc.security.key_rotation_interval_s = config["security"]["key_rotation_interval_s"].as<int>(3600);
        } else {
            rc.security.cluster_secret = "r2r_default_secret";
            rc.security.token_ttl_seconds = 3600;
            rc.security.ca_cert_path = resolve_path("../certs/ca.crt", config_dir);
            rc.security.node_cert_path = resolve_path("../certs/node.crt", config_dir);
            rc.security.node_key_path = resolve_path("../certs/node.key", config_dir);
            rc.security.require_auth = false;
            rc.security.role = "node";
            rc.security.encrypt = false;
            rc.security.local_auth = true;
        }

        if (config["time_sync"]) {
            rc.time_sync.enabled = config["time_sync"]["enabled"].as<bool>(true);
            rc.time_sync.ntp_server = config["time_sync"]["ntp_server"].as<std::string>("pool.ntp.org");
            rc.time_sync.sync_interval_s = config["time_sync"]["sync_interval_s"].as<int>(60);
            rc.time_sync.request_timeout_ms = config["time_sync"]["request_timeout_ms"].as<int>(1000);
        } else {
            rc.time_sync.enabled = false;
            rc.time_sync.ntp_server = "pool.ntp.org";
            rc.time_sync.sync_interval_s = 60;
            rc.time_sync.request_timeout_ms = 1000;
        }

        // Print the absolute path after the resolution. The path class problem is almost all in " that reads A, actually B".
        // Starts by putting the conclusions out of the grep configuration Quest process.
        spdlog::info("[Config] Loaded: {}", std::filesystem::weakly_canonical(
                                                std::filesystem::absolute(path)).string());
        spdlog::info("[Config]   base dir            = {}", config_dir.string());
        spdlog::info("[Config]   manifest_path       = {}", rc.node.manifest_path);
        for(const auto& path:rc.tasks.config_paths)spdlog::info("[Config]   task source         = {}",path);
        spdlog::info("[Config]   python_primitive_dir= {}", rc.extensions.python_primitive_dir);
        spdlog::info("[Config]   cpp_primitive_dir   = {}", rc.extensions.cpp_primitive_dir);

        // manifest/tasks lacks a = legal vacuum (user does not have the capability of engineering /), down to info, which is not scary.
        // The true mismatch is still warn. If "Primitive not found" turns up, look back here.
        if (!std::filesystem::exists(rc.node.manifest_path)) {
            spdlog::info("[Config] 未找到 manifest（空态）: {}", rc.node.manifest_path);
        }
        if (!std::filesystem::exists(rc.tasks.config_path)) {
            spdlog::info("[Config] 未找到 tasks（空态，无任务）: {}", rc.tasks.config_path);
        }
        // Project Custom .msg: As agreed at <config_dir>/../msgs (at the same level as primitives) when not profiled
        if (rc.extensions.msg_dirs.empty()) {
            auto conv = resolve_path("../msgs", config_dir);
            if (std::filesystem::is_directory(conv)) rc.extensions.msg_dirs.push_back(conv);
        }
        if (!rc.extensions.python_primitive_dir.empty() &&
            !std::filesystem::exists(rc.extensions.python_primitive_dir)) {
            spdlog::warn("[Config] python_primitive_dir 不存在: {}",
                         rc.extensions.python_primitive_dir);
        }

        return rc;
    }
};

} // namespace r2r::core
