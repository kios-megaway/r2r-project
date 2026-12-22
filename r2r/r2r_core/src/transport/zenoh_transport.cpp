#include "r2r/hardware/resource_telemetry.hpp"
#include "r2r/transport/zenoh_transport.hpp"
#include "r2r/core/rpc_execution.hpp"
#include <chrono>
#include <iostream>
#include <future>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <variant>
#include <algorithm>
#include <openssl/sha.h>
#include <iomanip>
#include <sstream>
#include <ctime>
#include "r2r/core/crypto.hpp"
#include "r2r/core/capture_wire.hpp"

// [ fixes ] Removes zenoh_concrete.h to prevent redefinition errors
// Zenoh numeric values are usually included indirectly in zenoh.h via zenohc.hxx

namespace r2r::transport {

namespace z = zenoh;

// SHA256 Calculating Assistive Functions
static std::string compute_sha256(const uint8_t* data, size_t len) {
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(data, len, hash);

    std::ostringstream oss;
    for (int i = 0; i < SHA256_DIGEST_LENGTH; i++) {
        oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
    }
    return oss.str();
}


// Base64 Encoding Function (for blob transfer)
static std::string base64_encode(const unsigned char* data, size_t len) {
    static const char* base64_chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz"
        "0123456789+/";

    std::string ret;
    int i = 0;
    unsigned char char_array_3[3];
    unsigned char char_array_4[4];

    while (len--) {
        char_array_3[i++] = *(data++);
        if (i == 3) {
            char_array_4[0] = (char_array_3[0] & 0xfc) >> 2;
            char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
            char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);
            char_array_4[3] = char_array_3[2] & 0x3f;

            for(i = 0; i < 4; i++)
                ret += base64_chars[char_array_4[i]];
            i = 0;
        }
    }

    if (i) {
        for(int j = i; j < 3; j++)
            char_array_3[j] = '\0';

        char_array_4[0] = (char_array_3[0] & 0xfc) >> 2;
        char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
        char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);

        for (int j = 0; j < i + 1; j++)
            ret += base64_chars[char_array_4[j]];

        while(i++ < 3)
            ret += '=';
    }

    return ret;
}

// Base64 decode function
static std::vector<uint8_t> base64_decode(const std::string& encoded_string) {
    static const std::string base64_chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz"
        "0123456789+/";

    size_t in_len = encoded_string.size();
    int i = 0;
    int in_ = 0;
    unsigned char char_array_4[4], char_array_3[3];
    std::vector<uint8_t> ret;

    while (in_len-- && (encoded_string[in_] != '=') &&
           (isalnum(encoded_string[in_]) || (encoded_string[in_] == '+') || (encoded_string[in_] == '/'))) {
        char_array_4[i++] = encoded_string[in_]; in_++;
        if (i == 4) {
            for (i = 0; i < 4; i++)
                char_array_4[i] = base64_chars.find(char_array_4[i]);

            char_array_3[0] = (char_array_4[0] << 2) + ((char_array_4[1] & 0x30) >> 4);
            char_array_3[1] = ((char_array_4[1] & 0xf) << 4) + ((char_array_4[2] & 0x3c) >> 2);
            char_array_3[2] = ((char_array_4[2] & 0x3) << 6) + char_array_4[3];

            for (i = 0; i < 3; i++)
                ret.push_back(char_array_3[i]);
            i = 0;
        }
    }

    if (i) {
        for (int j = i; j < 4; j++)
            char_array_4[j] = 0;

        for (int j = 0; j < 4; j++)
            char_array_4[j] = base64_chars.find(char_array_4[j]);

        char_array_3[0] = (char_array_4[0] << 2) + ((char_array_4[1] & 0x30) >> 4);
        char_array_3[1] = ((char_array_4[1] & 0xf) << 4) + ((char_array_4[2] & 0x3c) >> 2);

        for (int j = 0; j < i - 1; j++)
            ret.push_back(char_array_3[j]);
    }

    return ret;
}

// The [ modified ] tectonic function added listen_ip parameters to force binding of webcards
ZenohTransport::ZenohTransport(const std::string& mode,
                               const std::vector<std::string>& endpoints,
                               const std::string& listen_ip,  // Add <--- parameters
                               const std::string& local_uuid,
                               int bidding_window_ms,
                               std::shared_ptr<r2r::core::R2RContext> ctx,
                               int listen_port,
                               const std::vector<std::string>& listen_endpoints,
                               const TransportConfig& options)
    : local_uuid_(local_uuid),
      local_ip_(listen_ip),           // <--- Initialize local IP
      bidding_window_ms_(bidding_window_ms),
      context_(ctx) {

    network_options_ = options;
    mode_ = mode;
    connect_endpoints_ = endpoints;
    if (mode != "peer" && mode != "client")
        throw std::invalid_argument("Zenoh mode must be peer or client; use an external zenohd for router mode");
    if (options.file_transfer_window < 1 || options.file_transfer_window > 8 ||
        options.link_probe_interval_ms < 1000 || options.link_probe_interval_ms > 300000 ||
        options.link_probe_timeout_ms < 50 || options.link_probe_timeout_ms > 2000 ||
        options.link_probe_timeout_ms >= options.link_probe_interval_ms)
        throw std::invalid_argument("Invalid network probe interval, timeout or file transfer window");
    if (options.zenoh_link_lease_ms < 1000 || options.zenoh_link_lease_ms > 60000)
        throw std::invalid_argument("Zenoh link lease must be 1000..60000 ms");
    z::Config config;
    if (!config.insert_json("transport/link/tx/lease", std::to_string(options.zenoh_link_lease_ms).c_str()))
        throw std::runtime_error("Cannot configure Zenoh link lease");

    // 1. Set Zenoh Mode
    if (mode == "client") {
        config.insert_json("mode", "\"client\"");
    } else {
        config.insert_json("mode", "\"peer\"");
    }

    // An embedded runtime is deliberately single-node. A loopback listener
    // alone does NOT disable Zenoh multicast scouting: it can still discover
    // the host daemon and accidentally auction work to a different owner.
    // Opt-in only; ordinary multi-node R2R discovery keeps its current behavior.
    if (const char* isolated = std::getenv("R2R_ZENOH_ISOLATED");
        isolated && std::string(isolated) == "1") {
        if (!endpoints.empty()) {
            throw std::runtime_error("Isolated Zenoh cannot have remote connect endpoints");
        }
        if (!config.insert_json("scouting/multicast/enabled", "false") ||
            !config.insert_json("scouting/gossip/enabled", "false") ||
            !config.insert_json("scouting/delay", "0")) {
            throw std::runtime_error("Cannot disable embedded Zenoh discovery");
        }
        spdlog::info("[Zenoh] Embedded isolation enabled; multicast and gossip discovery disabled");
    }

    // 2. [ Key Fix ] Set up listening endpoints and bind them to specified card IP
    // Solve the problem of not finding neighbors in a multi-net environment (e.g. Docker/WiFi at the same time).
    if (!listen_endpoints.empty()) {
        // Visible multi-end listening (network.zenoh.listen): one for each gateway at the multi-net forward node.
        // Naked IP supplements tcp/ prefixes with listen_port. local_ip_ remains unchanged and still reports its heart rate.
        std::string eps = "[";
        for (size_t i = 0; i < listen_endpoints.size(); ++i) {
            std::string ep = listen_endpoints[i];
            if (ep.find('/') == std::string::npos) ep = "tcp/" + ep + ":" + std::to_string(listen_port);
            listen_endpoints_.push_back(ep);
            eps += (i ? ",\"" : "\"") + ep + "\"";
        }
        eps += "]";
        config.insert_json("listen/endpoints", eps.c_str());
        spdlog::info("[Zenoh] Listening on {}", eps);
    } else if (!local_ip_.empty() && local_ip_ != "auto") {
        // Port default 7447, configurable: multiple daemon runs with the same machine (multinode E2E)
        // The death of the port will fail the second daemon bind
        std::string listen_cfg =
            "[\"tcp/" + local_ip_ + ":" + std::to_string(listen_port) + "\"]";
        listen_endpoints_.push_back("tcp/" + local_ip_ + ":" + std::to_string(listen_port));
        config.insert_json("listen/endpoints", listen_cfg.c_str());
        spdlog::info("[Zenoh] Binding to {}:{}", local_ip_, listen_port);
    } else {
        // If IP is not provided, Zenoh automatically selects (which may be wrong) and ip displays may not be correct
        if (local_ip_.empty()) local_ip_ = "auto";
        spdlog::warn("[Zenoh] No specific interface IP provided. Auto-discovery might fail if multiple interfaces exist.");
    }

    // 3. Establishment of Connect Endpoints
    if (!endpoints.empty()) {
        std::string eps = "[";
        for (size_t i = 0; i < endpoints.size(); ++i) {
            eps += "\"" + endpoints[i] + "\"";
            if (i < endpoints.size() - 1) eps += ",";
        }
        eps += "]";
        config.insert_json("connect/endpoints", eps.c_str());
    }

    // Returns the exit suspense in the direction. Build in the tectonic function: it uses the initialised memory
    // local_uuid_ generates blob id, which cannot rely on the order of initialization of the members.
    blob_outbox_ = std::make_unique<BlobOutbox>(local_uuid_);

    // Stream file transfer register: TTL 300s (transmittal bottom recycling) and capped 1024.
    file_registry_ = std::make_unique<FileTransferRegistry>(local_uuid_);

    try {
        auto session_var = z::open(std::move(config));
        session_ = std::make_unique<z::Session>(z::expect(std::move(session_var)));
        spdlog::info("[Zenoh] Session opened. UUID: {} (Mode: {})", local_uuid_, mode);
    } catch (const z::ErrorMessage& e) {
        spdlog::critical("[Zenoh] Failed to open session: {}", std::string(e.as_string_view()));
        throw std::runtime_error("Zenoh Open Failed");
    }
}

ZenohTransport::~ZenohTransport() {
    stop();
}

void ZenohTransport::start() {
    if (running_) return;
    running_ = true;

    if (!session_) return;

    try {
        // --- L1: Heartbeat ---
        std::string hb_key = "r2r/nodes/" + local_uuid_ + "/status";

        auto pub_var = session_->declare_publisher(hb_key);
        heartbeat_pub_ = std::make_unique<z::Publisher>(z::expect(std::move(pub_var)));

        auto sub_var = session_->declare_subscriber(
            "r2r/nodes/*/status",
            [this](const z::Sample& sample) { this->on_heartbeat(sample); }
        );
        heartbeat_sub_ = std::make_unique<z::Subscriber>(z::expect(std::move(sub_var)));

        // --- L3: RPC ---
        user_rpc_executor_ = std::make_unique<r2r::core::BoundedExecutor>(4, 16);
        control_rpc_executor_ = std::make_unique<r2r::core::BoundedExecutor>(2, 64);
        data_rpc_executor_ = std::make_unique<r2r::core::BoundedExecutor>(2, 16);
        std::string rpc_key = "r2r/rpc/" + local_uuid_ + "/**";
        auto queryable_var = session_->declare_queryable(
            rpc_key,
            [this](const z::Query& query) { this->enqueue_rpc_query(query); }
        );
        rpc_queryable_ = std::make_unique<z::Queryable>(z::expect(std::move(queryable_var)));

        // --- Signal ---
        auto sig_pub_var = session_->declare_publisher("r2r/signals");
        signal_pub_ = std::make_unique<z::Publisher>(z::expect(std::move(sig_pub_var)));

        auto sig_sub_var = session_->declare_subscriber(
            "r2r/signals",
            [this](const z::Sample& sample) { this->on_signal(sample); }
        );
        signal_sub_ = std::make_unique<z::Subscriber>(z::expect(std::move(sig_sub_var)));

        // --- Primitive Log (real-time log channel for probe) ---
        // worker was sent through emit_log to r2r/task/log/{session}/{step}, here with the subscription.
        // log_callback_ does not have a on_primitive_log direct return, so subscription statements are secure.
        auto log_sub_var = session_->declare_subscriber(
            "r2r/task/log/**",
            [this](const z::Sample& sample) { this->on_primitive_log(sample); }
        );
        log_sub_ = std::make_unique<z::Subscriber>(z::expect(std::move(log_sub_var)));

        heartbeat_thread_ = std::thread(&ZenohTransport::heartbeat_loop, this);
        if (network_options_.link_monitor_enabled)
            link_monitor_thread_ = std::thread(&ZenohTransport::link_monitor_loop, this);
        spdlog::info("[Zenoh] Services declared. Bidding Window: {}ms", bidding_window_ms_);

    } catch (const z::ErrorMessage& e) {
        spdlog::error("[Zenoh] Start failed: {}", std::string(e.as_string_view()));
    }
}

void ZenohTransport::stop() {
    running_ = false;
    monitor_changed_.notify_all();
    if (link_monitor_thread_.joinable()) link_monitor_thread_.join();
    if (heartbeat_thread_.joinable()) heartbeat_thread_.join();

    // Stop callbacks first; owned query clones remain valid while workers drain.
    rpc_queryable_.reset();
    if (user_rpc_executor_) user_rpc_executor_->stop();
    if (control_rpc_executor_) control_rpc_executor_->stop();
    if (data_rpc_executor_) data_rpc_executor_->stop();
    user_rpc_executor_.reset();
    control_rpc_executor_.reset();
    data_rpc_executor_.reset();
    log_sub_.reset();
    heartbeat_pub_.reset();
    heartbeat_sub_.reset();
    rpc_queryable_.reset();
    signal_pub_.reset();
    signal_sub_.reset();

    {
        std::lock_guard<std::mutex> lock(subs_mutex_);
        stream_subs_.clear();
    }

    session_.reset();
    spdlog::info("[Zenoh] Transport stopped.");
}

void ZenohTransport::update_local_state(const ResourceStatus& res, const Pose3D& pose) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    local_res_ = res;
    local_pose_ = pose;
}

void ZenohTransport::heartbeat_loop() {
    while (running_) {
        try {
            nlohmann::json j;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                j["uuid"] = local_uuid_;
                j["ip"]   = local_ip_;
                j["network_protocol"] = 1;
                j["ts"]   = context_->time().get_time_us();
                j["ntp"]  = context_->time().is_ntp_synced();
                // Heartbeats must use the current monitor sample, not the old
                // broadcast_state snapshot (daemon does not periodically call it).
                const auto resource = context_->get_resource_status();
                j["ready"] = context_->project_ready();
                j["starting"] = context_->project_starting();
                j["resources"] = r2r::hardware::resource_telemetry_json(resource);
                j["bat"] = resource.battery_soc;
                j["bat_known"] = resource.battery_soc_known();
                j["pos"]  = {local_pose_.position.x(), local_pose_.position.y(), local_pose_.position.z()};
                // Node Group Tabs: Broadcast along the heartbeat for auction candidate filters at other nodes.
                // Space is omitted to accommodate the old nodes (the gap resolution is empty groups).
                const auto& grps = context_->manifest().groups;
                if (!grps.empty()) j["grp"] = grps;
                // Robotic model: if not stated, omitted (compatible with old nodes).
                const auto& robot = context_->manifest().robot;
                if (!robot.vendor.empty()) j["rv"] = robot.vendor;
                if (!robot.product.empty()) j["rp"] = robot.product;
                const auto& rname = context_->manifest().robot_name;
                if (!rname.empty()) j["rn"] = rname;
                // CA Key System: CA Radio ROLE=ca + Current kid (epoch). Node found CA kid
                // Change triggers the key (rotational transtask). Non CA does not issue role/kid.
                if (context_->config().role == "ca") {
                    j["role"] = "ca";
                    j["kid"] = context_->keys().current_key_id();
                }
            }
            if (heartbeat_pub_) {
                std::string body = j.dump();
                heartbeat_pub_->put(body);
            }
        } catch (...) {}
        // Cardiac / discovery cycle 500ms. Previously, 100ms(10Hz) had a high return cost of O(N2) under a large cluster.
        // (each heartbeat is JSON parsing + locks + clocks softly calibrated). 500 ms lowers spending five times, survival determination.
        // Still leave 5s(10 ) surplus; kid rotational transtask delayed from ~1s to ~ for a few seconds, acceptable.
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}

void ZenohTransport::on_heartbeat(const z::Sample& sample) {
    try {
        std::string_view sv = sample.get_payload().as_string_view();
        auto j = nlohmann::json::parse(sv.begin(), sv.end());

        std::string remote_uuid = j.value("uuid", "");
        if (remote_uuid.empty() || remote_uuid == local_uuid_) return;

        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto& p = peers_[remote_uuid];
        p.last_seen = std::chrono::steady_clock::now();
        p.info.uuid = remote_uuid;
        const bool probe_supported = j.value("network_protocol", 0) >= 1;
        if (p.link_probe_supported && !probe_supported) p.metrics = LinkMetrics{};
        p.link_probe_supported = probe_supported;

        // ['s critical fix ] to get the other one's real IP from the heartbeat pack, and back to "zenoh" if it's not available
        p.info.ip = j.value("ip", "zenoh");

        p.info.grpc_port = 0;
        p.info.status = r2r::hardware::resource_telemetry_from_json(j.value("resources",nlohmann::json()));
        p.info.status.battery_soc = j.value("bat", -1.0);
        if (!p.info.status.battery_soc_known()) p.info.status.battery_soc = -1.0;

        // Grouping labels: Update when grp (list) is attached to the heartbeat; defaults remain empty (compatible with old nodes).
        p.info.ready = j.value("ready", true);
        p.info.starting = j.value("starting", false);
        p.info.groups.clear();
        if (j.contains("grp") && j["grp"].is_array()) {
            for (const auto& g : j["grp"]) {
                if (g.is_string()) p.info.groups.push_back(g.get<std::string>());
            }
        }

        p.info.robot_vendor = j.value("rv", std::string(""));
        p.info.robot_product = j.value("rp", std::string(""));
        p.info.robot_name = j.value("rn", std::string(""));
        // Rename detection: The opposite end warns when it is the same name as the machine (only once each peer warns to avoid a 500ms screen).
        // It's not here to reject the heartbeat -- it's renamed only to disable the requirements.name orientation, without prejudice to other movements.
        {
            const auto& mine = context_->manifest().robot_name;
            if (!mine.empty() && p.info.robot_name == mine) {
                if (!p.name_conflict_warned) {
                    spdlog::warn("[Discovery] 机器人名称 '{}' 与节点 {} 重复；requirements.name='{}' 将因歧义失败，请改名",
                                 mine, remote_uuid, mine);
                    p.name_conflict_warned = true;
                }
            } else {
                p.name_conflict_warned = false;
            }
        }

        // CA Key System: Recording the peer of role/kid (only sent by CA). The key thread sweeps these fields on the side of node.
        // Finds role=ca and its kid has not yet been received locally. Cardiac echoes do not own the key (see below).
        // key_sync_loop Note: Embedded barrier get dead lock.
        p.info.role = j.value("role", std::string(""));
        p.info.key_id = j.value("kid", 0u);

        int64_t remote_ts = j.value("ts", 0LL);
        bool remote_is_ntp = j.value("ntp", false);
        context_->time().adjust_from_peer(remote_ts, 1000, remote_is_ntp);
    } catch (...) {}
}

std::vector<PeerInfo> ZenohTransport::get_peers() const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    std::vector<PeerInfo> res;
    auto now = std::chrono::steady_clock::now();
    for (const auto& [k, v] : peers_) {
        if (std::chrono::duration_cast<std::chrono::seconds>(now - v.last_seen).count() < 5) {
            auto peer = v.info;
            peer.link = v.metrics.snapshot(now, link_freshness_ms());
            res.push_back(std::move(peer));
        }
    }
    return res;
}

int64_t ZenohTransport::link_freshness_ms() const {
    return 3 * std::max<int64_t>(network_options_.link_probe_interval_ms, peers_.size() * 1000);
}

void ZenohTransport::record_transfer(const std::string& uuid, uint64_t bytes, double seconds,
                                     const std::string& source) {
    if (!bytes || seconds <= 0.0 || uuid.empty() || uuid == local_uuid_) return;
    std::lock_guard<std::mutex> lock(peers_mutex_);
    const auto peer = peers_.find(uuid);
    if (peer != peers_.end()) {
        peer->second.metrics.transfer(bytes, seconds, LinkMetrics::Clock::now(), source);
    }
}

nlohmann::json ZenohTransport::network_status() const {
    using nlohmann::json;
    std::lock_guard<std::mutex> lock(peers_mutex_);
    const auto now = LinkMetrics::Clock::now();
    const auto freshness = link_freshness_ms();
    json peers = json::array();
    for (const auto& [uuid, entry] : peers_) {
        if (now - entry.last_seen >= std::chrono::seconds(5)) continue;
        peers.push_back({{"uuid", uuid}, {"ip", entry.info.ip}, {"name", entry.info.robot_name},
            {"probe_supported", entry.link_probe_supported},
            {"link", link_status_json(entry.metrics.snapshot(now, freshness), freshness,
                                      entry.metrics.last_throughput_source())}});
    }
    return {{"schema_version", "r2r.network.v1"}, {"node_uid", local_uuid_}, {"mode", mode_},
        {"interface_ip", local_ip_}, {"listen", listen_endpoints_}, {"connect", connect_endpoints_},
        {"routing", "zenoh"}, {"nat_traversal", false}, {"max_file_pipeline_threads", 8}, {"file_transfer_window", network_options_.file_transfer_window},
        {"monitor", {{"enabled", network_options_.link_monitor_enabled},
            {"interval_ms", network_options_.link_probe_interval_ms},
            {"timeout_ms", network_options_.link_probe_timeout_ms},
            {"max_probes_per_second", 1}, {"freshness_ms", freshness}}}, {"peers", peers}};
}

bool ZenohTransport::probe_peer(const std::string& target_uuid) {
    using Clock = LinkMetrics::Clock;
    if (!session_ || !running_ || target_uuid.empty() || target_uuid == local_uuid_) return false;
    std::lock_guard<std::mutex> probe_lock(probe_mutex_);
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = peers_.find(target_uuid);
        if (it == peers_.end() || !it->second.link_probe_supported) return false;
    }
    std::string response, error;
    const auto start = Clock::now();
    bool success = blocking_get_payload("r2r/rpc/" + target_uuid + "/__link_probe_v1__", "{}",
        network_options_.link_probe_timeout_ms, response);
    const auto end = Clock::now();
    if (!running_) return false;
    if (success) {
        try {
            auto reply = nlohmann::json::parse(response);
            success = reply.value("success", false) && reply.value("node_uid", "") == target_uuid;
            if (!success) error = reply.value("message", "invalid probe reply");
        } catch (...) { success = false; error = "invalid probe reply"; }
    } else error = "probe timeout or unavailable";
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto peer = peers_.find(target_uuid);
    if (peer != peers_.end()) {
        peer->second.metrics.probe(success,
            std::chrono::duration<double, std::milli>(end - start).count(), error, end);
    }
    return success;
}

void ZenohTransport::probe_stale_peers(int64_t stale_ms) {
    using Clock = LinkMetrics::Clock;
    if (!session_ || !running_) return;
    std::vector<std::string> targets;
    const auto now = Clock::now();
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [uuid, entry] : peers_) {
            if (entry.link_probe_supported &&
                now - entry.last_seen < std::chrono::seconds(5) &&
                entry.metrics.needs_probe(now, stale_ms)) {
                targets.push_back(uuid);
            }
        }
    }
    for (const auto& target : targets) {
        if (!running_) break;
        probe_peer(target);
    }
}

void ZenohTransport::link_monitor_loop() {
    using Clock = LinkMetrics::Clock;
    while (running_) {
        const auto tick = Clock::now();
        std::string target;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            auto oldest = tick;
            for (auto it = peers_.begin(); it != peers_.end();) {
                if (tick - it->second.last_seen > std::chrono::seconds(60)) { it = peers_.erase(it); continue; }
                const auto last_probe = it->second.metrics.last_probe();
                if (it->second.link_probe_supported && tick - it->second.last_seen < std::chrono::seconds(5) && last_probe < oldest &&
                    tick - last_probe >= std::chrono::milliseconds(network_options_.link_probe_interval_ms)) {
                    target = it->first;
                    oldest = last_probe;
                }
                ++it;
            }
        }
        if (!target.empty() && running_) {
            probe_peer(target);
        }
        std::unique_lock<std::mutex> lock(monitor_mutex_);
        monitor_changed_.wait_until(lock, tick + std::chrono::seconds(1), [this] { return !running_; });
    }
}

void ZenohTransport::publish_stream(const std::string& topic, const std::vector<uint8_t>& data) {
    if (!session_) return;
    try {
        // The data stream is encrypted. encrypt_out is encrypted without / keys and returns the original text (at this point, as specified put).
        std::string plain(data.begin(), data.end());
        std::string wire = encrypt_out(plain);
        if (wire.size() == plain.size() &&
            std::equal(wire.begin(), wire.end(), plain.begin())) {
            // Unencrypted (specify downgrade): maintain the original vector<uint8_t> syntax put.
            session_->put(topic, data);
        } else {
            std::vector<uint8_t> enc(wire.begin(), wire.end());
            session_->put(topic, enc);
        }
        // Zenoh put acknowledges local enqueue; it is not a peer delivery measurement.
    } catch (...) {
        spdlog::warn("[Zenoh] Publish stream failed");
    }
}

void ZenohTransport::subscribe_stream(const std::string& topic, StreamCallback cb) {
    if (!session_) return;
    std::lock_guard<std::mutex> lock(subs_mutex_);
    if (stream_subs_.count(topic)) stream_subs_.erase(topic);

    try {
        auto sub_var = session_->declare_subscriber(
            topic,
            [cb, this](const z::Sample& sample) {
                z::BytesView bv = sample.get_payload();
                std::string_view sv = bv.as_string_view();
                std::string key(sample.get_keyexpr().as_string_view());
                // Data flow decryption. Non-encrypted frame penetration; encrypted frame failure to decipher the sample.
                std::string raw(sv.begin(), sv.end());
                std::string plain;
                if (!decrypt_in(raw, plain)) return;
                cb(key, plain);
            }
        );
        stream_subs_.emplace(topic, std::make_unique<z::Subscriber>(z::expect(std::move(sub_var))));
    } catch (const z::ErrorMessage& e) {
        spdlog::error("[Zenoh] Subscribe failed: {}", std::string(e.as_string_view()));
    }
}

ZenohTransport::StreamSample ZenohTransport::capture_stream(const std::string& topic,int timeout_ms,size_t max_bytes) {
    if (!session_ || timeout_ms < 1 || timeout_ms > 5000 || !max_bytes || max_bytes > 1048576)
        throw std::invalid_argument("stream capture requires timeout_ms 1..5000 and max_bytes 1..1048576");
    struct Capture { std::mutex mutex; std::condition_variable changed; StreamSample sample; };
    auto state = std::make_shared<Capture>();
    const bool mirror = topic.size() >= 12 && topic.compare(topic.size() - 12, 12, "/__r2r_debug") == 0;
    auto subscriber = tap_stream(topic, [state, max_bytes, mirror](std::string_view raw) {
        auto frame = r2r::core::decode_capture(raw, mirror);
        std::lock_guard<std::mutex> lock(state->mutex); if (state->sample.received) return;
        state->sample.received = true; state->sample.original_size = frame.original_size;
        state->sample.truncated = frame.original_size > std::min(frame.payload.size(), max_bytes);
        state->sample.data.assign(frame.payload.begin(), frame.payload.begin() + std::min(frame.payload.size(), max_bytes));
        state->changed.notify_all();
    });
    auto id = "sample_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    auto lease = [&](bool enabled) {
        if (!mirror) return;
        auto text = nlohmann::json({{"capture_id", id}, {"enabled", enabled}, {"ttl_ms", 1000}, {"max_bytes", max_bytes}, {"interval_ns", 0}}).dump();
        publish_stream(topic + "/__capture", std::vector<uint8_t>(text.begin(), text.end()));
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    lease(true);
    std::unique_lock<std::mutex> lock(state->mutex);
    while (!state->sample.received && std::chrono::steady_clock::now() < deadline) {
        state->changed.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(100)));
        if (!state->sample.received) { lock.unlock(); lease(true); lock.lock(); }
    }
    auto result = state->sample; lock.unlock(); lease(false); return result;
}

bool ZenohTransport::capture_blob(const std::string& key, int timeout_ms, std::string& data) {
    data.clear();
    if (!session_ || timeout_ms < 1 || timeout_ms > 200 ||
        key.rfind("r2r/wblob/", 0) != 0 || key.find_first_of("*?#$") != std::string::npos || key.size() > 1024)
        return false;
    constexpr size_t max_blob_bytes = 8 * 1024 * 1024;
    try {
        z::GetOptions options;
        options.set_consolidation(z::ConsolidationMode::Z_CONSOLIDATION_MODE_NONE);
        options.set_timeout_ms(timeout_ms);
        options.set_target(z::QueryTarget::Z_QUERY_TARGET_BEST_MATCHING);
        auto [send_cb, recv_cb] = z::reply_fifo_new(1);
        session_->get(key, "", std::move(send_cb), options);
        z::Reply reply(nullptr);
        recv_cb(reply);
        if (!reply.check() || !reply.is_ok()) return false;
        auto result = reply.get();
        if (!std::holds_alternative<z::Sample>(result)) return false;
        auto sample = std::get<z::Sample>(std::move(result));
        const auto wire = sample.get_payload().as_string_view();
        // Allow the authenticated encryption envelope before copying the reply.
        if (wire.size() > max_blob_bytes + 1024) return false;
        std::string plain;
        if (!decrypt_in(std::string(wire), plain) || plain.empty() || plain[0] != 'K' ||
            plain.size() - 1 > max_blob_bytes) return false;
        data.assign(plain, 1, std::string::npos);
        return true;
    } catch (...) {
        return false;
    }
}

std::shared_ptr<void> ZenohTransport::tap_stream(const std::string& topic, std::function<void(std::string_view)> callback) {
    if (!session_) throw std::runtime_error("transport unavailable");
    try {
        return std::make_shared<z::Subscriber>(z::expect(session_->declare_subscriber(topic,
            [this, callback = std::move(callback)](const z::Sample& sample) {
                const auto wire = sample.get_payload().as_string_view();
                if (wire.size() > 16 * 1024 * 1024) return;
                std::string plain;
                if (decrypt_in(std::string(wire), plain)) callback(plain);
            })));
    } catch (const z::ErrorMessage& error) {
        throw std::runtime_error(std::string(error.as_string_view()));
    }
}

void ZenohTransport::unsubscribe_stream(const std::string& topic) {
    std::lock_guard<std::mutex> lock(subs_mutex_);
    stream_subs_.erase(topic);
}

void ZenohTransport::register_rpc_handler(RpcHandler handler) {
    rpc_handler_ = handler;
}

bool ZenohTransport::handle_blob_shard_query(const z::Query& query, const std::string& payload) {
    std::string blob_id;
    size_t seq = 0;
    std::vector<uint8_t> data;

    nlohmann::json reply_json;
    if (!parse_shard_push(payload, blob_id, seq, data)) {
        reply_json["success"] = false;
        reply_json["message"] = "分片载荷格式非法";
        query.reply(query.get_keyexpr(), reply_json.dump());
        return false;
    }

    std::string err;
    size_t len = data.size();
    bool ok = blob_staging_.put_shard(blob_id, seq, std::move(data), &err);

    reply_json["success"] = ok;
    reply_json["message"] = ok ? "shard stored" : err;
    query.reply(query.get_keyexpr(), reply_json.dump());

    if (ok) {
        spdlog::debug("[Zenoh] 收下 blob 分片: id={} seq={} {} 字节", blob_id, seq, len);
    }
    return ok;
}

bool ZenohTransport::handle_blob_request_query(const z::Query& query, const std::string& payload) {
    spdlog::info("[Zenoh] 收到 __blob_request__，payload: {}", payload);

    std::string session_id;
    std::string step_id;

    try {
        auto j = nlohmann::json::parse(payload);
        session_id = j.value("session_id", "");
        step_id = j.value("step_id", "");
    } catch (...) {
        session_id.clear();
    }

    nlohmann::json reply_json;
    if (session_id.empty() || step_id.empty()) {
        reply_json["success"] = false;
        reply_json["message"] = "非法的 blob 请求：缺少 session_id 或 step_id";
        query.reply(query.get_keyexpr(), reply_json.dump());
        return false;
    }

    std::vector<r2r::Blob> blobs;
    if (blob_request_handler_) {
        blobs = blob_request_handler_(session_id, step_id);
    }

    if (blobs.empty()) {
        reply_json["success"] = false;
        reply_json["message"] = "步骤 " + session_id + "/" + step_id + " 的 blob 不存在";
        spdlog::warn("[Zenoh] __blob_request__: 步骤 {}/{} 的 blob 不存在", session_id, step_id);
    } else {
        reply_json["success"] = true;
        reply_json["message"] = "找到 " + std::to_string(blobs.size()) + " 个 blob";
        reply_json["blob_count"] = blobs.size();

        // Serialized list of blobs
        nlohmann::json blobs_array = nlohmann::json::array();
        for (const auto& blob : blobs) {
            nlohmann::json blob_json;
            blob_json["name"] = blob.name;
            blob_json["size"] = blob.data.size();
            blob_json["timestamp_us"] = blob.timestamp_us;
            blob_json["mime_type"] = blob.mime_type;
            blob_json["shape"] = blob.shape;
            blob_json["source_port"] = blob.source_port;  // Source port name (blob by port route)

            // Compute and add checksum
            std::string checksum = compute_sha256(blob.data.data(), blob.data.size());
            blob_json["checksum"] = checksum;

            // For small blobs (<1MB), transfer in JSON using base64 encoding
            // For large blob (>=1MB), direct transtask using binary (no encoding)
            const size_t BINARY_THRESHOLD = 1024 * 1024; // 1MB

            if (blob.data.size() < BINARY_THRESHOLD) {
                // Small: JSON + Base64 (small data coding costs acceptable)
                std::string encoded = base64_encode(blob.data.data(), blob.data.size());
                blob_json["data"] = encoded;
                blob_json["encoding"] = "base64";
                spdlog::trace("[Zenoh] 小 blob {} ({} bytes) 使用 base64 编码",
                             blob.name, blob.data.size());
            } else {
                // The query callback must never initiate a nested network get.
                // Stage here; the caller fetches checked shards on its own thread.
                std::string err;
                auto metas = blob_outbox_->put({blob}, &err);
                if (metas.size() != 1) {
                    reply_json["success"] = false;
                    reply_json["message"] = "Blob staging failed: " + err;
                    query.reply(query.get_keyexpr(), reply_json.dump());
                    return false;
                }
                blob_json["encoding"] = "binary";
                blob_json["use_push"] = true; // legacy discriminator
                blob_json["transfer"] = metas.front().to_json();
            }

            blobs_array.push_back(blob_json);
        }
        reply_json["blobs"] = blobs_array;

        spdlog::info("[Zenoh] __blob_request__: 返回步骤 {}/{} 的 {} 个 blob",
                     session_id, step_id, blobs.size());
    }

    query.reply(query.get_keyexpr(), reply_json.dump());
    return !blobs.empty();
}

bool ZenohTransport::handle_blob_fetch_query(const z::Query& query, const std::string& payload) {
    std::string blob_id;
    size_t seq = 0;
    bool want_release = false;

    // release marks the same request and does not open a separate inline: after the caller has taken it, the hand belt will follow.
    // Saves one round trip. No harm in not taking it - TTL will take it back.
    try {
        auto j = nlohmann::json::parse(payload);
        blob_id = j.value("id", "");
        seq = j.value("seq", static_cast<size_t>(0));
        want_release = j.value("release", false);
    } catch (...) {
        blob_id.clear();
    }

    if (blob_id.empty()) {
        nlohmann::json err;
        err["success"] = false;
        err["message"] = "非法的 blob 拉取请求";
        query.reply(query.get_keyexpr(), err.dump());
        return false;
    }

    if (want_release) {
        blob_outbox_->release(blob_id);
        nlohmann::json ok_j;
        ok_j["success"] = true;
        ok_j["message"] = "released";
        query.reply(query.get_keyexpr(), ok_j.dump());
        spdlog::debug("[Zenoh] 出向 blob 已释放: {}", blob_id);
        return true;
    }

    std::vector<uint8_t> shard;
    if (!blob_outbox_->get_shard(blob_id, seq, shard)) {
        nlohmann::json err;
        err["success"] = false;
        err["message"] = "分片不可得: " + blob_id + " seq " + std::to_string(seq);
        query.reply(query.get_keyexpr(), err.dump());
        return false;
    }

    // The response is a binary frame, which is not a JSON. The visible band length structure, payload, can contain '\0'.
    std::string framed = frame_shard_reply(blob_id, seq, shard.data(), shard.size());
    query.reply(query.get_keyexpr(), z::BytesView(framed.data(), framed.size()));
    spdlog::debug("[Zenoh] 交出出向分片: id={} seq={} {} 字节", blob_id, seq, shard.size());
    return true;
}

bool ZenohTransport::fetch_return_blobs(const std::string& owner_uuid,
                                        const std::vector<BlobMeta>& metas,
                                        std::vector<r2r::Blob>& out) {
    out.clear();
    if (metas.empty()) return true;

    std::string selector = "r2r/rpc/" + owner_uuid + "/" + kBlobFetchPrimitive;

    // This function is called on a normal thread (call_remote_rpc returns path) and is not in a Zenoh return.
    // So it's safe to start blocking get here -- that's the premise for returning to the "caller pull."
    auto fetcher = [&](const std::string& blob_id, size_t seq,
                       std::vector<uint8_t>& shard) -> bool {
        std::string reply_payload;
        if (!blocking_get_payload(selector, encode_fetch_request(blob_id, seq), 5000,
                                  reply_payload)) {
            return false;
        }
        std::string got_id;
        size_t got_seq = 0;
        if (!parse_shard_push(reply_payload, got_id, got_seq, shard)) {
            spdlog::error("[Zenoh] 分片应答格式非法 (blob {} seq {})", blob_id, seq);
            return false;
        }
        // Echo check: If you don't check the wrong answers, you'll spell different pieces in it.
        if (got_id != blob_id || got_seq != seq) {
            spdlog::error("[Zenoh] 分片应答错配: 期望 {}/{}，实得 {}/{}", blob_id, seq, got_id,
                          got_seq);
            return false;
        }
        return true;
    };

    const auto started = LinkMetrics::Clock::now();
    uint64_t total_bytes = 0;
    for (const auto& m : metas) {
        r2r::Blob b;
        std::string err;
        if (!fetch_and_assemble(m, fetcher, b, &err)) {
            spdlog::error("[Zenoh] 返回方向 blob 重组失败: {}", err);
            // Whole batch failed: the blob obtained by the caller must match the metadata to the metadata.
            out.clear();
            return false;
        }
        total_bytes += b.data.size();
        out.push_back(std::move(b));

        // TTL: TTL will release to the temporary storage area for long periods of time
        nlohmann::json rel;
        rel["id"] = m.id;
        rel["release"] = true;
        std::string ignored;
        blocking_get_payload(selector, rel.dump(), 2000, ignored);
    }
    if (total_bytes > 0) {
        record_transfer(owner_uuid, total_bytes,
                        std::chrono::duration<double>(LinkMetrics::Clock::now() - started).count(),
                        "blob_fetch");
    }

    spdlog::info("[Zenoh] 已从 {} 拉回 {} 个返回 blob", owner_uuid, out.size());
    return true;
}

std::string ZenohTransport::encrypt_out(const std::string& plaintext) {
    // Turns off encryption as it is. Open encryption without context as it is ( to defend ).
    if (!context_ || !context_->config().encrypt) return plaintext;
    uint32_t kid = context_->keys().current_key_id();
    auto key = context_->keys().key_for(kid);
    if (kid == 0 || !key) {
        // The encryption is open, but the key is not taken: the downgrade is clear and not blocked.
        // The end decrypt_in is also overwhelmed and is not miscalculated.
        return plaintext;
    }
    return r2r::core::crypto::pack_frame(kid, *key, plaintext);
}

bool ZenohTransport::decrypt_in(const std::string& data, std::string& out) {
    // Non-encrypted : is a prototype of the normal flow of ) when ( encrypts the old / node of /.
    if (!r2r::core::crypto::is_encrypted_frame(data)) {
        out = data;
        return true;
    }
    // The encryption frame : takes kid for key solver. No context/ without key / authentication failed → ok=false, caller discards.
    if (!context_) return false;
    auto kid = r2r::core::crypto::peek_frame_kid(data);
    if (!kid) return false;
    auto key = context_->keys().key_for(*kid);
    if (!key) {
        spdlog::debug("[Crypto] no key for kid={}, dropping encrypted frame", *kid);
        return false;
    }
    auto pt = r2r::core::crypto::unpack_frame(*key, data);
    if (!pt) {
        spdlog::debug("[Crypto] decrypt failed for kid={}", *kid);
        return false;
    }
    out = std::move(*pt);
    return true;
}

void ZenohTransport::enqueue_rpc_query(const z::Query& query) {
    // z::Query is only borrowed. A C-owned clone is REQUIRED past RX callback return.
    struct OwnedQuery {
        z_owned_query_t value;
        explicit OwnedQuery(const z::Query& q) : value(z_query_clone(&q)) {}
        ~OwnedQuery() { z_query_drop(&value); }
    };
    auto owned = std::make_shared<OwnedQuery>(query);
    const auto key = std::string(query.get_keyexpr().as_string_view());
    const auto slash = key.rfind('/');
    const auto primitive = key.substr(slash == std::string::npos ? 0 : slash + 1);
    const bool task_control = primitive == "__dispatch_bound_v1__" || primitive == "__dispatch_graph_v2__" ||
                              primitive == "__task_result_v1__";
    static const std::vector<std::string> control_primitives = {
        "__bid_request__", "__manifest__", "__dispatch__", "__session_start__", "__signal_deliver__",
        "__cancel_session__", "__cancel_all__", "__cancel_step__", "__key_request__", "__key_verify__",
        "__link_probe_v1__", "__time_probe__", "__time_apply__", "__barrier_arrive__", "__barrier_release__"
    };
    const bool control = task_control || std::find(control_primitives.begin(), control_primitives.end(), primitive) != control_primitives.end();
    const bool data = primitive == "__memory_v1__" || primitive == "__resource_snapshot_v1__" || primitive == "__blob_push__" || primitive == "__blob_fetch__" ||
        primitive == "__blob_request__" || primitive == "__list_tree__" ||
        primitive == "__file_read__" || primitive == "__file_open__" || primitive == "__file_chunk__" || primitive == "__file_close__" ||
        primitive == "__request_blobs__" || primitive == "__recv_file__" ||
        primitive == "__list_dir__" || primitive == "__send_file__";
    // Unicast call_remote_rpc has a 1000ms query timeout. Leave reply budget and
    // do not execute expired queued calls. File/control operations have own limits.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(900);
    auto* executor = control ? control_rpc_executor_.get() : (data ? data_rpc_executor_.get() : user_rpc_executor_.get());
    auto job = [this, owned, control, data, task_control, deadline] {
        z::Query q(z_query_loan(&owned->value));
        r2r::core::RpcExecutionScope scope((control || data) ? r2r::core::RpcExecutionScope::Clock::time_point::max() : deadline, &running_);
        try {
            if (!running_.load() || ((task_control || (!control && !data)) && std::chrono::steady_clock::now() >= deadline)) {
                q.reply(q.get_keyexpr(), encrypt_out(nlohmann::json({{"success", false}, {"message", "RPC deadline exceeded"}, {"data", {{"rpc_status", "DEADLINE"}}}}).dump()));
                return;
            }
            on_rpc_query(q);
        } catch (const std::exception& e) {
            q.reply(q.get_keyexpr(), encrypt_out(nlohmann::json({{"success", false}, {"message", std::string("RPC error: ") + e.what()}, {"data", nlohmann::json::object()}}).dump()));
        }
    };
    if (!running_.load() || !executor || !executor->submit(std::move(job))) {
        query.reply(query.get_keyexpr(), encrypt_out(nlohmann::json({{"success", false}, {"message", "RPC overloaded or stopping"}, {"data", {{"rpc_status", "OVERLOADED"}}}}).dump()));
    }
}

void ZenohTransport::on_rpc_query(const z::Query& query) {
    std::string selector(query.get_keyexpr().as_string_view());

    spdlog::debug("[Zenoh] >>> Received RPC Query: {}", selector);

    size_t last_slash = selector.rfind('/');
    if (last_slash == std::string::npos) return;
    std::string prim_name = selector.substr(last_slash + 1);

    // Built in length of string_view, payload can contain '0' (the fraction is the original binary),
    // Unable to rely on C string syntax
    std::string payload = "{}";
    z::Value val = query.get_value();
    if (val.get_payload().get_len() > 0) {
        payload = std::string(val.get_payload().as_string_view());
    }

    // Load encryption: Unclassified at the top, followed by all branches of the blob/file/ envelope.
    // prim_name comes from Zenoh key (unencrypted) and is always readable, thereby exempting __key_request__ (express key).
    // decrypt_in Passes non-encrypted frame (compatible with the specified / switch encrypted the old / node); is encrypted frame but unsolved, discarding the call.
    if (prim_name != "__key_request__") {
        std::string decrypted;
        if (!decrypt_in(payload, decrypted)) {
            spdlog::debug("[Zenoh] drop RPC '{}': undecryptable (no valid key)", prim_name);
            return;  // No key/authentication failed: silent abandonment, no response
        }
        payload = std::move(decrypted);
    }

    std::string authenticated_sender;
    if(context_ && context_->config().require_auth && prim_name!="__key_request__") {
        std::string verified;
        if(!context_->auth().open_rpc(selector,payload,verified,authenticated_sender)) {
            query.reply(query.get_keyexpr(),R"({"success":false,"message":"unauthorized RPC frame"})");
            return;
        }
        payload=std::move(verified);
    }

    if (prim_name == "__link_probe_v1__") {
        query.reply(query.get_keyexpr(), encrypt_out(nlohmann::json({{"success", true}, {"node_uid", local_uuid_}}).dump()));
        return;
    }

    // Script transfer: Only temporary storage, not original deployment. You must pre-empt the envelope resolution process below --
    // Its payload is a binary frame, not JSON.
    if (prim_name == kBlobPushPrimitive) {
        handle_blob_shard_query(query, payload);
        return;
    }

    // Snippets in return direction: from exit to temporary storage, also not in original schedule
    if (prim_name == kBlobFetchPrimitive) {
        handle_blob_fetch_query(query, payload);
        return;
    }

    // blob request: request blob data for a specific step
    if (prim_name == "__blob_request__") {
        handle_blob_request_query(query, payload);
        return;
    }

    // Stream file transfer: Five in-languages, only local files IO + reply, not in-language scheduling.
    // __file_chunk__ / __file_read__'s payload /'s response is a binary frame and must be pre-enveloped with the partitioning.
    if (prim_name == "__file_open__")  { handle_file_open_query(query, payload);  return; }
    if (prim_name == "__file_chunk__") { handle_file_chunk_query(query, payload); return; }
    if (prim_name == "__file_read__")  { handle_file_read_query(query, payload);  return; }
    if (prim_name == "__file_close__") { handle_file_close_query(query, payload); return; }
    if (prim_name == "__list_tree__")  { handle_list_tree_query(query, payload);  return; }

    // Call with blob will contain a layer of envelope (see blob_transfer.hpp).
    // Params returns as it is, metas is empty and compatible with the call and old version node of the blob.
    std::string params;
    std::vector<BlobMeta> metas;
    std::string sender_uuid;
    std::string auth_json;
    bool has_envelope = unwrap_rpc_envelope(payload, params, metas, sender_uuid, &auth_json);

    if(!authenticated_sender.empty() && !sender_uuid.empty() && authenticated_sender!=sender_uuid) {
        query.reply(query.get_keyexpr(),R"({"success":false,"message":"RPC sender mismatch"})");
        return;
    }

    if(prim_name!="__memory_v1__")spdlog::debug("[Zenoh] Received RPC payload: {}", params);

    r2r::core::ExecutionResult res;
    std::vector<r2r::Blob> blobs;

    if (has_envelope && !metas.empty()) {
        // Reassembly locally from the temporary storage area without creating any network call - the fraction was already before this RPC
        // Push over. If you pull back here, you'll put a plug in the Zenoh loop to block the get.
        std::string err;
        if (!blob_staging_.assemble_all(metas, blobs, &err)) {
            spdlog::error("[Zenoh] blob 重组失败，拒绝该调用: {}", err);
            nlohmann::json reply_json;
            reply_json["success"] = false;
            reply_json["message"] = "Blob reassembly failed: " + err;
            reply_json["data"] = nlohmann::json::object();
            query.reply(query.get_keyexpr(), reply_json.dump());
            return;
        }
        spdlog::info("[Zenoh] 已重组 {} 个跨节点 blob（来自 {}）", blobs.size(),
                     sender_uuid.empty() ? "unknown" : sender_uuid);
    }

    if (rpc_handler_) {
        res = rpc_handler_(prim_name, params, sender_uuid.empty() ? "remote" : sender_uuid, blobs);
    } else {
        res = r2r::core::ExecutionResult::error("No Handler");
    }

    // [ core achieves the ] silent disposal strategy
    if (res.error_code == 100) {
        return;
    }

    nlohmann::json reply_json;
    reply_json["success"] = res.success;
    reply_json["message"] = res.message;
    reply_json["data"] = res.data;

    // Return direction: blob storage in the primitive leads to the temporary storage area and only returns metadata in the response.
    //
    // ** can't push ** here to the caller: This callback runs on Zenoh's internal thread, and the push is on
    // Process query while initiating embedded barriers to get. So the opposite is true of the entry - only the responding party exists.
    // The caller pulls back after receiving the answer (back to normal threads).
    if (!res.blobs.empty()) {
        std::string err;
        auto metas = blob_outbox_->put(res.blobs, &err);
        if (metas.empty()) {
            // Suspended failure is a clear failure: otherwise the caller will receive a "success without blob"
            // It's the answer, and it doesn't even have the data.
            reply_json["success"] = false;
            reply_json["message"] = "Return blob staging failed: " + err;
        } else {
            reply_json["ret_blobs"] = encode_blob_metas(metas);
            reply_json["ret_owner"] = local_uuid_;
            spdlog::info("[Zenoh] 已暂存 {} 个待返回 blob，等调用方拉取", metas.size());
        }
    }

    // Response encryption. __key_request__ 's response takes the express (KEK encapsulated in the JSON inner layer. See
    // Transport_manager handles) the rest of the responses are encrypted with a session key. encrypt_out/unkey decryption is specified.
    // Caller decrypt_in for explicit transtask, so use security.
    std::string reply_body = reply_json.dump();
    if (prim_name != "__key_request__") reply_body = encrypt_out(reply_body);
    query.reply(query.get_keyexpr(), reply_body);
}

bool ZenohTransport::blocking_get_payload(const std::string& selector,
                                          const std::string& payload, uint64_t timeout_ms,
                                          std::string& reply_out) {
    if (!session_) return false;
    reply_out.clear();

    try {
        std::string authenticated;
        const std::string* wire=&payload;
        if(context_ && context_->config().require_auth) {
            authenticated=context_->auth().seal_rpc(selector,local_uuid_,payload);wire=&authenticated;
        }
        std::string encrypted = encrypt_out(*wire);
        wire = &encrypted;
        z::GetOptions options;
        options.set_consolidation(z::ConsolidationMode::Z_CONSOLIDATION_MODE_NONE);
        options.set_timeout_ms(timeout_ms);
        options.set_target(z::QueryTarget::Z_QUERY_TARGET_BEST_MATCHING);
        options.set_value(z::Value(z::BytesView(wire->data(), wire->size())));

        auto [send_cb, recv_cb] = z::reply_fifo_new(4);
        session_->get(selector, "", std::move(send_cb), options);

        bool got = false;
        z::Reply reply(nullptr);
        while (true) {
            recv_cb(reply);
            if (!reply.check() || !reply.is_ok()) break;

            auto result_var = reply.get();
            if (!std::holds_alternative<z::Sample>(result_var)) continue;

            z::Sample sample = std::get<z::Sample>(std::move(result_var));
            // Value by length: The fraction response is a binary frame and may contain '\0'
            auto sv = sample.get_payload().as_string_view();
            if (!decrypt_in(std::string(sv), reply_out)) return false;
            got = true;
            break;
        }
        return got;
    } catch (const std::exception& e) {
        spdlog::error("[Zenoh] blocking_get_payload 异常: {}", e.what());
        return false;
    }
}

bool ZenohTransport::blocking_get(const std::string& selector, const std::string& payload,
                                  uint64_t timeout_ms) {
    std::string reply;
    if (!blocking_get_payload(selector, payload, timeout_ms, reply)) return false;
    try { return nlohmann::json::parse(reply).value("success", false); }
    catch (...) { return false; }
}

bool ZenohTransport::push_blobs_to(const std::string& target_uuid,
                                   const std::vector<r2r::Blob>& blobs,
                                   std::vector<BlobMeta>& metas_out, std::string* error_out) {
    metas_out.clear();
    if (blobs.empty()) return true;

    const auto started = LinkMetrics::Clock::now();
    uint64_t total_bytes = 0;
    std::string selector = "r2r/rpc/" + target_uuid + "/" + kBlobPushPrimitive;

    for (size_t i = 0; i < blobs.size(); ++i) {
        // id with this node uuid with time stamp: id cannot hit
        std::string blob_id = local_uuid_ + "-" +
                              std::to_string(context_ ? context_->time().get_time_us() : 0) + "-" +
                              std::to_string(blob_seq_.fetch_add(1));
        BlobMeta meta = make_blob_meta(blobs[i], blob_id);

        for (size_t seq = 0; seq < meta.shard_count; ++seq) {
            std::vector<uint8_t> shard;
            if (!slice_shard(blobs[i], seq, shard)) {
                if (error_out) {
                    *error_out = "分片切分失败: blob " + std::to_string(i) + " seq " +
                                 std::to_string(seq);
                }
                return false;
            }

            std::string framed = frame_shard_push(blob_id, seq, shard.data(), shard.size());
            // One piece of timeout is wider than the normal RPC: 512 KiB cross-net plus peer drop-off.
            // 1 seconds are not enough for load height.
            if (!blocking_get(selector, framed, 5000)) {
                if (error_out) {
                    *error_out = "分片推送失败: blob " + blob_id + " seq " +
                                 std::to_string(seq) + "/" + std::to_string(meta.shard_count);
                }
                // Every failure is a failure as a whole: otherwise it will send out a RPC that will never be able to match each other.
                // Failures are exposed to irrelevant places.
                spdlog::error("[Zenoh] {}", *error_out);
                return false;
            }
        }

        total_bytes += meta.total_size;
        spdlog::debug("[Zenoh] blob {} 已推送 {} 片（{} 字节）到 {}", blob_id, meta.shard_count,
                      meta.total_size, target_uuid);
        metas_out.push_back(std::move(meta));
    }

    if (total_bytes > 0) {
        record_transfer(target_uuid, total_bytes,
                        std::chrono::duration<double>(LinkMetrics::Clock::now() - started).count(),
                        "blob_push");
    }
    spdlog::info("[Zenoh] 已向 {} 推送 {} 个 blob", target_uuid, metas_out.size());
    return true;
}

r2r::core::ExecutionResult ZenohTransport::call_remote_rpc(const std::string& target_uuid, const std::string& prim, const std::string& params, const std::vector<r2r::Blob>& blobs) {
    if (!session_) return r2r::core::ExecutionResult::error("Zenoh not ready");

    std::string selector;
    bool is_broadcast = (target_uuid == "*");
    if (is_broadcast) {
        selector = "r2r/rpc/*/" + prim;
    } else {
        selector = "r2r/rpc/" + target_uuid + "/" + prim;
    }

    // require_auth calculates HMAC-SHA256 using cluster_secret against {uuid, ts},
    // Sends with RPC envelope. Flows found (heart beat) do not pass this path.
    std::string auth_json;
    if (context_ && context_->config().require_auth && prim=="__key_request__") {
        int64_t ts = static_cast<int64_t>(std::time(nullptr));
        std::string sig = context_->auth().compute_signature(local_uuid_, ts);
        nlohmann::json a;
        a["uuid"] = local_uuid_;
        a["ts"] = ts;
        a["sig"] = sig;
        auth_json = a.dump();
    }

    // Call with blob first pushes the data to the suspense of the end, then sends the RPC with only metadata.
    // The sequence cannot be reversed: Once RPC arrives, the other end will try to reorganize immediately.
    //
    // Radio does not support blob: it is not known which nodes will answer and cannot be delivered in advance.
    std::string payload = params;
    std::vector<BlobMeta> metas;
    if (!blobs.empty()) {
        if (is_broadcast) {
            return r2r::core::ExecutionResult::error(
                "Broadcast RPC cannot carry blobs (target unknown before replies)");
        }
        std::string err;
        if (!push_blobs_to(target_uuid, blobs, metas, &err)) {
            // It's not downgraded to "no blob call": the primitive will not be able to get the data it wants.
            // But I can't see what's happening.
            return r2r::core::ExecutionResult::error("Blob push failed: " + err);
        }
    }
    // There are blob or auth envelopes; neither of them is issued as such (old node / compatible path).
    const bool sender_required = prim == "__session_start__" || prim == "__dispatch_bound_v1__" ||
                                 prim == "__dispatch_graph_v2__" || prim == "__task_result_v1__" || prim == "__resource_snapshot_v1__";
    if (!metas.empty() || !auth_json.empty() || sender_required) {
        // Carry the sender even with auth disabled: the
        // envelope helper preserves the bare payload for empty blob/auth.
        payload = wrap_rpc_envelope(params, metas, local_uuid_,
            sender_required && auth_json.empty() ? "{}" : auth_json);
    }

    // Load encryption: __key_request__ must leave an express (key entry, at which point no key is available;
    // The rest of the RPC is encrypted (encrypt_out is specified when the encryption is off/no key).
    bool is_key_req = (prim == "__key_request__");
    if (!is_key_req && context_ && context_->config().require_auth)
        payload=context_->auth().seal_rpc(selector,local_uuid_,payload);
    if (!is_key_req) payload = encrypt_out(payload);

    spdlog::debug("[Zenoh] >>> Sending RPC to: '{}'", selector);

    try {
        uint64_t timeout_ms = is_broadcast ? bidding_window_ms_ : (prim == "__resource_snapshot_v1__" || prim == "__memory_v1__") ? 5000 : 1000;

        if(prim=="__primitive_package_v1__")timeout_ms=10000;
        if(prim=="__bid_request__")try {
            if(nlohmann::json::parse(params).value("provision",false))timeout_ms=180000;
        }catch(const std::exception&) {}

        z::GetOptions options;
        options.set_consolidation(z::ConsolidationMode::Z_CONSOLIDATION_MODE_NONE);
        options.set_timeout_ms(timeout_ms);
        options.set_target(z::QueryTarget::Z_QUERY_TARGET_BEST_MATCHING);

        options.set_value(z::Value(payload));

        auto [send_cb, recv_cb] = z::reply_fifo_new(16);
        const auto rpc_started = LinkMetrics::Clock::now();

        session_->get(selector, "", std::move(send_cb), options);

        std::vector<nlohmann::json> candidates;
        size_t reply_wire_bytes = 0;
        z::Reply reply(nullptr);

        while (true) {
            recv_cb(reply);
            if (!reply.check() || !reply.is_ok()) break;

            auto result_var = reply.get();
            if (std::holds_alternative<z::Sample>(result_var)) {
                z::Sample sample = std::get<z::Sample>(std::move(result_var));
                std::string raw(sample.get_payload().as_string_view());
                reply_wire_bytes += raw.size();
                // Answers can also be encrypted (end-to-end on_rpc_query is encapsulated with encrypt_out).
                // __key_request__'s response is explicit (KEK is encapsulated in the JSON inner layer without frame encryption).
                std::string p;
                if (is_key_req) { p = raw; }
                else if (!decrypt_in(raw, p)) continue;  // Unsolved: discarding the candidate
                try {
                    auto j = nlohmann::json::parse(p);
                    candidates.push_back(j);
                } catch(...) {}
            }
        }
        const double rpc_elapsed_s = std::chrono::duration<double>(LinkMetrics::Clock::now() - rpc_started).count();
        if (!is_broadcast && !candidates.empty()) {
            const uint64_t total_rpc_bytes = payload.size() + reply_wire_bytes;
            if (total_rpc_bytes >= 16384 && rpc_elapsed_s > 0.0) {
                record_transfer(target_uuid, total_rpc_bytes, rpc_elapsed_s, "zenoh_rpc");
            }
        }

        if (candidates.empty()) {
            return {false, "RPC Timeout or No Eligible Responders", -1, {{"rpc_status", "NO_REPLY"}}};
        }

        nlohmann::json chosen;
        if (is_broadcast) {
            auto best_it = std::max_element(candidates.begin(), candidates.end(),
                [](const nlohmann::json& a, const nlohmann::json& b) {
                    double score_a = a.value("data", nlohmann::json()).value("score", 0.0);
                    double score_b = b.value("data", nlohmann::json()).value("score", 0.0);
                    return score_a < score_b;
                });
            chosen = *best_it;
        } else {
            chosen = candidates[0];
        }

        r2r::core::ExecutionResult result{chosen.value("success", false),
                                         chosen.value("message", ""), 0,
                                         chosen.value("data", nlohmann::json())};

        // Return direction: only metadata are included in the response, and the actual data is pulled back.
        // This is already normal thread (not Zenoh echo) so block get security -
        // This is the premise of the "responders, callers, pulls" for the return direction.
        if (chosen.contains("ret_blobs")) {
            auto metas = decode_blob_metas(chosen["ret_blobs"]);
            std::string owner = chosen.value("ret_owner", target_uuid);
            if (!metas.empty()) {
                if (!fetch_return_blobs(owner, metas, result.blobs)) {
                    // The pull failure clearly fails: otherwise the caller will get "successful without blob"
                    // It's the result, and it doesn't even have the data.
                    return r2r::core::ExecutionResult::error(
                        "Return blob fetch failed from " + owner);
                }
            }
        }

        return result;

    } catch (const std::exception& e) {
        spdlog::error("[Zenoh] RPC Error: {}", e.what());
        return r2r::core::ExecutionResult::error(std::string("RPC Exception: ") + e.what());
    }
}

void ZenohTransport::broadcast_signal(const std::string& signal_uuid, bool success) {
    if (signal_pub_) {
        nlohmann::json j; j["sid"] = signal_uuid; j["ok"] = success; j["src"] = local_uuid_;
        signal_pub_->put(encrypt_out(j.dump()));  // Signal encryption
        spdlog::debug("[Zenoh] broadcast_signal: uuid={}, success={}", signal_uuid, success);
    } else {
        spdlog::warn("[Zenoh] broadcast_signal called but signal_pub_ is null");
    }
}

void ZenohTransport::set_signal_callback(SignalCallback cb) {
    signal_callback_ = cb;
}

void ZenohTransport::set_log_callback(LogCallback cb) {
    log_callback_ = cb;
}

void ZenohTransport::on_primitive_log(const z::Sample& sample) {
    if (!log_callback_) return;
    try {
        std::string raw(sample.get_payload().as_string_view());
        std::string payload;
        if (!decrypt_in(raw, payload)) return;  // Unsolved encryption log frame discarded
        auto j = nlohmann::json::parse(payload);
        log_callback_(j);
    } catch (const std::exception& e) {
        spdlog::warn("[Zenoh] on_primitive_log parse error: {}", e.what());
    } catch (...) {
        spdlog::warn("[Zenoh] on_primitive_log unknown exception");
    }
}

void ZenohTransport::on_signal(const z::Sample& sample) {
    spdlog::debug("[Zenoh] on_signal called, has callback: {}", signal_callback_ != nullptr);
    if (!signal_callback_) return;
    try {
        std::string raw(sample.get_payload().as_string_view());
        std::string payload;
        if (!decrypt_in(raw, payload)) return;  // Unsolved encrypted signal frame discarded
        auto j = nlohmann::json::parse(payload);
        signal_callback_(j.value("sid", ""), j.value("ok", false), j.value("src", ""));
    } catch (const std::exception& e) {
        spdlog::warn("[Zenoh] on_signal exception: {}", e.what());
    } catch (...) {
        spdlog::warn("[Zenoh] on_signal unknown exception");
    }
}

} // namespace r2r::transport
