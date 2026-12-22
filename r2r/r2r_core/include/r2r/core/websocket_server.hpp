/**
 * @file websocket_server.hpp
 * @briefWebSocket Server Achieved
 */

#pragma once

#include <string>
#include <memory>
#include <functional>
#include <map>
#include <queue>
#include <mutex>
#include <atomic>
#include <thread>

// libwebsockets headers
#include <libwebsockets.h>

#include <r2r/core/daemon_protocol.hpp>
#include <nlohmann/json.hpp>

namespace r2r {
namespace core {

using json = nlohmann::json;

/**
 * @brief WebSocket Connect Session
 */
struct WebSocketSession {
    struct lws* wsi = nullptr;
    std::string remote_addr;
    std::mutex queue_mutex;
    std::queue<std::string> send_queue;
    // lws RX callbacks may split one message even without explicit WS fragmentation.
    // Service-thread owned; incomplete messages never reach the command handler.
    std::string receive_buffer;
    static constexpr size_t kMaxMessageBytes = 4 * 1024 * 1024;
    // Whether the connection is still alive. LWS_CALLBACK_CLOSED contains false (pre-removal from sessions_).
    // Current worker thread with shared_ptr for session, Query it: Change false, the client has been disconnected
    // (Ctrl+C/ kills CLI) and then aborts the transtask. Compared with shared_ptr + this tag instead of raw wsi,
    // Quits the wsi pointer miscalculated by the re-use of the new connection after the connection is closed.
    std::atomic<bool> alive{true};
    std::atomic<bool> may_receive_events{false};
};

/**
 * @briefWebSocket Server Configuration
 */
struct WebSocketServerConfig {
    std::string host = "127.0.0.1";
    uint16_t port = 8765;
    bool use_ssl = false;
    std::string cert_path;
    std::string key_path;
    int max_connections = 100;
};

/**
 * @briefWebSocket Server
 *
 * Provide WebSocket interface to support the same command protocol as DaemonServer
 */
class WebSocketServer {
public:
    /**
     * @brief construction function
     */
    explicit WebSocketServer(const WebSocketServerConfig& config);

    /**
     * @brief Parsing Function
     */
    ~WebSocketServer();

    /**
     * @brief Set Command Processor
     */
    void set_command_handler(std::function<DaemonResponse(const DaemonCommand&)> handler);

    // Fluid command processor. Different from command_handler_: It runs in the ** independent worker circuit **.
    // lws service thread) and use emit to return the intermediate progress frame (is_final:false) in real time
    // Push to the client; the return value is the final frame (is_final:true). emit returns the false that the connection has been disconnected
    // (For use by Ctrl+C/ to kill CLI to trigger transtask abort). Which commands are drifting are determined by is_streaming.
    using ProgressEmit = std::function<bool(const DaemonResponse&)>;
    void set_streaming_command_handler(
        std::function<DaemonResponse(const DaemonCommand&, const ProgressEmit&)> handler) {
        streaming_command_handler_ = std::move(handler);
    }
    // Determines whether a particular command needs a fluid (multi-frame progress) path.
    void set_streaming_predicate(std::function<bool(const std::string&)> pred) {
        is_streaming_ = std::move(pred);
    }

    /**
     * @brief Launch Server
     */
    bool start();

    /**
     * @brief Stop Server
     */
    void stop();

    /**
     * @brief check the server is running
     */
    bool is_running() const { return running_.load(); }

    /**
     * @brief broadcast events to all connected clients
     */
    void broadcast_event(const DaemonEvent& event);
    // Authenticate unsolicited logs separately from per-command authorization.
    void set_event_authenticator(std::function<bool(const DaemonCommand&)> auth) {
        event_authenticator_ = std::move(auth);
    }

    /**
     * @brief Gets the current number of connections
     */
    size_t connection_count() const;

private:
    /**
     * @brief server thread function
     */
    void server_thread();

    /**
     * @brief libwebsockets
     */
    static int callback_r2r(struct lws* wsi, enum lws_callback_reasons reason,
                           void* user, void* in, size_t len);

    /**
     * @brief, handle incoming messages.
     */
    void handle_message(struct lws* wsi, const std::string& message);

    /**
     * @brief Send Message to Client
     */
    void send_to_client(struct lws* wsi, const std::string& message);

    // Run a running command (transfer) in an independent worker thread. On the way, follow the session Queue Propulsion frame,
    // lws_cancel_service cross-line awakening of the service thread flush; end of writing frame. detach runs,
    // Active_streams_count for stop() waiting to exit.
    void run_streaming_command(std::shared_ptr<WebSocketSession> session,
                               const DaemonCommand& cmd, const std::string& request_id);

    // Plug messages into the sent queue of the specified session and awaken the service thread (safely across the line) flush.
    // Returns false means session has been disconnected (the caller thus aborts the current transtask).
    bool enqueue_and_wake(const std::shared_ptr<WebSocketSession>& session,
                          const std::string& message);

private:
    WebSocketServerConfig config_;
    std::atomic<bool> running_{false};
    std::unique_ptr<std::thread> server_thread_;

    struct lws_context* context_ = nullptr;
    std::map<struct lws*, std::shared_ptr<WebSocketSession>> sessions_;
    std::atomic<size_t> connection_count_{0};
    mutable std::mutex sessions_mutex_;

    std::function<DaemonResponse(const DaemonCommand&)> command_handler_;
    std::function<bool(const DaemonCommand&)> event_authenticator_;
    std::function<DaemonResponse(const DaemonCommand&, const ProgressEmit&)> streaming_command_handler_;
    std::function<bool(const std::string&)> is_streaming_;

    // A worker thread pool (one detached thread per stream command). Wait for the /stop configuration when they exit.
    std::atomic<int> active_streams_{0};

    // Global instance pointer (for static echo)
    static WebSocketServer* instance_;
};

} // namespace core
} // namespace r2r
