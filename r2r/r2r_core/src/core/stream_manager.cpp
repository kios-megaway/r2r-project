#include "r2r/core/stream_manager.hpp"
#include <chrono>
#include <thread>

namespace r2r::core {

namespace z = zenoh;

bool StreamManager::register_output_stream(
    const std::string& session_id,
    const std::string& step_id,
    const std::string& stream_id,
    const std::string& zenoh_topic,
    std::shared_ptr<zenoh::Session> zenoh_session
) {
    std::lock_guard<std::mutex> lock(output_mutex_);

    std::string key = make_key(session_id, step_id, stream_id);

    if (output_streams_.find(key) != output_streams_.end()) {
        spdlog::warn("[StreamManager] Output stream already exists: {}", key);
        return false;
    }

    try {
        // Create Zenoh Publisher
        auto pub_var = zenoh_session->declare_publisher(zenoh_topic);
        auto pub = std::make_shared<z::Publisher>(z::expect(std::move(pub_var)));

        OutputStreamInfo info;
        info.zenoh_topic = zenoh_topic;
        info.publisher = pub;

        output_streams_[key] = std::move(info);

        spdlog::info("[StreamManager] Registered output stream: {} -> topic: {}",
                     key, zenoh_topic);
        return true;

    } catch (const std::exception& e) {
        spdlog::error("[StreamManager] Failed to create publisher for {}: {}",
                      key, e.what());
        return false;
    }
}

bool StreamManager::register_input_stream(
    const std::string& session_id,
    const std::string& step_id,
    const std::string& stream_id,
    const std::string& zenoh_topic,
    std::shared_ptr<zenoh::Session> zenoh_session
) {
    std::lock_guard<std::mutex> lock(input_mutex_);

    std::string key = make_key(session_id, step_id, stream_id);

    if (input_streams_.find(key) != input_streams_.end()) {
        spdlog::warn("[StreamManager] Input stream already exists: {}", key);
        return false;
    }

    try {
        auto info = std::make_unique<InputStreamInfo>();
        info->zenoh_topic = zenoh_topic;

        // Call back to hold InputStreamInfo raw pointer: unique_ptr ensures that the object's address is stable, and that the target's address is stable.
        // Avoid unlocked search of input_streams_ in Zenoh return thread
        InputStreamInfo* info_ptr = info.get();

        // Create Zenoh Subscriber, switchback to save data in the buffer zone
        auto sub_var = zenoh_session->declare_subscriber(
            zenoh_topic,
            [info_ptr, key](const z::Sample& sample) {
                std::string_view sv = sample.get_payload().as_string_view();
                std::vector<char> data(sv.begin(), sv.end());

                std::lock_guard<std::mutex> buf_lock(info_ptr->buffer_mutex);
                info_ptr->buffer.push_back(std::move(data));
                spdlog::debug("[StreamManager] Received data for {}, buffer size: {}",
                             key, info_ptr->buffer.size());
            }
        );

        info->subscriber = std::make_shared<z::Subscriber>(z::expect(std::move(sub_var)));
        input_streams_[key] = std::move(info);

        spdlog::info("[StreamManager] Registered input stream: {} -> topic: {}",
                     key, zenoh_topic);
        return true;

    } catch (const std::exception& e) {
        spdlog::error("[StreamManager] Failed to create subscriber for {}: {}",
                      key, e.what());
        return false;
    }
}

bool StreamManager::handle_stream_write(
    const std::string& session_id,
    const std::string& step_id,
    const std::string& stream_id,
    const std::vector<char>& data
) {
    std::lock_guard<std::mutex> lock(output_mutex_);

    std::string key = make_key(session_id, step_id, stream_id);
    auto it = output_streams_.find(key);

    if (it == output_streams_.end()) {
        spdlog::warn("[StreamManager] Output stream not found: {}", key);
        return false;
    }

    try {
        // Release data through Zenoh
        it->second.publisher->put(std::string_view(data.data(), data.size()));

        // Update statistics
        it->second.write_count++;
        it->second.bytes_written += data.size();

        spdlog::debug("[StreamManager] Published {} bytes to {}", data.size(), key);
        return true;

    } catch (const std::exception& e) {
        spdlog::error("[StreamManager] Failed to publish to {}: {}", key, e.what());
        return false;
    }
}

std::vector<char> StreamManager::handle_stream_read(
    const std::string& session_id,
    const std::string& step_id,
    const std::string& stream_id,
    int timeout_ms
) {
    std::string key = make_key(session_id, step_id, stream_id);

    // Find Input Streams
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        auto it = input_streams_.find(key);
        if (it == input_streams_.end()) {
            spdlog::warn("[StreamManager] Input stream not found: {}", key);
            return {};
        }
    }

    // Waiting for data to arrive (with timeout)
    auto start_time = std::chrono::steady_clock::now();
    while (true) {
        {
            std::lock_guard<std::mutex> lock(input_mutex_);
            auto it = input_streams_.find(key);
            if (it != input_streams_.end()) {
                InputStreamInfo& info = *it->second;
                std::lock_guard<std::mutex> buf_lock(info.buffer_mutex);

                // If there's data in the buffer zone, take out the first one.
                if (!info.buffer.empty()) {
                    std::vector<char> data = std::move(info.buffer.front());
                    info.buffer.erase(info.buffer.begin());

                    // Update statistics
                    info.read_count++;
                    info.bytes_read += data.size();

                    spdlog::debug("[StreamManager] Read {} bytes from {}", data.size(), key);
                    return data;
                }
            }
        }

        // Check timeout
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_time
        ).count();

        if (elapsed >= timeout_ms) {
            spdlog::debug("[StreamManager] Read timeout for {} after {}ms", key, timeout_ms);
            return {};
        }

        // Short hibernation to avoid busy waiting.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void StreamManager::cleanup_session(const std::string& session_id) {
    spdlog::info("[StreamManager] Cleaning up session: {}", session_id);

    // Clear Output Stream
    {
        std::lock_guard<std::mutex> lock(output_mutex_);
        auto it = output_streams_.begin();
        while (it != output_streams_.end()) {
            if (it->first.find(session_id + "/") == 0) {
                spdlog::debug("[StreamManager] Removing output stream: {}", it->first);
                it = output_streams_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Clear input stream
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        auto it = input_streams_.begin();
        while (it != input_streams_.end()) {
            if (it->first.find(session_id + "/") == 0) {
                spdlog::debug("[StreamManager] Removing input stream: {}", it->first);
                it = input_streams_.erase(it);
            } else {
                ++it;
            }
        }
    }

    spdlog::info("[StreamManager] Session cleanup complete: {}", session_id);
}

StreamManager::StreamStats StreamManager::get_stats() const {
    StreamStats stats;

    {
        std::lock_guard<std::mutex> lock(output_mutex_);
        stats.total_output_streams = output_streams_.size();
        for (const auto& [key, info] : output_streams_) {
            stats.total_writes += info.write_count;
            stats.total_bytes_written += info.bytes_written;
        }
    }

    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        stats.total_input_streams = input_streams_.size();
        for (const auto& [key, info] : input_streams_) {
            std::lock_guard<std::mutex> buf_lock(info->buffer_mutex);
            stats.total_reads += info->read_count;
            stats.total_bytes_read += info->bytes_read;
        }
    }

    return stats;
}

} // namespace r2r::core
