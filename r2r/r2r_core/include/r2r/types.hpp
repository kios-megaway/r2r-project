#pragma once

#include <string>
#include <vector>
#include <map>
#include <cmath>
#include <Eigen/Dense>
#include <nlohmann/json.hpp>
#include <chrono>
#include <optional>
#include <functional>

namespace r2r {

// -----------------------------------------------------------------------------
// Basic mathematics and time type
// -----------------------------------------------------------------------------
using Vector3 = Eigen::Vector3d;
using Quaternion = Eigen::Quaterniond;
using Matrix3 = Eigen::Matrix3d;
using Matrix6 = Eigen::Matrix<double, 6, 6>;
using Timestamp = double;
using VectorClock = std::map<std::string, uint64_t>;

struct Pose3D {
    std::string frame_id = "map";
    Vector3 position = Vector3::Zero();
    Quaternion orientation = Quaternion::Identity();
    Matrix6 covariance = Matrix6::Identity() * 1e9;
};

inline void to_json(nlohmann::json& j, const Pose3D& p) {
    j = {
        {"frame_id", p.frame_id},
        {"pos", {p.position.x(), p.position.y(), p.position.z()}},
        {"rot", {p.orientation.w(), p.orientation.x(), p.orientation.y(), p.orientation.z()}}
    };
}
inline void from_json(const nlohmann::json& j, Pose3D& p) {
    if(j.contains("frame_id")) p.frame_id = j.at("frame_id").get<std::string>();
    if(j.contains("pos")) { auto pos = j.at("pos"); p.position = Vector3(pos[0], pos[1], pos[2]); }
    if(j.contains("rot")) { auto rot = j.at("rot"); p.orientation = Quaternion(rot[0], rot[1], rot[2], rot[3]); }
}

struct SceneNode {
    std::string uuid;
    bool is_deleted = false;
    VectorClock vector_clock;
    std::map<std::string, double> semantic_alpha;
    Pose3D pose;
    std::string get_top_label() const {
        if (semantic_alpha.empty()) return "unknown";
        return semantic_alpha.begin()->first;
    }
};

struct Blob {
    std::string name;
    std::vector<uint8_t> data;
    std::string mime_type;
    std::vector<int64_t> shape;
    int64_t timestamp_us = 0;
    std::string checksum; // SHA256 Checksum (hexadecimal string)
    // Output the primitive output port name of the blob to be used by the port route.
    // Emptyly indicates that the port is not declared, and the consumption side selects it by the bottom mark.
    std::string source_port;
};

// -----------------------------------------------------------------------------
// Transfer Configuration
// -----------------------------------------------------------------------------
enum class TunnelType { WEBSOCKET, SHARED_MEMORY, RTSP, WEBRTC };

struct DataTunnelConfig {
    TunnelType type = TunnelType::WEBSOCKET;
    std::string topic;
    std::string remote_ip;
    int remote_port = 0;

    struct Endpoint { std::string ip; int port; };
    std::vector<Endpoint> fanout_targets;

    bool is_server = false;
    int qos = 0;
};

inline void from_json(const nlohmann::json& j, DataTunnelConfig& c) {
    if(j.contains("type")) {
        const auto& type = j.at("type");
        if (type.is_number_integer()) {
            int value=type.get<int>();
            if(value<0 || value>3) throw std::invalid_argument("unknown tunnel type");
            c.type=static_cast<TunnelType>(value);
        } else if (type.is_string()) {
            auto value=type.get<std::string>();
            if(value=="shm") c.type=TunnelType::SHARED_MEMORY;
            else if(value=="websocket" || value=="zenoh") c.type=TunnelType::WEBSOCKET;
            else if(value=="rtsp") c.type=TunnelType::RTSP;
            else if(value=="webrtc") c.type=TunnelType::WEBRTC;
            else throw std::invalid_argument("unknown tunnel type: "+value);
        } else throw std::invalid_argument("tunnel type must be a string or integer");
    }
    if(j.contains("topic")) j.at("topic").get_to(c.topic);
    if(j.contains("ip")) j.at("ip").get_to(c.remote_ip);
    if(j.contains("port")) j.at("port").get_to(c.remote_port);
    if(j.contains("server")) j.at("server").get_to(c.is_server);
    if(j.contains("qos")) j.at("qos").get_to(c.qos);

    if (j.contains("targets") && j["targets"].is_array()) {
        for (const auto& item : j["targets"]) {
            c.fanout_targets.push_back({item.value("ip", ""), item.value("port", 0)});
        }
    }
}

struct TransportConfig {
    std::string interface_ip = "0.0.0.0";
    std::string zenoh_mode = "peer";
    std::vector<std::string> zenoh_endpoints;

    // Zenoh session's listening port.
    //
    // The configuration is designed to allow the same machine to run multiple daemon (a prerequisite for multi-node E2E testing):
    // The second daemon will fail when the port dies. Production deployment usually does not have to change.
    int zenoh_listen_port = 7447;
    // A silent peer releases its transport queues after this lease.
    int zenoh_link_lease_ms = 3000;

    // Visible listening endpoint (network.zenoh.listen).
    // Single address listening for multi-net transfer nodes: e.g. calculator equipment to the robot cable network, WiFi to the WiFi.
    // Both ears are wired, so the robot (client) and the reverse calculator are connected. The elements can write the complete endpoint.
    // "tcp/192.168.50.2:7447", or raw IP "192.168.50.2" (corresponding listen_port).
    // Empty = old behavior. Interface_ip still decides the address for the heart rate report with the Worker return address.
    std::vector<std::string> zenoh_listen;

    bool link_monitor_enabled = true;
    int link_probe_interval_ms = 5000;
    int link_probe_timeout_ms = 300;
    int file_transfer_window = 1;

    // [Removed] Aiding_window_ms moved to CollabConfig

    std::string multicast_ip = "239.255.0.1";
    int multicast_port = 7788;
    double heartbeat_interval_ms = 100.0;
};

// -----------------------------------------------------------------------------
// Resource and link status
// -----------------------------------------------------------------------------
struct ResourceStatus {
    double cpu_usage = 0.0;
    std::map<std::string, double> xpu_utilization;
    double ram_usage = 0.0;
    int available_ram_mb = 0;
    double vram_usage = 0.0;
    int available_vram_mb = 0;
    // -1: no battery / unavailable telemetry; [0,1]: measured SOC.
    // Preserve struct layout and existing numeric wire format.
    double battery_soc = -1.0;
    bool battery_soc_known() const {
        return std::isfinite(battery_soc) && battery_soc >= 0.0 && battery_soc <= 1.0;
    }
    double temperature_c = 40.0;
    std::vector<std::string> loaded_models;
    bool cpu_measured = false;
    bool ram_measured = false;
    bool vram_measured = false;
    bool temperature_measured = false;
    std::string telemetry_source = "unknown";
    int64_t telemetry_sample_steady_ms = -1;
};

struct LinkState {
    double rtt_ms = 0.0;
    double packet_loss_rate = 0.0;
    double jitter_ms = 0.0;
    double bandwidth_mbps = 100.0;
    double bandwidth_std_mbps = 0.0;
    bool measured = false;
    bool bandwidth_measured = false;
    uint64_t probe_samples = 0;
    int64_t sample_age_ms = -1;
    int64_t probe_age_ms = -1;
    int64_t throughput_age_ms = -1;
    std::string last_probe_error;
    Vector3 relative_velocity = Vector3::Zero();
    double current_distance = 0.0;
};

struct PeerInfo {
    std::string uuid;
    std::string ip;
    int grpc_port;
    ResourceStatus status;
    LinkState link;
    // End-to-end group tabs (from grp field). auction candidate filters.
    std::vector<std::string> groups;
    // Opposite robotic model (from rv/rp field). auction candidate filter.
    std::string robot_vendor;
    std::string robot_product;
    // Opposite robot name (heart beat rn field), requirements.name for orientation.
    std::string robot_name;
    // CA Key System (from the heart beat role/kid field). role=="ca" identification key issuer.
    // kid is its current session key epoch; node side therefore finds CA and press the kid change key.
    std::string role;
    uint32_t key_id = 0;
    bool ready = true;
    bool starting = false;
};

// -----------------------------------------------------------------------------
// Collaboration and competition
// -----------------------------------------------------------------------------
namespace collab {

    struct TaskRequest {
        std::string task_id;
        std::string model_selector;
        double estimated_flops = 0.0;
        double energy_cost_joule = 0.0;
        double max_latency_ms = 500.0;
        int ttl = 0;
        std::string original_requester_uid;
        std::vector<std::string> semantic_tags;
        std::string preferred_backend;
        std::map<std::string, std::string> requirements;
        bool allow_primitive_transfer = false;
        nlohmann::json primitive_lock;
        std::function<bool()> cancelled; // coordinator-only, never serialized
    };

    struct BidResult {
        double score;
        std::string proposed_impl;
        std::string proposed_profile;

        static BidResult none() { return {0.0, "", ""}; }
    };

    struct AuctionResult {
        struct Winner {
            std::string uid;
            std::string ip;
            int port;
            double score;
            std::string selected_impl;
            std::string selected_profile;
        };
        bool successful = false;
        double winning_score = 0.0;
        std::string winner_uid;
        std::string winner_ip;
        int winner_port = 0;
        std::string winner_impl;
        std::string winner_profile;
        std::vector<Winner> coalition_winners;
        std::string failure_reason;
    };

    struct PeerNode {
        std::string uuid;
        std::string ip;
        int port;
        // Grouping labels (from /PeerInfo heart beats), auction candidate filters.
        std::vector<std::string> groups;
        bool ready = true;
        bool starting = false;
        // The robotic model (from the heart beat /PeerInfo transmissible), the auction candidate filter. Put it at the end.
        // Maintains the existing uuid, ip, port, group, ready, starting} initialization of aggregates.
        std::string robot_vendor;
        std::string robot_product;
        std::string robot_name;
    };

    struct StsaWeights {
        double alpha = 0.3; // Latency
        double beta = 0.2;  // Energy
        double gamma = 0.2; // Semantic
        double delta = 0.2; // Mobility
        double epsilon = 0.1; // Reliability
    };

    struct CollabConfig {
        StsaWeights weights;
        double min_battery_soc = 0.15;
        double silent_score_threshold = 0.0001;

        // [New] bid window period ( milliseconds )
        int bidding_window_ms = 50;
    };

} // namespace collab

} // namespace r2r
