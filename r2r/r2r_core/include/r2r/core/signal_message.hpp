/**
 * @file signal_message.hpp
 * @brief Signal Message Data Structure
 *
 * Defines the message format to be transmitted in the signal system, which contains complete tracking information on sources, purposes, route, etc.
 */

#pragma once

#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace r2r {
namespace core {

/**
 * @brief signal message
 *
 * Carrys complete context information of the signal for tracking, debugging and route.
 */
struct SignalMessage {
    // == sync, corrected by elderman == @elder_man
    std::string signal_uuid;          ///< only signal ID
    int64_t timestamp_us;             ///< sent time stamp (microseconds)

    // == sync, corrected by elderman == @elder_man
    std::string from_session;         ///< Source Session ID
    std::string from_step;            ///< Source Step ID
    std::string from_node;            ///< Source Node UUID
    std::string from_signal;          ///< original sign name (e. g. "model_loaded")

    // ========== Target Information ==========
    std::string to_session;           ///< Target Session ID
    std::string to_step;              ///< Target Step ID
    std::string to_node;              ///< Target Node UUID
    std::string to_signal;            ///< Target listening slots (e.g. "cancer")

    // == sync, corrected by elderman == @elder_man
    std::string global_name;          ///< global signal name (if renamed through emits)
    std::vector<std::string> route_path;  ///< Route Path (node UUID list)

    // ========== data payload ==========
    nlohmann::json data;              ///< Data on signal carrying

    // == sync, corrected by elderman == @elder_man
    std::string signal_type;          ///< Signal Type: system / user
    int hop_count;                    ///< jumps (transtasks across nodes)

    /**
     * @brief sequence to JSON
     */
    nlohmann::json to_json() const {
        return {
            {"signal_uuid", signal_uuid},
            {"timestamp_us", timestamp_us},
            {"from_session", from_session},
            {"from_step", from_step},
            {"from_node", from_node},
            {"from_signal", from_signal},
            {"to_session", to_session},
            {"to_step", to_step},
            {"to_node", to_node},
            {"to_signal", to_signal},
            {"global_name", global_name},
            {"route_path", route_path},
            {"data", data},
            {"signal_type", signal_type},
            {"hop_count", hop_count}
        };
    }

    /**
     * @brief deserialization from JSON
     */
    static SignalMessage from_json(const nlohmann::json& j) {
        SignalMessage msg;
        msg.signal_uuid = j.value("signal_uuid", "");
        msg.timestamp_us = j.value("timestamp_us", 0L);
        msg.from_session = j.value("from_session", "");
        msg.from_step = j.value("from_step", "");
        msg.from_node = j.value("from_node", "");
        msg.from_signal = j.value("from_signal", "");
        msg.to_session = j.value("to_session", "");
        msg.to_step = j.value("to_step", "");
        msg.to_node = j.value("to_node", "");
        msg.to_signal = j.value("to_signal", "");
        msg.global_name = j.value("global_name", "");
        msg.route_path = j.value("route_path", std::vector<std::string>{});
        msg.data = j.value("data", nlohmann::json::object());
        msg.signal_type = j.value("signal_type", "user");
        msg.hop_count = j.value("hop_count", 0);
        return msg;
    }

    /**
     * @brief Retrieving full reference name of the signal
     * Reference to @return "step.signal" format
     */
    std::string from_ref() const {
        return from_step + "." + from_signal;
    }

    /**
     * @brief Retrieving target full reference name
     * Reference to @return "step.signal" format
     */
    std::string to_ref() const {
        return to_step + "." + to_signal;
    }

    /**
     * @brief check for system signals.
     */
    bool is_system_signal() const {
        return from_signal.find("__") == 0;
    }
};

} // namespace core
} // namespace r2r
