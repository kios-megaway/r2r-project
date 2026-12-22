#pragma once

#include <websocketpp/config/asio_no_tls.hpp>
#include <websocketpp/server.hpp>
#include <websocketpp/client.hpp>
#include <functional>
#include <thread>
#include <mutex>
#include <map>
#include <vector>
#include <string>
#include <atomic>
#include <spdlog/spdlog.h>

namespace r2r::transport {

using WsServer = websocketpp::server<websocketpp::config::asio>;
using WsClient = websocketpp::client<websocketpp::config::asio>;
using MessagePtr = WsServer::message_ptr;

using StreamDataCallback = std::function<void(const std::string&, const char*, size_t)>;

class StreamTransport {
public:
    StreamTransport(int listen_port);
    ~StreamTransport();

    void start();
    void stop();

    // --- Client Side ---
    size_t connect(const std::string& uri);
    // Add disconnection interface to [Fix]
    void disconnect(size_t conn_id);

    void send_stream(size_t conn_id, const std::string& topic, const char* data, size_t len);

    // --- Server Side ---
    void set_on_data_received(StreamDataCallback cb) { data_callback_ = cb; }

    using TransferMetricsCallback = std::function<void(const std::string& peer_key, uint64_t bytes, double seconds)>;
    void set_transfer_metrics_callback(TransferMetricsCallback cb) { metrics_callback_ = std::move(cb); }

private:
    void on_server_open(websocketpp::connection_hdl hdl);
    void on_server_close(websocketpp::connection_hdl hdl);
    void on_server_message(websocketpp::connection_hdl hdl, MessagePtr msg);

    void on_client_open(websocketpp::connection_hdl hdl, size_t internal_id);
    void on_client_fail(websocketpp::connection_hdl hdl, size_t internal_id);
    void on_client_close(websocketpp::connection_hdl hdl, size_t internal_id);

    // [New] Internal Reconnection Logic
    void attempt_connect(size_t conn_id, const std::string& uri);
    void schedule_reconnect(size_t conn_id);

private:
    int port_;
    std::atomic<bool> running_{false};
    std::atomic<size_t> next_conn_id_{1};

    WsServer server_;
    std::thread server_thread_;

    WsClient client_;
    std::thread client_thread_;

    std::mutex conn_mutex_;
    // ID -> Handle ( only stores established connections to )
    std::map<size_t, websocketpp::connection_hdl> active_connections_;

    // [New] ID -> URI ( for reconnecting )
    std::map<size_t, std::string> persistent_uris_;

    // [New] ID -> Status (0=Pending/Retry, 1=Connected)
    std::map<size_t, int> connection_status_;

    struct StreamWindow {
        uint64_t bytes = 0;
        std::chrono::steady_clock::time_point window_start{};
    };
    std::map<size_t, StreamWindow> tx_windows_;

    StreamDataCallback data_callback_;
    TransferMetricsCallback metrics_callback_;
};

} // namespace r2r::transport
