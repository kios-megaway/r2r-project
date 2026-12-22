#include "cli_i18n.hpp"
// ============================================================================
// WebSocketClient - CLI via WebSocket Company daemon (libwebsockets client)
//
// WebSocketServer (websocket_server.cpp), protocol
// "r2r-protocol", a pure JSON text frame (without prefix) requested to be accompanied by request_id and to respond back to the same id.
//
// Synchronization: libwebsockets is an event callback, but CLI calls in one-way order. send_command calls in **
// The ** itself runs the lws_service() pump until it receives a response or timeout matching the request_id - no more
// Threads, so pending_ doesn't need to lock.
//
// Connectivity policy: REPL with long connections (connect multiple command reuse, daemon ws channel support); one-time command
// Short connections (connect→send→disconnect). daemon ws is processed without interruption and its life cycle is controlled by the client.
// ============================================================================
#include "cli_client.hpp"

#include <libwebsockets.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <csignal>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

using json = nlohmann::json;

// transfer removes the logo (Ctrl+C place). Defines here (within libr2r_core) and not cli_main.cpp.
// Because this document contains libr2r_core.so, daemon and links it to -- if defined in only r2r_cli, it can be executed.
// cli_main.cpp, daemon link lib cannot be found. cli_main.cpp (UnixSocketClent +)
// transfer command processing) to change extern quotes it in the direction of exe→lib, with the same cancellation mark for both backends.
volatile std::sig_atomic_t g_transfer_cancelled = 0;

// Local access to token. Same as g_transfer_cancelled: Defined on the side of lib (this document enters libr2r_core)
// cli_main.cpp (citing it in r2r_cli exe) exe→lib. Global domain (non r2r: core),
// Same as `extern ::g_local_token` in two send_command.
std::string g_local_token;

namespace r2r {
namespace core {

namespace {
constexpr size_t kRxBufferSize = 10 * 1024 * 1024;  // 10MB ceiling for alignment of unix socket
}

class WebSocketClient : public IDaemonClient {
public:
    WebSocketClient(const std::string& host, int port,
                    std::chrono::milliseconds timeout = std::chrono::seconds(10), bool quiet = false)
        : host_(host), port_(port), timeout_(timeout), quiet_(quiet) {}

    ~WebSocketClient() override { disconnect(); }

    bool connect() override {
        if (connected_) return true;
        return do_connect();
    }

    void disconnect() override {
        if (context_) {
            lws_context_destroy(context_);
            context_ = nullptr;
        }
        wsi_ = nullptr;
        connected_ = false;
        established_ = false;
    }

    DaemonResponse send_command(const DaemonCommand& cmd) override {
        // connect(): Make sure the connection is ready.
        if (!connected_ && !do_connect()) {
            return DaemonResponse::error(
                r2r::cli::tr("WebSocket 连接失败 (ws://") + host_ + ":" + std::to_string(port_) + ")");
        }

        // The request to construct a belt request_id (service-end original returns, used for matching).
        std::string req_id = std::to_string(next_request_id_++);
        json j;
        j["command"] = cmd.command;
        j["params"] = cmd.params;
        // Injecting local token (sensitive command required for daemon to drive local_auth). Remote --url scene
        // Visibility - token (this machine token file has no meaning for remotes).: g_local_token is a global domain.
        if (!::g_local_token.empty()) {
            if (!j["params"].is_object()) j["params"] = json::object();
            j["params"]["__token"] = ::g_local_token;
        }
        j["request_id"] = req_id;

        // Reverts the call state and hangs it on the instance for backfilling.
        req_id_ = req_id;
        out_payload_ = j.dump();
        want_write_ = true;
        response_received_ = false;
        response_ = DaemonResponse::error("no response");

        lws_callback_on_writable(wsi_);

        auto response_timeout = timeout_;
        if (cmd.command == "wait_for" || cmd.command == "distributed_barrier") {
            double seconds = cmd.params.value("timeout_s", 30.0);
            if (seconds <= 0) seconds = 30;
            seconds = std::min(seconds, 86400.0);
            response_timeout = std::max(response_timeout, std::chrono::milliseconds(
                static_cast<int64_t>((seconds + 5.0) * 1000)));
        } else if (cmd.command == "wait_until") {
            response_timeout = std::chrono::milliseconds(86405LL * 1000);
        }
        auto deadline = std::chrono::steady_clock::now() + response_timeout;
        // lws_service's timeout argument may be ignored by newer libwebsockets.
        // A scheduled timer wakes the service loop at the completion deadline.
        if (quiet_) lws_set_timer_usecs(wsi_, response_timeout.count() * 1000 + 1000);
        while (!response_received_) {
            if (std::chrono::steady_clock::now() > deadline) {
                if (!quiet_) spdlog::error(r2r::cli::tr("[WS] 命令 '{}' 超时"), cmd.command);
                disconnect();  // The connection may be broken. Next time, we'll rebuild it.
                return DaemonResponse::error("WebSocket timeout");
            }
            // Pump event; lws_service returns <0 for context error.
            if (lws_service(context_, 20) < 0) {
                disconnect();
                return DaemonResponse::error("WebSocket service error");
            }
            if (!connected_) {  // Turnback detected disconnection.
                return DaemonResponse::error(r2r::cli::tr("WebSocket 连接已断开"));
            }
        }
        if (quiet_ && wsi_) lws_set_timer_usecs(wsi_, LWS_SET_TIMER_USEC_CANCEL);
        return response_;
    }

    DaemonResponse completion_query(const DaemonCommand& cmd) override {
        // Isolate completion timeout/disconnect from the user's REPL connection.
        WebSocketClient probe(host_, port_, std::chrono::milliseconds(250), true);
        return probe.send_command(cmd);
    }

    // Fluid command (transfer): Write a post-order circular circulation pump incident, meso frame (data.is_final==false)
    // The final frame (is_final==true) is returned by on_progress in real time. Different from send_command:
    //   - does not have a fixed total timeout (large file transtask may take several minutes); switch to ** frame free timeout **: as long as frame collection is ongoing
    //     daemon has lost contact for a long period of time without a frame.
    //   - Installs SIGINT handler with g_transfer_cancelled and turns to disconnects (daemon next time)
    //     Writing the progress frame failed → Transfer Layer aborted the temporary file) which corresponds to the unix socket backend cancelled semantics.
    DaemonResponse send_command_streaming(const DaemonCommand& cmd,
                                          const ProgressCallback& on_progress) override {
        if (!connected_ && !do_connect()) {
            return DaemonResponse::error(
                r2r::cli::tr("WebSocket 连接失败 (ws://") + host_ + ":" + std::to_string(port_) + ")");
        }

        std::string req_id = std::to_string(next_request_id_++);
        json j;
        j["command"] = cmd.command;
        j["params"] = cmd.params;
        // Fluid commands (transfer, etc.) are also injected into token. ::g_local_token is a global domain.
        if (!::g_local_token.empty()) {
            if (!j["params"].is_object()) j["params"] = json::object();
            j["params"]["__token"] = ::g_local_token;
        }
        j["request_id"] = req_id;

        req_id_ = req_id;
        out_payload_ = j.dump();
        want_write_ = true;
        response_received_ = false;
        response_ = DaemonResponse::error("no response");
        // Enter flow mode: on_receive gives the meso frame to this callback, only the final frame response_received_.
        streaming_progress_ = &on_progress;
        frames_seen_ = 0;

        // Ctrl+C: Disconnects when g_transfer_cancelled, service recycles. Loads / without handler
        // RAII restores. WS is not suitable for direct shutdown fd-lws socket in unix as it is in handler.
        // From signal processor operation; change to disconnect + service threads from their own rounds of inquiry.
        g_transfer_cancelled = 0;
        auto old_handler = std::signal(SIGINT, [](int) { g_transfer_cancelled = 1; });
        struct Guard {
            void (*old)(int);
            const ProgressCallback** slot;
            ~Guard() { std::signal(SIGINT, old); *slot = nullptr; }
        } guard{old_handler, &streaming_progress_};

        lws_callback_on_writable(wsi_);

        // Free and idle time: Reset if you receive a random frame. 60s without a frame is lost. (Daemon sends a progress frame every chunk)
        // Normal transtask is much faster than this.
        constexpr auto kIdleTimeout = std::chrono::seconds(60);
        auto idle_deadline = std::chrono::steady_clock::now() + kIdleTimeout;
        uint64_t last_frames = 0;

        while (!response_received_) {
            if (g_transfer_cancelled) {
                disconnect();  // Disconnected daemon writing progress frame failed
                return DaemonResponse::error(r2r::cli::tr("传输已取消 (Ctrl+C)"));
            }
            if (std::chrono::steady_clock::now() > idle_deadline) {
                spdlog::error(r2r::cli::tr("[WS] 流式命令 '{}' 空闲超时（{}s 无进度帧）"),
                              cmd.command, kIdleTimeout.count());
                disconnect();
                return DaemonResponse::error("WebSocket streaming idle timeout");
            }
            if (lws_service(context_, 20) < 0) {
                disconnect();
                return DaemonResponse::error("WebSocket service error");
            }
            if (!connected_) return DaemonResponse::error(r2r::cli::tr("WebSocket 连接已断开"));
            if (frames_seen_ != last_frames) {  // Got a new frame. Zoom in. Reset idle hours.
                last_frames = frames_seen_;
                idle_deadline = std::chrono::steady_clock::now() + kIdleTimeout;
            }
        }
        return response_;
    }

    bool supports_events() const override { return true; }

    void pump_events(EventCallback cb,
                     std::function<bool()> should_stop,
                     std::chrono::milliseconds poll =
                         std::chrono::milliseconds(20)) override {
        if (!connected_ && !do_connect()) return;
        event_callback_ = std::move(cb);
        while (!should_stop()) {
            if (lws_service(context_, static_cast<int>(poll.count())) < 0) break;
            if (!connected_) break;  // We've detected a break in the loop.
        }
        event_callback_ = nullptr;  // No more consumption of event frames after exiting pump cycle
    }

private:
    bool do_connect() {
        disconnect();  // Clear any residuals.

        struct lws_protocols protocols[] = {
            {"r2r-protocol", &WebSocketClient::lws_cb, 0, kRxBufferSize, 0, nullptr, 0},
            {nullptr, nullptr, 0, 0, 0, nullptr, 0}};

        struct lws_context_creation_info info;
        memset(&info, 0, sizeof(info));
        info.port = CONTEXT_PORT_NO_LISTEN;  // Client does not listen
        info.protocols = protocols;
        info.gid = -1;
        info.uid = -1;

        context_ = lws_create_context(&info);
        if (!context_) {
            spdlog::error(r2r::cli::tr("[WS] 创建 lws context 失败"));
            return false;
        }

        struct lws_client_connect_info ccinfo;
        memset(&ccinfo, 0, sizeof(ccinfo));
        ccinfo.context = context_;
        ccinfo.address = host_.c_str();
        ccinfo.port = port_;
        ccinfo.path = "/";
        ccinfo.host = host_.c_str();
        ccinfo.origin = host_.c_str();
        ccinfo.protocol = "r2r-protocol";
        ccinfo.userdata = this;  // Callback lws_get_opaque_user_data / wsi userdata Retrieving

        wsi_ = lws_client_connect_via_info(&ccinfo);
        if (!wsi_) {
            spdlog::error(r2r::cli::tr("[WS] 发起连接失败: ws://{}:{}"), host_, port_);
            disconnect();
            return false;
        }

        // Pump incident until CLIENT_ESTABLISHED (connected) or / error timeout.
        auto deadline = std::chrono::steady_clock::now() + timeout_;
        if (quiet_) lws_set_timer_usecs(wsi_, timeout_.count() * 1000 + 1000);
        while (!established_) {
            if (std::chrono::steady_clock::now() > deadline) {
                if (!quiet_) spdlog::error(r2r::cli::tr("[WS] 连接握手超时: ws://{}:{}"), host_, port_);
                disconnect();
                return false;
            }
            if (lws_service(context_, 20) < 0) {
                disconnect();
                return false;
            }
            if (connect_error_) {
                disconnect();
                return false;
            }
        }
        connected_ = true;
        return true;
    }

    // Static echo takeback instance. Client-connected userdata is set by ccinfo.userdata.
    static int lws_cb(struct lws* wsi, enum lws_callback_reasons reason,
                      void* user, void* in, size_t len) {
        auto* self = static_cast<WebSocketClient*>(lws_wsi_user(wsi));
        switch (reason) {
            case LWS_CALLBACK_CLIENT_ESTABLISHED:
                if (self) self->established_ = true;
                break;

            case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
                if (self) {
                    self->connect_error_ = true;
                    self->connected_ = false;
                }
                break;

            case LWS_CALLBACK_CLIENT_WRITEABLE:
                if (self && self->want_write_) {
                    size_t n = self->out_payload_.size();
                    self->write_buf_.assign(LWS_PRE + n, 0);
                    memcpy(self->write_buf_.data() + LWS_PRE,
                           self->out_payload_.data(), n);
                    int wrote = lws_write(wsi, self->write_buf_.data() + LWS_PRE,
                                          n, LWS_WRITE_TEXT);
                    self->want_write_ = false;
                    if (wrote < static_cast<int>(n)) {
                        spdlog::error(r2r::cli::tr("[WS] lws_write 短写: {}/{}"), wrote, n);
                        self->response_ = DaemonResponse::error("WebSocket write error");
                        self->response_received_ = true;
                    }
                }
                break;

            case LWS_CALLBACK_CLIENT_RECEIVE:
                if (self) self->on_receive(static_cast<const char*>(in), len);
                break;

            case LWS_CALLBACK_CLIENT_CLOSED:
                if (self) self->connected_ = false;
                break;

            default:
                break;
        }
        return 0;
    }

    void on_receive(const char* data, size_t len) {
        // Collapse fractions (possibly multiple frames of response) to the final frame.
        rx_accum_.append(data, len);
        if (!lws_is_final_fragment(wsi_)) return;

        std::string msg;
        msg.swap(rx_accum_);
        try {
            json r = json::parse(msg);

            // No request_id or frame marked event is given to the event callback.
            bool is_event = r.value("type", "") == "event" ||
                            r.find("request_id") == r.end() ||
                            r.value("request_id", "").empty();
            if (is_event) {
                if (event_callback_) {
                    event_callback_(r.value("event", "unknown"),
                                    r.value("data", json::object()));
                }
                return;
            }

            // Command Respond Frame: Only those responses that match the current request_id (coercive frame) are recognized.
            if (r.value("request_id", "") != req_id_) return;
            DaemonResponse resp;
            resp.success = r.value("success", false);
            resp.message = r.value("message", "");
            resp.data = r.value("data", json::object());

            // Fluid mode: intermediate frame (is_final==false) does not end waiting; only final frame
            // (is_final=true or default) sets return_received_values.
            ++frames_seen_;
            if (streaming_progress_) {
                bool is_final = resp.data.is_object() && resp.data.value("is_final", true);
                if (!is_final) {
                    if (*streaming_progress_) (*streaming_progress_)(resp);
                    return;
                }
            }
            response_ = resp;
            response_received_ = true;
        } catch (const std::exception& e) {
            spdlog::error(r2r::cli::tr("[WS] 解析响应失败: {}"), e.what());
            response_ = DaemonResponse::error("Parse error");
            response_received_ = true;
        }
    }

    std::string host_;
    int port_;
    std::chrono::milliseconds timeout_;
    bool quiet_ = false;

    struct lws_context* context_ = nullptr;
    struct lws* wsi_ = nullptr;
    bool connected_ = false;
    bool established_ = false;
    bool connect_error_ = false;

    uint64_t next_request_id_ = 1;

    // Current state of send_command (one-way, no lock).
    std::string req_id_;
    std::string out_payload_;
    bool want_write_ = false;
    bool response_received_ = false;
    DaemonResponse response_ = DaemonResponse::error("no response");
    std::string rx_accum_;
    std::vector<unsigned char> write_buf_;

    // Pump_events; non-hours on_receive to pass the frame of events to it.
    EventCallback event_callback_;

    // Load during flow command (send_command_streaming): on_receive for non-empty time
    // (is_final:false) Hand it over, don't wait. Point to on_progress, Guard restore to
    // nullptr. frames_seen_ for free time-out determination (receipt of any frame or time-replacement).
    const ProgressCallback* streaming_progress_ = nullptr;
    uint64_t frames_seen_ = 0;
};

std::unique_ptr<IDaemonClient> make_websocket_client(const std::string& host, int port) {
    return std::make_unique<WebSocketClient>(host, port);
}

}  // namespace core
}  // namespace r2r
