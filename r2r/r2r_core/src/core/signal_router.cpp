/**
 * @file signal_router.cpp
 * @brief signal router achieved
 */

#include <r2r/core/signal_router.hpp>
#include <r2r/core/r2r_context.hpp>
#include <r2r/core/python_process_pool.hpp>
#include <r2r/transport/transport_manager.hpp>
#include <spdlog/spdlog.h>
#include <random>
#include <chrono>

namespace r2r {
namespace core {

SignalRouter::SignalRouter(R2RContext& context)
    : context_(context), transport_(nullptr) {
    spdlog::info("[SignalRouter] Initialized");
}

void SignalRouter::set_transport_manager(std::shared_ptr<r2r::transport::TransportManager> transport) {
    transport_ = transport;
    spdlog::info("[SignalRouter] TransportManager set for cross-node signal delivery");
}

// == sync, corrected by elderman ==

void SignalRouter::register_wire(const SignalWire& wire) {
    std::lock_guard<std::mutex> lock(wire_mutex_);

    auto key = std::make_tuple(wire.from_session, wire.from_step, wire.from_signal);
    wire_table_.insert({key, wire});

    spdlog::debug("[SignalRouter] Register wire: {}.{} -> {}.{} (ID: {})",
                 wire.from_step, wire.from_signal,
                 wire.to_step, wire.to_signal,
                 wire.wire_id.substr(0, 8));
}

void SignalRouter::register_global_signal(const std::string& global_name,
                                         const std::string& session_id,
                                         const std::string& step_id,
                                         const std::string& signal_name) {
    std::lock_guard<std::mutex> lock(namespace_mutex_);

    global_namespace_[global_name] = std::make_tuple(session_id, step_id, signal_name);

    spdlog::debug("[SignalRouter] Register global signal: '{}' -> {}.{}",
                 global_name, step_id, signal_name);
}

void SignalRouter::register_step_worker(const std::string& session_id,
                                       const std::string& step_id,
                                       int worker_id) {
    std::lock_guard<std::mutex> lock(worker_mutex_);

    auto key = std::make_pair(session_id, step_id);
    step_to_worker_[key] = worker_id;

    spdlog::debug("[SignalRouter] Register step worker: {}.{} -> Worker {}",
                 session_id, step_id, worker_id);
}

// ========== Run-time API ==========

void SignalRouter::emit_signal(const std::string& session_id,
                              const std::string& step_id,
                              const std::string& signal_name,
                              const nlohmann::json& data) {
    // Construct Signal Message
    SignalMessage msg;
    msg.signal_uuid = generate_uuid();
    msg.timestamp_us = get_timestamp_us();
    msg.from_session = session_id;
    msg.from_step = step_id;
    msg.from_node = context_.manifest().uuid;
    msg.from_signal = signal_name;
    msg.data = data;
    msg.signal_type = (signal_name.find("__") == 0) ? "system" : "user";
    msg.hop_count = 0;
    msg.route_path.push_back(context_.manifest().uuid);

    // Find Global Name
    {
        std::lock_guard<std::mutex> lock(namespace_mutex_);
        for (const auto& [global_name, tuple] : global_namespace_) {
            auto [ns_session, ns_step, ns_signal] = tuple;
            if (ns_session == session_id &&
                ns_step == step_id &&
                ns_signal == signal_name) {
                msg.global_name = global_name;
                break;
            }
        }
    }

    // Log
    spdlog::info("[Signal] EMIT | {} | {}.{} | UUID: {} | Data: {}",
                session_id, step_id, signal_name,
                msg.signal_uuid.substr(0, 8),
                data.dump());

    // Log to signal log
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        signal_log_.push_back(msg);

        // Limit Log Size
        if (signal_log_.size() > max_log_size_) {
            signal_log_.erase(signal_log_.begin(),
                            signal_log_.begin() + (signal_log_.size() - max_log_size_));
        }
    }

    // Update statistics
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        stats_.total_emitted++;
    }

    // If this is a global signal, broadcast to dispatcher via transport
    if (!msg.global_name.empty() && transport_) {
        spdlog::info("[Signal] Broadcasting global signal '{}' to scheduler", msg.global_name);
        transport_->broadcast_signal(msg.global_name, true);
    }

    // Route signal.
    route_signal(msg);
}

void SignalRouter::route_signal(const SignalMessage& msg) {
    // Find all wires listening to the signal.
    auto key = std::make_tuple(msg.from_session, msg.from_step, msg.from_signal);

    std::vector<SignalWire> wires;
    {
        std::lock_guard<std::mutex> lock(wire_mutex_);
        auto range = wire_table_.equal_range(key);
        for (auto it = range.first; it != range.second; ++it) {
            wires.push_back(it->second);
        }
    }

    if (wires.empty()) {
        spdlog::debug("[Signal] No listeners for {}.{}",
                     msg.from_step, msg.from_signal);
        return;
    }

    // Update statistics
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        stats_.total_routed += wires.size();
    }

    // All the connections.
    for (const auto& wire : wires) {
        // Fill Target Information
        SignalMessage routed_msg = msg;
        routed_msg.to_session = wire.to_session;
        routed_msg.to_step = wire.to_step;
        routed_msg.to_signal = wire.to_signal;

        // Find node of the target step
        std::string target_node = get_step_node(wire.to_session, wire.to_step);
        routed_msg.to_node = target_node;

        spdlog::info("[Signal] ROUTE | {} | {}.{} -> {}.{} | Wire: {}",
                    msg.from_session,
                    msg.from_step, msg.from_signal,
                    wire.to_step, wire.to_signal,
                    wire.wire_id.substr(0, 8));

        if (target_node.empty()) {
            spdlog::warn("[Signal] Target step not found: {}.{}",
                        wire.to_session, wire.to_step);

            std::lock_guard<std::mutex> lock(stats_mutex_);
            stats_.errors++;
            continue;
        }

        if (target_node == context_.manifest().uuid) {
            // Local delivery
            deliver_local_signal(routed_msg);
        } else {
            // Cross-Node Delivery
            deliver_remote_signal(routed_msg);
        }
    }
}

void SignalRouter::handle_remote_signal(const SignalMessage& msg) {
    spdlog::info("[Signal] RECV_REMOTE | {} | {}.{} -> {}.{} | UUID: {}",
                msg.to_session,
                msg.from_step, msg.from_signal,
                msg.to_step, msg.to_signal,
                msg.signal_uuid.substr(0, 8));

    // Log to Log
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        signal_log_.push_back(msg);

        if (signal_log_.size() > max_log_size_) {
            signal_log_.erase(signal_log_.begin(),
                            signal_log_.begin() + (signal_log_.size() - max_log_size_));
        }
    }

    // Local delivery
    deliver_local_signal(msg);
}

void SignalRouter::deliver_local_signal(const SignalMessage& msg) {
    // Worker for targeting steps
    int worker_id = get_step_worker(msg.to_session, msg.to_step);

    if (worker_id < 0) {
        spdlog::warn("[Signal] Target step worker not found: {}.{}",
                    msg.to_session, msg.to_step);

        std::lock_guard<std::mutex> lock(stats_mutex_);
        stats_.errors++;
        return;
    }

    spdlog::info("[Signal] DELIVER_LOCAL | {} | {}.{} -> Worker {} | UUID: {}",
                msg.to_session, msg.to_step, msg.to_signal,
                worker_id, msg.signal_uuid.substr(0, 8));

    // Send to Worker
    if (PythonProcessPool::instance().is_initialized()) {
        PythonProcessPool::instance().deliver_signal_to_worker(
            worker_id, msg.to_signal, msg.data, msg.to_json()
        );

        std::lock_guard<std::mutex> lock(stats_mutex_);
        stats_.local_delivered++;
    } else {
        spdlog::error("[Signal] Python process pool not initialized");

        std::lock_guard<std::mutex> lock(stats_mutex_);
        stats_.errors++;
    }
}

void SignalRouter::deliver_remote_signal(const SignalMessage& msg) {
    spdlog::info("[Signal] DELIVER_REMOTE | {} | {}.{} -> Node {} | UUID: {}",
                msg.to_session, msg.to_step, msg.to_signal,
                msg.to_node, msg.signal_uuid.substr(0, 8));

    // Check TransportManager for availability
    if (!transport_) {
        spdlog::error("[Signal] TransportManager not available for remote delivery");
        std::lock_guard<std::mutex> lock(stats_mutex_);
        stats_.errors++;
        return;
    }

    // Construct signal message parameters
    nlohmann::json signal_params = msg.to_json();

    // Sends a signal through the RPC mechanism (in __signal_deliver__)
    try {
        auto result = transport_->call_remote_primitive(
            msg.to_node,
            "__signal_deliver__",
            signal_params.dump(),
            "signal_router",
            {}  // The signal doesn't need blob.
        );

        if (result.success) {
            spdlog::debug("[Signal] Successfully sent signal to node {}", msg.to_node);
            std::lock_guard<std::mutex> lock(stats_mutex_);
            stats_.remote_delivered++;
        } else {
            spdlog::error("[Signal] Failed to send signal to node {}: {}",
                         msg.to_node, result.message);
            std::lock_guard<std::mutex> lock(stats_mutex_);
            stats_.errors++;
        }
    } catch (const std::exception& e) {
        spdlog::error("[Signal] Exception while sending signal to node {}: {}",
                     msg.to_node, e.what());
        std::lock_guard<std::mutex> lock(stats_mutex_);
        stats_.errors++;
    }
}

// ========== Query API ==========

std::vector<SignalRouter::SignalWire> SignalRouter::get_wires_from(
    const std::string& session_id,
    const std::string& step_id,
    const std::string& signal_name) const {

    std::lock_guard<std::mutex> lock(wire_mutex_);

    auto key = std::make_tuple(session_id, step_id, signal_name);
    auto range = wire_table_.equal_range(key);

    std::vector<SignalWire> wires;
    for (auto it = range.first; it != range.second; ++it) {
        wires.push_back(it->second);
    }

    return wires;
}

std::vector<SignalMessage> SignalRouter::get_signal_log(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(log_mutex_);

    if (session_id.empty()) {
        return signal_log_;
    }

    std::vector<SignalMessage> filtered;
    for (const auto& msg : signal_log_) {
        if (msg.from_session == session_id || msg.to_session == session_id) {
            filtered.push_back(msg);
        }
    }

    return filtered;
}

nlohmann::json SignalRouter::export_signal_flow(const std::string& session_id) const {
    auto logs = get_signal_log(session_id);

    nlohmann::json flow = nlohmann::json::array();
    for (const auto& msg : logs) {
        flow.push_back({
            {"from", msg.from_ref()},
            {"to", msg.to_ref()},
            {"timestamp", msg.timestamp_us},
            {"data", msg.data},
            {"uuid", msg.signal_uuid},
            {"global_name", msg.global_name},
            {"route_path", msg.route_path}
        });
    }

    return flow;
}

void SignalRouter::cleanup_session(const std::string& session_id) {
    spdlog::info("[SignalRouter] Cleaning up session: {}", session_id);

    // Clean up the link.
    {
        std::lock_guard<std::mutex> lock(wire_mutex_);
        for (auto it = wire_table_.begin(); it != wire_table_.end(); ) {
            const auto& [key, wire] = *it;
            auto [sess, step, sig] = key;
            if (sess == session_id || wire.to_session == session_id) {
                it = wire_table_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Clear Global Naming Space
    {
        std::lock_guard<std::mutex> lock(namespace_mutex_);
        for (auto it = global_namespace_.begin(); it != global_namespace_.end(); ) {
            auto [sess, step, sig] = it->second;
            if (sess == session_id) {
                it = global_namespace_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Clear Worker Map
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        for (auto it = step_to_worker_.begin(); it != step_to_worker_.end(); ) {
            if (it->first.first == session_id) {
                it = step_to_worker_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Clear Node Map
    {
        std::lock_guard<std::mutex> lock(node_mutex_);
        for (auto it = step_to_node_.begin(); it != step_to_node_.end(); ) {
            if (it->first.first == session_id) {
                it = step_to_node_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Note: Signal logs retained for audit, no clean-up
}

nlohmann::json SignalRouter::get_statistics() const {
    std::lock_guard<std::mutex> lock(stats_mutex_);

    return {
        {"total_emitted", stats_.total_emitted},
        {"total_routed", stats_.total_routed},
        {"local_delivered", stats_.local_delivered},
        {"remote_delivered", stats_.remote_delivered},
        {"errors", stats_.errors}
    };
}

// == sync, corrected by elderman == @elder_man

std::string SignalRouter::get_step_node(const std::string& session_id,
                                       const std::string& step_id) const {
    std::lock_guard<std::mutex> lock(node_mutex_);

    auto key = std::make_pair(session_id, step_id);
    auto it = step_to_node_.find(key);

    if (it != step_to_node_.end()) {
        return it->second;
    }

    // Default as Local Node
    return context_.manifest().uuid;
}

int SignalRouter::get_step_worker(const std::string& session_id,
                                 const std::string& step_id) const {
    std::lock_guard<std::mutex> lock(worker_mutex_);

    auto key = std::make_pair(session_id, step_id);
    auto it = step_to_worker_.find(key);

    if (it != step_to_worker_.end()) {
        return it->second;
    }

    return -1;
}

std::string SignalRouter::generate_uuid() const {
    static std::random_device rd;
    static std::mt19937 gen(rd());
    static std::uniform_int_distribution<> dis(0, 15);
    static const char* hex = "0123456789abcdef";

    std::string uuid = "sig_";
    for (int i = 0; i < 16; i++) {
        uuid += hex[dis(gen)];
    }

    return uuid;
}

int64_t SignalRouter::get_timestamp_us() const {
    return context_.time().get_time_us();
}

} // namespace core
} // namespace r2r
