#pragma once

#include <websocketpp/config/asio_no_tls.hpp>
#include <websocketpp/server.hpp>
#include <set>
#include <thread>
#include <mutex>
#include <functional>
#include <spdlog/spdlog.h>

namespace r2r::transport {

using WsServer = websocketpp::server<websocketpp::config::asio>;

class WebsocketTransport {
public:
    // Define message processing echoes: Handle, Payload
    using MessageHandler = std::function<void(websocketpp::connection_hdl, const std::string&)>;

    WebsocketTransport(int port) : port_(port) {
        // Block Detailed Log
        server_.clear_access_channels(websocketpp::log::alevel::all);
        server_.set_error_channels(websocketpp::log::elevel::warn | websocketpp::log::elevel::fatal);
    }

    ~WebsocketTransport() {
        stop();
    }

    // [New] Set the callback for receiving messages
    void set_message_handler(MessageHandler handler) {
        msg_handler_ = handler;
    }

    void start() {
        try {
            server_.init_asio();
            server_.set_reuse_addr(true);

            server_.set_open_handler(bind(&WebsocketTransport::on_open, this, std::placeholders::_1));
            server_.set_close_handler(bind(&WebsocketTransport::on_close, this, std::placeholders::_1));
            // _Other Organiser
            server_.set_message_handler(bind(&WebsocketTransport::on_message, this, std::placeholders::_1, std::placeholders::_2));

            server_.listen(port_);
            server_.start_accept();

            thread_ = std::thread([this]() {
                spdlog::info("[WebSocket] Service started on port {}", port_);
                try {
                    server_.run();
                } catch (const std::exception& e) {
                    spdlog::error("[WebSocket] Server run failed: {}", e.what());
                }
            });
        } catch (const std::exception& e) {
            spdlog::error("[WebSocket] Failed to start: {}", e.what());
        }
    }

    void stop() {
        if (server_.is_listening()) {
            server_.stop_listening();
        }
        if (!server_.stopped()) {
            std::lock_guard<std::mutex> lock(con_mutex_);
            for (auto hdl : connections_) {
                websocketpp::lib::error_code ec;
                server_.close(hdl, websocketpp::close::status::going_away, "Server Shutdown", ec);
            }
            server_.stop();
        }
        if (thread_.joinable()) thread_.join();
    }

    // Radio.
    void broadcast(const std::string& msg) {
        std::lock_guard<std::mutex> lock(con_mutex_);
        for (auto hdl : connections_) {
            try {
                server_.send(hdl, msg, websocketpp::frame::opcode::text);
            } catch (...) {}
        }
    }

    // [New] sent to a specific client
    void send(websocketpp::connection_hdl hdl, const std::string& msg) {
        try {
            server_.send(hdl, msg, websocketpp::frame::opcode::text);
        } catch (const std::exception& e) {
            spdlog::warn("[WebSocket] Send failed: {}", e.what());
        }
    }

private:
    void on_open(websocketpp::connection_hdl hdl) {
        std::lock_guard<std::mutex> lock(con_mutex_);
        connections_.insert(hdl);
    }

    void on_close(websocketpp::connection_hdl hdl) {
        std::lock_guard<std::mutex> lock(con_mutex_);
        connections_.erase(hdl);
    }

    // [New] Message sent back.
    void on_message(websocketpp::connection_hdl hdl, WsServer::message_ptr msg) {
        if (msg_handler_) {
            msg_handler_(hdl, msg->get_payload());
        }
    }

    int port_;
    WsServer server_;
    std::thread thread_;
    std::set<websocketpp::connection_hdl, std::owner_less<websocketpp::connection_hdl>> connections_;
    std::mutex con_mutex_;
    MessageHandler msg_handler_;
};

} // namespace r2r::transport
