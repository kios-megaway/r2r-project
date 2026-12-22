/**
 * @file websocket_server.cpp
 * @briefWebSocket Server Achieved
 */

#include <r2r/core/websocket_server.hpp>
#include <spdlog/spdlog.h>
#include <cstring>
#include <chrono>
#include <thread>

namespace r2r {
namespace core {

// Static Example Pointer
WebSocketServer* WebSocketServer::instance_ = nullptr;

WebSocketServer::WebSocketServer(const WebSocketServerConfig& config)
    : config_(config) {
    instance_ = this;
}

WebSocketServer::~WebSocketServer() {
    stop();
    instance_ = nullptr;
}

void WebSocketServer::set_command_handler(std::function<DaemonResponse(const DaemonCommand&)> handler) {
    command_handler_ = std::move(handler);
}

bool WebSocketServer::start() {
    if (running_.load()) {
        spdlog::warn("[WebSocket] Already running");
        return false;
    }

    struct lws_protocols protocols[] = {
        {
            "r2r-protocol",
            WebSocketServer::callback_r2r,
            0,   // per_session_data_size=0: lws only assigns non-constructed C++ objects to the naked memory.
                 // WebSocketSession contains non-ordinary members, and drops here. Sessions are managed by sessions_ map.
            4096,
            0, nullptr, 0
        },
        { nullptr, nullptr, 0, 0, 0, nullptr, 0 }
    };

    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port = config_.port;
    if (!config_.host.empty() && config_.host != "0.0.0.0" && config_.host != "::") {
        info.iface = config_.host.c_str();
        if (config_.host.find(':') == std::string::npos) {
            info.options |= LWS_SERVER_OPTION_DISABLE_IPV6;
        }
    }
    info.protocols = protocols;
    info.gid = -1;
    info.uid = -1;

    context_ = lws_create_context(&info);
    if (!context_) {
        spdlog::error("[WebSocket] Failed to create context");
        return false;
    }

    running_.store(true);
    server_thread_ = std::make_unique<std::thread>(&WebSocketServer::server_thread, this);

    spdlog::info("[WebSocket] Server started on {}:{}", config_.host, config_.port);
    return true;
}

void WebSocketServer::stop() {
    if (!running_.load()) {
        return;
    }

    spdlog::info("[WebSocket] Stopping...");
    running_.store(false);

    // Mark all session disconnects first: the running flow worker thread query alive will suspend exit as soon as possible.
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        for (auto& [w, sess] : sessions_) sess->alive.store(false);
    }
    // When all detached flowed worker thread exits (they hold this, they cannot pre-assemble).
    // The transtask was suspended at the chunk boundary (→1MiB), usually very quickly; it was busy waiting for the count to be zero.
    while (active_streams_.load() > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (server_thread_ && server_thread_->joinable()) {
        server_thread_->join();
    }

    if (context_) {
        lws_context_destroy(context_);
        context_ = nullptr;
    }

    sessions_.clear();
    connection_count_.store(0,std::memory_order_relaxed);
    spdlog::info("[WebSocket] Stopped");
}

void WebSocketServer::server_thread() {
    spdlog::info("[WebSocket] Server thread started");

    while (running_.load()) {
        lws_service(context_, 50);
    }

    spdlog::info("[WebSocket] Server thread stopped");
}

int WebSocketServer::callback_r2r(struct lws* wsi, enum lws_callback_reasons reason,
                                   void* user, void* in, size_t len) {
    // Note:** no longer** removes the per-session `user ' pointer citing lws. libwebsockets only press
    // per_session_data_size allocates naked memory without calling the C++ construction function, instead of WebSocketSession
    // Including non-ordinary members like std::string/std::mutex/std::queue - giving value to unconstructed members
    // An error (actually: any ws client collapses in a row, stacked in std::string::operator= @ ESTABLISHED).
    // Session status is always regulated by sessions_ map (shared_ptr, properly constructed) wsi index.
    // per_session_data_size has been changed to 0 in protocols[].
    WebSocketServer* instance = WebSocketServer::instance_;

    if (!instance) {
        return -1;
    }

    switch (reason) {
        case LWS_CALLBACK_ESTABLISHED: {
            // New Connection Create
            spdlog::debug("[WebSocket] Client connected");

            // Get Client Address
            char client_name[128];
            char client_ip[128];
            lws_get_peer_addresses(wsi, lws_get_socket_fd(wsi),
                                   client_name, sizeof(client_name),
                                   client_ip, sizeof(client_ip));

            // Sessions are only stored in sessions_ map (shared_ptr properly constructed) without touching the user pointer.
            {
                std::lock_guard<std::mutex> lock(instance->sessions_mutex_);
                auto session_ptr = std::make_shared<WebSocketSession>();
                session_ptr->wsi = wsi;
                session_ptr->remote_addr = std::string(client_ip);
                instance->sessions_[wsi] = session_ptr;
                instance->connection_count_.fetch_add(1,std::memory_order_relaxed);
            }

            spdlog::info("[WebSocket] Client connected from {}", client_ip);
            break;
        }

        case LWS_CALLBACK_CLOSED: {
            // Connection closes
            spdlog::info("[WebSocket] Client disconnected");

            std::lock_guard<std::mutex> lock(instance->sessions_mutex_);
            auto it = instance->sessions_.find(wsi);
            if (it != instance->sessions_.end()) {
                // Preset alive=false: Run-off worker thread with the session
                // shared_ptr, interrogate this tag, thereby suspending the transtask (Ctrl+C/ kills CLI or cancels).
                it->second->alive.store(false);
                instance->sessions_.erase(it);
                instance->connection_count_.fetch_sub(1,std::memory_order_relaxed);
            }
            break;
        }

        case LWS_CALLBACK_EVENT_WAIT_CANCELLED: {
            // Flow worker Thread lws_cancel_service Cross-line awakened the service thread:
            // Write to all pending session requests (lws_callback_on_writable only)
            // service threads, so they are concentrated here).
            std::lock_guard<std::mutex> lock(instance->sessions_mutex_);
            for (auto& [w, sess] : instance->sessions_) {
                std::lock_guard<std::mutex> ql(sess->queue_mutex);
                if (!sess->send_queue.empty()) lws_callback_on_writable(w);
            }
            break;
        }

        case LWS_CALLBACK_RECEIVE: {
            std::shared_ptr<WebSocketSession> session;
            {
                std::lock_guard<std::mutex> lock(instance->sessions_mutex_);
                auto it = instance->sessions_.find(wsi);
                if (it == instance->sessions_.end()) return -1;
                session = it->second;
            }
            if (len > WebSocketSession::kMaxMessageBytes - session->receive_buffer.size()) {
                spdlog::warn("[WebSocket] Message exceeded bounded receive limit");
                session->receive_buffer.clear();
                return -1; // Close; never execute an oversized or partial command.
            }
            if (len) session->receive_buffer.append(static_cast<const char*>(in), len);
            if (lws_is_final_fragment(wsi) && lws_remaining_packet_payload(wsi) == 0) {
                std::string message;
                message.swap(session->receive_buffer);
                instance->handle_message(wsi, message);
            }
            break;
        }

        case LWS_CALLBACK_SERVER_WRITEABLE: {
            // Can Send Data
            std::lock_guard<std::mutex> lock(instance->sessions_mutex_);
            auto it = instance->sessions_.find(wsi);
            if (it != instance->sessions_.end()) {
                auto& sess = it->second;
                std::lock_guard<std::mutex> queue_lock(sess->queue_mutex);

                if (!sess->send_queue.empty()) {
                    std::string message = sess->send_queue.front();
                    sess->send_queue.pop();

                    std::vector<unsigned char> buf(LWS_PRE + message.size());
                    memcpy(&buf[LWS_PRE], message.c_str(), message.size());

                    lws_write(wsi, &buf[LWS_PRE], message.size(), LWS_WRITE_TEXT);

                    if (!sess->send_queue.empty()) {
                        lws_callback_on_writable(wsi);
                    }
                }
            }
            break;
        }

        default:
            break;
    }

    return 0;
}

void WebSocketServer::handle_message(struct lws* wsi, const std::string& message) {
    std::string correlation;
    try {
        // Parsing JSON command
        json j = json::parse(message);
        if(j.is_object() && j.contains("request_id") && j["request_id"].is_string() && j["request_id"].get_ref<const std::string&>().size()<=128)
            correlation=j["request_id"].get<std::string>();

        DaemonCommand cmd=DaemonCommand::deserialize(message);
        if(event_authenticator_ && event_authenticator_(cmd)) {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            auto it=sessions_.find(wsi);
            if(it!=sessions_.end())it->second->may_receive_events=true;
        }

        std::string request_id = j.value("request_id", "");

        spdlog::info("[WebSocket] Command: {} (request_id: {})", cmd.command, request_id);

        // Fluid command (transfer): Move to an independent worker thread and avoid blocking the lws service thread
        // (The transtask may last for a few minutes, block all connections and no progress frames). worker thread
        // en route via the session queue + lws_cancel_service real-time propulsion frame.
        if (is_streaming_ && streaming_command_handler_ && is_streaming_(cmd.command)) {
            std::shared_ptr<WebSocketSession> session;
            {
                std::lock_guard<std::mutex> lock(sessions_mutex_);
                auto it = sessions_.find(wsi);
                if (it != sessions_.end()) session = it->second;
            }
            if (session) {
                run_streaming_command(session, cmd, request_id);
                return;  // The final frame is written by the worker thread
            }
            // Could not find session (not to happen): degradation is normal sync processing.
        }

        // Call command processor
        DaemonResponse response;
        if (command_handler_) {
            response = command_handler_(cmd);
        } else {
            response.success = false;
            response.message = "No command handler configured";
        }

        // Construct Response JSON
        json response_json = response.document();
        response_json["request_id"] = request_id;

        // Send Response
        send_to_client(wsi, response_json.dump());

    } catch (const std::exception& e) {
        spdlog::error("[WebSocket] Error handling message: {}", e.what());

        auto failure=DaemonResponse::error(e.what(),json::object(),"INVALID_REQUEST");
        failure.request_id=correlation;
        json error_response=failure.document();
        send_to_client(wsi, error_response.dump());
    }
}

void WebSocketServer::send_to_client(struct lws* wsi, const std::string& message) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    auto it = sessions_.find(wsi);
    if (it != sessions_.end()) {
        auto& session = it->second;
        std::lock_guard<std::mutex> queue_lock(session->queue_mutex);
        session->send_queue.push(message);
        lws_callback_on_writable(wsi);
    }
}

bool WebSocketServer::enqueue_and_wake(const std::shared_ptr<WebSocketSession>& session,
                                       const std::string& message) {
    if (!session->alive.load()) return false;  // Client Disconnected
    {
        std::lock_guard<std::mutex> ql(session->queue_mutex);
        session->send_queue.push(message);
    }
    // Wake up service thread from worker thread: lws_callback_on_writable can only be used at service threads
    // So here's the lws_cancel_service to trigger the EVENT_WAIT_CANCELLED from the echo.
    // The service thread can be used to write a connection request for a message to be sent.
    if (context_) lws_cancel_service(context_);
    return true;
}

void WebSocketServer::run_streaming_command(std::shared_ptr<WebSocketSession> session,
                                            const DaemonCommand& cmd,
                                            const std::string& request_id) {
    // Bound detached blocking commands, including waiters. Retire on disconnect.
    if (active_streams_.fetch_add(1) >= 32) {
        active_streams_.fetch_sub(1);
        auto failure=DaemonResponse::error("Too many blocking commands",{{"is_final",true}},"BUSY");
        failure.request_id=request_id;
        json f=failure.document();
        enqueue_and_wake(session, f.dump());
        return;
    }
    std::thread([this, session, cmd, request_id]() {
        // Progress writer: Plug the meso frame (is_final:false) into the session queue and wake up the service.
        // Returns the false (connect has been disconnected) pass to the transfer layer → Aborts this transfer and clears the temporary file.
        auto emit = [this, session, request_id](const DaemonResponse& pr) -> bool {
            json f = pr.document();
            if (f["data"].is_object()) f["data"]["is_final"] = false;
            f["request_id"] = request_id;
            return enqueue_and_wake(session, f.dump());
        };

        DaemonResponse response;
        try {
            auto cancellable_cmd = cmd;
            cancellable_cmd.cancelled = [session]() { return !session->alive.load(); };
            if (streaming_command_handler_)
                response = streaming_command_handler_(cancellable_cmd, emit);
            else response = DaemonResponse::error("No streaming command handler configured");
        } catch (const std::exception& e) {
            response = DaemonResponse::error(e.what());
        }


        // Final frame (is_final:true). Even if the connection is disconnected, go enqueue_and_wake (internal detection).
        // alive, disconnect and discard) does not misinterpret.
        json f = response.document();
        if (f["data"].is_object()) f["data"]["is_final"] = true;
        f["request_id"] = request_id;
        enqueue_and_wake(session, f.dump());

        active_streams_.fetch_sub(1);
    }).detach();
}

void WebSocketServer::broadcast_event(const DaemonEvent& event) {
    if(!connection_count_.load(std::memory_order_relaxed))return;
    // Construct Events JSON
    json event_json;
    event_json["type"] = "event";
    event_json["event"] = event.event;
    event_json["data"] = event.data;

    std::string message = event_json.dump();

    spdlog::debug("[WebSocket] Broadcasting event: {}", event.event);

    // Broadcast to all clients
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    for (auto& [wsi, session] : sessions_) {
        if(event_authenticator_ && !session->may_receive_events.load())continue;
        std::lock_guard<std::mutex> queue_lock(session->queue_mutex);
        // Logs are best effort; slow consumers resync state via journal cursors.
        if(session->send_queue.size()>=256)continue;
        session->send_queue.push(message);
    }
    // broadcast_log_event can run on a transport thread.
    if(context_)lws_cancel_service(context_);
}

size_t WebSocketServer::connection_count() const {
    return connection_count_.load(std::memory_order_relaxed);
}

} // namespace core
} // namespace r2r
