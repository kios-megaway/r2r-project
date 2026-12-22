#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <zenoh.hxx>
#include <spdlog/spdlog.h>

namespace r2r::core {

/**
 * StreamManager - Management of task-level Stream resources
 *
 * Duties:
 * - Creates Zenoh Publisher/Subscriber for tasks
 * - Stream reading and writing request for Worker process
 * - Management of the Stream life cycle
 */
class StreamManager {
public:
    StreamManager() = default;
    ~StreamManager() = default;

    // No copy allowed
    StreamManager(const StreamManager&) = delete;
    StreamManager& operator=(const StreamManager&) = delete;

    /**
     * Registered output stream (create Zenoh Publisher)
     * @param session_id Task Session ID
     * @param step_id StepID
     * @param stream_id flow ID (e.g. "0")
     * @param zenoh_topic Zenoh theme name
     * @param zenoh_session Zenoh Session
     */
    bool register_output_stream(
        const std::string& session_id,
        const std::string& step_id,
        const std::string& stream_id,
        const std::string& zenoh_topic,
        std::shared_ptr<zenoh::Session> zenoh_session
    );

    /**
     * Register input stream (create Zenoh Subscriber)
     * @param session_id Task Session ID
     * @param step_id StepID
     * @param stream_id flow ID (e.g. "0")
     * @param zenoh_topic Zenoh theme name
     * @param zenoh_session Zenoh Session
     */
    bool register_input_stream(
        const std::string& session_id,
        const std::string& step_id,
        const std::string& stream_id,
        const std::string& zenoh_topic,
        std::shared_ptr<zenoh::Session> zenoh_session
    );

    /**
     * Processing of Worker writing requests (published to Zenoh)
     * @param session_id Task Session ID
     * @param step_id StepID
     * @param stream_id flow ID
     * Data to be written by @param data
     * @return Success
     */
    bool handle_stream_write(
        const std::string& session_id,
        const std::string& step_id,
        const std::string& stream_id,
        const std::vector<char>& data
    );

    /**
     * Processing of Worker requests for reading (received from Zenoh)
     * @param session_id Task Session ID
     * @param step_id StepID
     * @param stream_id flow ID
     * @param timeout_ms timeout (ms)
     * @return readable data (empty indicates timeout or failure)
     */
    std::vector<char> handle_stream_read(
        const std::string& session_id,
        const std::string& step_id,
        const std::string& stream_id,
        int timeout_ms
    );

    /**
     * Clear all Stream resources for sessions
     * @param session_id Task Session ID
     */
    void cleanup_session(const std::string& session_id);

    /**
     * Access to Stream statistics
     */
    struct StreamStats {
        size_t total_output_streams = 0;
        size_t total_input_streams = 0;
        size_t total_writes = 0;
        size_t total_reads = 0;
        size_t total_bytes_written = 0;
        size_t total_bytes_read = 0;
    };
    StreamStats get_stats() const;

private:
    // Output stream information
    struct OutputStreamInfo {
        std::string zenoh_topic;
        std::shared_ptr<zenoh::Publisher> publisher;
        size_t write_count = 0;
        size_t bytes_written = 0;
    };

    // Input flow information
    struct InputStreamInfo {
        std::string zenoh_topic;
        std::shared_ptr<zenoh::Subscriber> subscriber;
        std::vector<std::vector<char>> buffer;  // Receive buffer zone
        std::mutex buffer_mutex;
        size_t read_count = 0;
        size_t bytes_read = 0;
    };

    // Generate Stream keys
    std::string make_key(
        const std::string& session_id,
        const std::string& step_id,
        const std::string& stream_id
    ) const {
        return session_id + "/" + step_id + "/" + stream_id;
    }

    // Output Stream Map
    std::unordered_map<std::string, OutputStreamInfo> output_streams_;
    mutable std::mutex output_mutex_;

    // Enter flow map
    // unique_ptr holds: InputStreamInfo with std::mutex, not a copy of the / move,
    // Unable to assign value directly as map type; also to ensure that the address is stable so that subscriptions back to hold a raw pointer
    std::unordered_map<std::string, std::unique_ptr<InputStreamInfo>> input_streams_;
    mutable std::mutex input_mutex_;
};

} // namespace r2r::core
