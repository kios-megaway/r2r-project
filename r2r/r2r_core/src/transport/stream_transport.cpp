#include "r2r/transport/stream_transport.hpp"
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>

namespace r2r::transport {

StreamTransport::StreamTransport(int listen_port) : port_(listen_port) {
    // Server Init
    server_.clear_access_channels(websocketpp::log::alevel::all);
    server_.set_error_channels(websocketpp::log::elevel::warn | websocketpp::log::elevel::fatal);
    server_.init_asio();
    server_.set_reuse_addr(true);
    server_.set_open_handler(bind(&StreamTransport::on_server_open, this, std::placeholders::_1));
    server_.set_close_handler(bind(&StreamTransport::on_server_close, this, std::placeholders::_1));
    server_.set_message_handler(bind(&StreamTransport::on_server_message, this, std::placeholders::_1, std::placeholders::_2));

    // Client Init
    client_.clear_access_channels(websocketpp::log::alevel::all);
    client_.set_error_channels(websocketpp::log::elevel::warn | websocketpp::log::elevel::fatal);
    client_.init_asio();
    client_.start_perpetual();
}

StreamTransport::~StreamTransport() {
    stop();
}

void StreamTransport::start() {
    if (running_) return;
    running_ = true;

    server_.listen(port_);
    server_.start_accept();
    server_thread_ = std::thread([this]() {
        spdlog::info("[Stream] Server listening on port {}", port_);
        try { server_.run(); } catch(...) {}
    });

    client_thread_ = std::thread([this]() {
        try { client_.run(); } catch(...) {}
    });
}

void StreamTransport::stop() {
    if (!running_) return;
    running_ = false;

    if (server_.is_listening()) server_.stop_listening();
    server_.stop();
    if (server_thread_.joinable()) server_thread_.join();

    client_.stop_perpetual();
    {
        std::lock_guard<std::mutex> lock(conn_mutex_);
        for (auto& [id, hdl] : active_connections_) {
            websocketpp::lib::error_code ec;
            client_.close(hdl, websocketpp::close::status::going_away, "Shutdown", ec);
        }
        active_connections_.clear();
        persistent_uris_.clear(); // Stop retries
    }
    client_.stop();
    if (client_thread_.joinable()) client_thread_.join();

    spdlog::info("[Stream] Transport stopped.");
}

// --- Client Logic ---

size_t StreamTransport::connect(const std::string& uri) {
    std::lock_guard<std::mutex> lock(conn_mutex_);
    size_t id = next_conn_id_++;
    persistent_uris_[id] = uri;
    connection_status_[id] = 0; // Pending

    spdlog::info("[Stream] Registering connection #{} to {}", id, uri);

    std::thread([this, id, uri]() {
        attempt_connect(id, uri);
    }).detach();

    return id;
}

// [Fix] achieves active disconnection, cleans up persistent URI to stop reconnection
void StreamTransport::disconnect(size_t conn_id) {
    std::lock_guard<std::mutex> lock(conn_mutex_);

    // 1. removes a durable record to prevent schedule_reconnect from continuing its work
    if (persistent_uris_.count(conn_id)) {
        persistent_uris_.erase(conn_id);
        spdlog::debug("[Stream] Unregistered connection #{} (Stopped retries)", conn_id);
    }

    // 2. Actively shut down if currently connected
    if (active_connections_.count(conn_id)) {
        websocketpp::lib::error_code ec;
        client_.close(active_connections_[conn_id], websocketpp::close::status::normal, "Client Close", ec);
        active_connections_.erase(conn_id);
    }
    connection_status_.erase(conn_id);
    tx_windows_.erase(conn_id);
}

void StreamTransport::attempt_connect(size_t id, const std::string& uri) {
    if (!running_) return;

    // Check again before [Fix] connection has been removed ( to avoid disconnection and still try to connect to )
    {
        std::lock_guard<std::mutex> lock(conn_mutex_);
        if (persistent_uris_.find(id) == persistent_uris_.end()) return;
    }

    websocketpp::lib::error_code ec;
    WsClient::connection_ptr con = client_.get_connection(uri, ec);

    if (ec) {
        spdlog::warn("[Stream] Init connect failed for #{}: {}. Retrying...", id, ec.message());
        schedule_reconnect(id);
        return;
    }

    // ID echoes.
    con->set_open_handler(bind(&StreamTransport::on_client_open, this, std::placeholders::_1, id));
    con->set_fail_handler(bind(&StreamTransport::on_client_fail, this, std::placeholders::_1, id));
    con->set_close_handler(bind(&StreamTransport::on_client_close, this, std::placeholders::_1, id));

    client_.connect(con);
}

void StreamTransport::schedule_reconnect(size_t conn_id) {
    if (!running_) return;

    // Check if there's still a need to reconnect ('s critical repair point ).
    {
        std::lock_guard<std::mutex> lock(conn_mutex_);
        if (persistent_uris_.find(conn_id) == persistent_uris_.end()) return; // Deleted. Stop Reconnecting
    }

    // Start the background line and wait and try again
    std::thread([this, conn_id]() {
        std::this_thread::sleep_for(std::chrono::seconds(1)); // Retry interval

        std::string uri;
        {
            std::lock_guard<std::mutex> lock(conn_mutex_);
            auto it = persistent_uris_.find(conn_id);
            if (it == persistent_uris_.end()) return; // Check again.
            uri = it->second;
        }

        attempt_connect(conn_id, uri);
    }).detach();
}

void StreamTransport::on_client_open(websocketpp::connection_hdl hdl, size_t internal_id) {
    std::lock_guard<std::mutex> lock(conn_mutex_);
    // If removed during connection, close immediately
    if (persistent_uris_.find(internal_id) == persistent_uris_.end()) {
        websocketpp::lib::error_code ec;
        client_.close(hdl, websocketpp::close::status::normal, "Aborted", ec);
        return;
    }
    active_connections_[internal_id] = hdl;
    connection_status_[internal_id] = 1; // Connected
    spdlog::info("[Stream] Connection #{} established.", internal_id);
}

void StreamTransport::on_client_fail(websocketpp::connection_hdl hdl, size_t internal_id) {
    {
        std::lock_guard<std::mutex> lock(conn_mutex_);
        active_connections_.erase(internal_id);
        connection_status_[internal_id] = 0;
    }
    schedule_reconnect(internal_id);
}

void StreamTransport::on_client_close(websocketpp::connection_hdl hdl, size_t internal_id) {
    {
        std::lock_guard<std::mutex> lock(conn_mutex_);
        // If not in persistent_uris_, it means voluntary closure, no warning.
        if (persistent_uris_.find(internal_id) != persistent_uris_.end()) {
            spdlog::warn("[Stream] Connection #{} closed by remote.", internal_id);
            active_connections_.erase(internal_id);
            connection_status_[internal_id] = 0;
            schedule_reconnect(internal_id); // Only if it closes unexpectedly.
        } else {
            active_connections_.erase(internal_id);
        }
    }
}

void StreamTransport::send_stream(size_t conn_id, const std::string& topic, const char* data, size_t len) {
    websocketpp::connection_hdl hdl;
    bool is_connected = false;
    std::string peer_uri;

    {
        std::lock_guard<std::mutex> lock(conn_mutex_);
        auto it = active_connections_.find(conn_id);
        if (it != active_connections_.end()) {
            hdl = it->second;
            is_connected = true;
            auto uit = persistent_uris_.find(conn_id);
            if (uit != persistent_uris_.end()) peer_uri = uit->second;
        }
    }

    if (!is_connected) return;

    try {
        std::string header = topic + "|";
        std::string payload = header;
        payload.append(data, len);

        websocketpp::lib::error_code ec;
        client_.send(hdl, payload, websocketpp::frame::opcode::binary, ec);
        if (!ec && metrics_callback_) {
            constexpr uint64_t kFlushBytes = 256 * 1024;
            const auto now = std::chrono::steady_clock::now();
            uint64_t report_bytes = 0;
            double report_seconds = 0.0;
            {
                std::lock_guard<std::mutex> lock(conn_mutex_);
                auto& win = tx_windows_[conn_id];
                if (win.bytes == 0) win.window_start = now;
                win.bytes += payload.size();
                const double elapsed = std::chrono::duration<double>(now - win.window_start).count();
                if (elapsed >= 1.0 || win.bytes >= kFlushBytes) {
                    if (elapsed > 0.001) {
                        report_bytes = win.bytes;
                        report_seconds = elapsed;
                    }
                    win.bytes = 0;
                    win.window_start = now;
                }
            }
            if (report_bytes > 0) {
                metrics_callback_(peer_uri, report_bytes, report_seconds);
            }
        }
    } catch (const std::exception& e) {
        spdlog::error("[Stream] Send exception: {}", e.what());
    }
}

// --- Server Logic ---

void StreamTransport::on_server_open(websocketpp::connection_hdl hdl) {}
void StreamTransport::on_server_close(websocketpp::connection_hdl hdl) {}

void StreamTransport::on_server_message(websocketpp::connection_hdl hdl, MessagePtr msg) {
    if (!data_callback_) return;

    if (msg->get_opcode() == websocketpp::frame::opcode::binary) {
        const std::string& payload = msg->get_payload();
        size_t split = payload.find('|');
        if (split != std::string::npos) {
            std::string topic = payload.substr(0, split);
            const char* data_ptr = payload.c_str() + split + 1;
            size_t data_len = payload.size() - split - 1;
            data_callback_(topic, data_ptr, data_len);
        }
    }
}

} // namespace r2r::transport
