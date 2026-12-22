/**
 * @file signal_router.hpp
 * @brief signal router
 *
 * Responsible for the registration, route and delivery of signals to support local and cross-point transtask.
 */

#pragma once

#include <r2r/core/signal_message.hpp>
#include <map>
#include <set>
#include <tuple>
#include <mutex>
#include <memory>
#include <functional>

namespace r2r {
namespace core {

// Forward Declaration
class R2RContext;

}
}

namespace r2r {
namespace transport {
class TransportManager;
}
}

namespace r2r {
namespace core {

/**
 * @brief signal router
 *
 * Core functions:
 * 1. manage signal connection (wire) registration
 * 2. route signal to target monitor.
 * 3. handles local and cross-node delivery
 * 4. records the history of signals for tracking
 */
class SignalRouter {
public:
    /**
     * @brief signal connection configuration
     */
    struct SignalWire {
        // Source
        std::string from_session;
        std::string from_step;
        std::string from_signal;

        // Objective
        std::string to_session;
        std::string to_step;
        std::string to_signal;

        // Metadata
        std::string wire_id;           ///< Connect ID (for debugging)
        bool is_system_signal;         ///< Is there a system signal?
        nlohmann::json data_mapping;   ///< data field map (preset)

        /**
         * @brief sequence to JSON
         */
        nlohmann::json to_json() const {
            return {
                {"wire_id", wire_id},
                {"from_session", from_session},
                {"from_step", from_step},
                {"from_signal", from_signal},
                {"to_session", to_session},
                {"to_step", to_step},
                {"to_signal", to_signal},
                {"is_system_signal", is_system_signal},
                {"data_mapping", data_mapping}
            };
        }
    };

    explicit SignalRouter(R2RContext& context);
    ~SignalRouter() = default;

    /**
     * @brief Setup TransportManager (for cross-node signal transtask)
     * @param transport TransportManager Pointer
     */
    void set_transport_manager(std::shared_ptr<r2r::transport::TransportManager> transport);

    // == sync, corrected by elderman ==

    /**
     * @brief registered signal connection
     * @paramwire Connection Configuration
     */
    void register_wire(const SignalWire& wire);

    /**
     * @brief Registered Global Signal Name
     * @param global_name global signal name
     * @param session_id Session ID
     * @param step_id StepID
     * @param signal_name original signal name
     */
    void register_global_signal(const std::string& global_name,
                               const std::string& session_id,
                               const std::string& step_id,
                               const std::string& signal_name);

    /**
     * The @brief registration step to the Worker map
     * @param session_id Session ID
     * @param step_id StepID
     * @param worker_id Worker ID
     */
    void register_step_worker(const std::string& session_id,
                             const std::string& step_id,
                             int worker_id);

    // ========== Run-time API ==========

    /**
     * @brief sends a signal (as called in original)
     * @param session_id Session ID
     * @param step_id StepID
     * @param signal_name signal name
     * @param data signal data
     */
    void emit_signal(const std::string& session_id,
                    const std::string& step_id,
                    const std::string& signal_name,
                    const nlohmann::json& data = nlohmann::json::object());

    /**
     * @brief route signal to target monitor.
     * @param msg signal message
     */
    void route_signal(const SignalMessage& msg);

    /**
     * @brief process incoming remote signals
     * @param msg signal message
     */
    void handle_remote_signal(const SignalMessage& msg);

    // ========== Query API ==========

    /**
     * @brief secures all connections from specified sources
     */
    std::vector<SignalWire> get_wires_from(const std::string& session_id,
                                           const std::string& step_id,
                                           const std::string& signal_name) const;

    /**
     * @brief Retrieving signal history
     * @param session_id Session ID (empty for all sessions)
     */
    std::vector<SignalMessage> get_signal_log(const std::string& session_id = "") const;

    /**
     * @brief Export Flow Map (for visualization)
     * @param session_id Session ID
     */
    nlohmann::json export_signal_flow(const std::string& session_id) const;

    /**
     * @brief clears links and logs associated with sessions
     * @param session_id Session ID
     */
    void cleanup_session(const std::string& session_id);

    // == sync, corrected by elderman == @elder_man

    /**
     * @brief Access to statistical information
     */
    nlohmann::json get_statistics() const;

private:
    /**
     * @brief delivers local signals
     */
    void deliver_local_signal(const SignalMessage& msg);

    /**
     * @brief delivers a remote signal
     */
    void deliver_remote_signal(const SignalMessage& msg);

    /**
     * @brief Finds the nodes of the steps
     */
    std::string get_step_node(const std::string& session_id,
                             const std::string& step_id) const;

    /**
     * @brief, find the corresponding Worker ID
     */
    int get_step_worker(const std::string& session_id,
                       const std::string& step_id) const;

    /**
     * @brief Generate UUID
     */
    std::string generate_uuid() const;

    /**
     * @brief get the current time stamp (microseconds)
     */
    int64_t get_timestamp_us() const;

private:
    R2RContext& context_;
    std::shared_ptr<r2r::transport::TransportManager> transport_;

    // Signal connection table: (session, from_step, from_signal) -> [wires]
    mutable std::mutex wire_mutex_;
    std::multimap<std::tuple<std::string, std::string, std::string>, SignalWire> wire_table_;

    // Global signal namespace: global_name- > (session, step, signature)
    mutable std::mutex namespace_mutex_;
    std::map<std::string, std::tuple<std::string, std::string, std::string>> global_namespace_;

    // Map to Worker: (session, step) ->worker_id
    mutable std::mutex worker_mutex_;
    std::map<std::pair<std::string, std::string>, int> step_to_worker_;

    // Map of step to node: (session, step) - >node_uuid
    mutable std::mutex node_mutex_;
    std::map<std::pair<std::string, std::string>, std::string> step_to_node_;

    // Signal log (for tracking and debugging)
    mutable std::mutex log_mutex_;
    std::vector<SignalMessage> signal_log_;
    size_t max_log_size_ = 10000;  ///Maximum number of < log entries

    // Statistical information
    mutable std::mutex stats_mutex_;
    struct {
        uint64_t total_emitted = 0;
        uint64_t total_routed = 0;
        uint64_t local_delivered = 0;
        uint64_t remote_delivered = 0;
        uint64_t errors = 0;
    } stats_;
};

} // namespace core
} // namespace r2r
