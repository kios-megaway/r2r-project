#include "r2r/transport/transport_layer.hpp"
#include <spdlog/spdlog.h>
#include <chrono>
#include <cstring>
#include <vector>
#include <numeric>
#include <cmath>
#include <iostream>

#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>

namespace r2r::transport {

// Auxiliary function: Acquiring steady-state time seconds
static double now_sec() {
    using namespace std::chrono;
    return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
}

TransportLayer::TransportLayer(const TransportConfig& config, int local_grpc_port, const std::string& local_uuid, std::shared_ptr<r2r::core::R2RContext> context)
    : config_(config), local_grpc_port_(local_grpc_port), local_uuid_(local_uuid), context_(context) {

    if (!init_socket()) {
        spdlog::error("[UDP] Failed to initialize socket");
    }
}

TransportLayer::~TransportLayer() {
    stop();
    if (sockfd_ >= 0) close(sockfd_);
}

void TransportLayer::start() {
    if (running_) return;
    running_ = true;

    send_thread_ = std::thread(&TransportLayer::send_loop, this);
    recv_thread_ = std::thread(&TransportLayer::receive_loop, this);

    spdlog::info("[Transport] R2R-Live (UDP) started on {}:{}", config_.multicast_ip, config_.multicast_port);
}

void TransportLayer::stop() {
    if (!running_) return;
    running_ = false;

    if (send_thread_.joinable()) send_thread_.join();
    if (recv_thread_.joinable()) recv_thread_.join();

    spdlog::debug("TransportLayer (UDP) stopped.");
}

void TransportLayer::update_local_state(const ResourceStatus& res, const Pose3D& pose, const Vector3& vel) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    local_res_ = res;
    local_pose_ = pose;
    local_vel_ = vel;
}

void TransportLayer::set_signal_handler(SignalHandler handler) {
    std::lock_guard<std::mutex> lock(signal_mutex_);
    signal_handler_ = handler;
}

// [New] Radio signal
void TransportLayer::broadcast_signal(const std::string& signal_uuid, bool success) {
    if (sockfd_ < 0) return;

    SignalPacket packet;
    std::memset(&packet, 0, sizeof(packet));
    std::memcpy(packet.magic, "SIG1", 4);

    std::strncpy(packet.source_uid, local_uuid_.c_str(), 36);
    packet.source_uid[36] = '\0';

    std::strncpy(packet.signal_uuid, signal_uuid.c_str(), 36);
    packet.signal_uuid[36] = '\0';

    packet.status = success ? 1 : 0;
    packet.timestamp_us = context_->time().get_time_us();

    // Send
    sendto(sockfd_, &packet, sizeof(packet), 0,
           (struct sockaddr*)&multicast_addr_, sizeof(multicast_addr_));

    spdlog::debug("[UDP] Broadcast Signal: {} (Status: {})", signal_uuid, success);
}

bool TransportLayer::init_socket() {
    sockfd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd_ < 0) return false;

    int reuse = 1;
    if (setsockopt(sockfd_, SOL_SOCKET, SO_REUSEADDR, (char*)&reuse, sizeof(reuse)) < 0) {
        spdlog::warn("[UDP] Failed to set SO_REUSEADDR");
    }

    struct sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(config_.multicast_port);

    if (bind(sockfd_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        spdlog::error("[UDP] Bind failed");
        return false;
    }

    std::memset(&multicast_addr_, 0, sizeof(multicast_addr_));
    multicast_addr_.sin_family = AF_INET;
    multicast_addr_.sin_addr.s_addr = inet_addr(config_.multicast_ip.c_str());
    multicast_addr_.sin_port = htons(config_.multicast_port);

    join_multicast_group();

    char loop = 1;
    setsockopt(sockfd_, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

    return true;
}

void TransportLayer::join_multicast_group() {
    struct ip_mreq mreq;
    mreq.imr_multiaddr.s_addr = inet_addr(config_.multicast_ip.c_str());
    if (config_.interface_ip.empty() || config_.interface_ip == "0.0.0.0") {
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    } else {
        mreq.imr_interface.s_addr = inet_addr(config_.interface_ip.c_str());
    }
    setsockopt(sockfd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, (char*)&mreq, sizeof(mreq));
}

// -----------------------------------------------------------------------------
// Send cycle ( maintains heartbeat )
// -----------------------------------------------------------------------------
void TransportLayer::send_loop() {
    LivePacket packet;
    std::memset(&packet, 0, sizeof(packet));
    std::memcpy(packet.magic, "R2R1", 4);
    std::strncpy(packet.uuid, local_uuid_.c_str(), 36);
    packet.uuid[36] = '\0';
    packet.grpc_port = local_grpc_port_;

    while (running_) {
        // 1. Filling Cluster Timestamp
        packet.timestamp_us = context_->time().get_time_us();
        auto now_steady = std::chrono::steady_clock::now();

        // 2. Fill in Echo information
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            if (!peers_.empty()) {
                if (next_echo_peer_idx_ >= peers_.size()) next_echo_peer_idx_ = 0;

                auto it = peers_.begin();
                std::advance(it, next_echo_peer_idx_);

                std::strncpy(packet.echo_uuid, it->first.c_str(), 36);
                packet.echo_uuid[36] = '\0';
                packet.echo_ts_us = it->second.last_remote_ts_us;

                auto duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    now_steady - it->second.last_arrival_steady
                ).count();

                if (duration_us > 2000000000) duration_us = 2000000000;
                packet.echo_hold_time_us = static_cast<int32_t>(duration_us);

                next_echo_peer_idx_++;
            } else {
                packet.echo_uuid[0] = '\0';
                packet.echo_ts_us = 0;
                packet.echo_hold_time_us = 0;
            }
        }

        // 3. Fill in local status
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            packet.pos_x = local_pose_.position.x();
            packet.pos_y = local_pose_.position.y();
            packet.pos_z = local_pose_.position.z();
            packet.battery = local_res_.battery_soc;
        }

        sendto(sockfd_, &packet, sizeof(packet), 0,
               (struct sockaddr*)&multicast_addr_, sizeof(multicast_addr_));

        std::this_thread::sleep_for(std::chrono::milliseconds((int)config_.heartbeat_interval_ms));
    }
}

// -----------------------------------------------------------------------------
// Receiving cycle (distinguishing heartbeat and signal pack)
// -----------------------------------------------------------------------------
void TransportLayer::receive_loop() {
    // Use a big enough buffer to receive different types of packages
    char buffer[1024];
    struct sockaddr_in sender_addr;
    socklen_t addr_len = sizeof(sender_addr);

    struct timeval tv; tv.tv_sec = 1; tv.tv_usec = 0;
    setsockopt(sockfd_, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof tv);

    while (running_) {
        int n = recvfrom(sockfd_, buffer, sizeof(buffer), 0, (struct sockaddr*)&sender_addr, &addr_len);

        auto arrival_steady = std::chrono::steady_clock::now();

        if (n > 4) {
            // std::cout << "[UDP DEBUG] Recv " << n << " bytes: " << buffer << std::endl;
            // [Case 1] Cardiac bag R2R1
            if (std::strncmp(buffer, "R2R1", 4) == 0 && n >= sizeof(LivePacket)) {
                LivePacket* packet = reinterpret_cast<LivePacket*>(buffer);
                std::string remote_uuid = packet->uuid;
                if (remote_uuid == local_uuid_) continue;

                std::lock_guard<std::mutex> lock(peers_mutex_);
                auto& entry = peers_[remote_uuid];

                int64_t transport_delay_us = 1000;
                if (entry.info.link.rtt_ms > 0.01) {
                    transport_delay_us = static_cast<int64_t>((entry.info.link.rtt_ms * 1000.0) / 2.0);
                    if (transport_delay_us > 500000) transport_delay_us = 500000;
                }

                context_->time().adjust_from_peer(packet->timestamp_us, transport_delay_us);

                char sender_ip[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, &(sender_addr.sin_addr), sender_ip, INET_ADDRSTRLEN);

                entry.info.uuid = remote_uuid;
                entry.info.ip = sender_ip;
                entry.info.grpc_port = packet->grpc_port;
                entry.info.status.battery_soc = packet->battery;
                entry.last_seen = arrival_steady;

                entry.last_arrival_steady = arrival_steady;
                entry.last_remote_ts_us = packet->timestamp_us;

                if (std::string(packet->echo_uuid) == local_uuid_) {
                    int64_t now_us = context_->time().get_time_us();
                    int64_t raw_rtt_us = now_us - packet->echo_ts_us;
                    int64_t net_rtt_us = raw_rtt_us - packet->echo_hold_time_us;

                    if (net_rtt_us < 100) net_rtt_us = 100;
                    if (net_rtt_us < 5000000) {
                        double new_rtt_ms = net_rtt_us / 1000.0;
                        if (entry.info.link.rtt_ms < 0.001) {
                            entry.info.link.rtt_ms = new_rtt_ms;
                        } else {
                            entry.info.link.rtt_ms = 0.3 * new_rtt_ms + 0.7 * entry.info.link.rtt_ms;
                        }
                        entry.info.link.jitter_ms = std::abs(new_rtt_ms - entry.info.link.rtt_ms);
                    }
                }
            }
            // [Case 2] Signal pack SIG1 (New)
            else if (std::strncmp(buffer, "SIG1", 4) == 0 && n >= sizeof(SignalPacket)) {
                SignalPacket* packet = reinterpret_cast<SignalPacket*>(buffer);

                // Locally sent also needs to be processed (Loopback) to trigger local tasks
                // But normally, UDP Multicast Loopback has been processed by the kernel.
                // If you need to filter yourself, you can judge source_uid here.

                std::string sid(packet->signal_uuid);
                std::string src(packet->source_uid);
                bool status = (packet->status == 1);

                // Trigger the echo.
                {
                    std::lock_guard<std::mutex> lock(signal_mutex_);
                    if (signal_handler_) {
                        signal_handler_(sid, status, src);
                    }
                }
            }
        }
    }
}

std::vector<r2r::PeerInfo> TransportLayer::get_active_peers() const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    std::vector<r2r::PeerInfo> result;
    auto now = std::chrono::steady_clock::now();

    for (auto it = peers_.begin(); it != peers_.end();) {
        auto duration = std::chrono::duration_cast<std::chrono::seconds>(now - it->second.last_seen).count();
        if (duration < 5) {
            result.push_back(it->second.info);
            ++it;
        } else {
            ++it;
        }
    }
    return result;
}

} // namespace r2r::transport
