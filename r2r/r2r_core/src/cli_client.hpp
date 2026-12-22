// ============================================================================
// CLI → daemon to connect abstract interfaces
//
// CLI has two transtask backends. daemon:
//   - UnixSocketClient: This machine unix socket (4 prefix byte length prefix + JSON, a connection command)
//   - WebSocketClient: WebSocket ( pure JSON text frame + request_id, supporting long-term connection) overline
// Both achieve the IDaemonClient, handle_line/do_run/main programming of interfaces, and run the backend by parameters.
//
// No include/r2r/: This is CLI's internal abstraction, not exposed.
// ============================================================================
#pragma once

#include "r2r/core/daemon_protocol.hpp"
#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace r2r {
namespace core {

class IDaemonClient {
public:
    virtual ~IDaemonClient() = default;

    // Creates a /-detected daemon connection. UnixSocketClient-detection is terminated (non-state);
    // WebSocketClient creates and maintains (long connections for REPL reuse).
    virtual bool connect() = 0;

    // Disconnect. UnixSocketClint empty operation; WebSocketClint closes long connections.
    virtual void disconnect() = 0;

    // Synchronizes an order, and so forth.
    virtual DaemonResponse send_command(const DaemonCommand& cmd) = 0;

    // Read-only completion queries must never inherit an unbounded command wait.
    virtual DaemonResponse completion_query(const DaemonCommand&) {
        return DaemonResponse::error("Completion query unsupported");
    }

    // daemon will start with several meso frames on the same connection on the way to transfer.
    // (data.is_final=false) with another final frame (is_final=true).
    // The end frame is the return value. Default degradation is sent_command (no progress but available when multiple frames are not supported at the back end).
    using ProgressCallback = std::function<void(const DaemonResponse& progress)>;
    virtual DaemonResponse send_command_streaming(const DaemonCommand& cmd,
                                                  const ProgressCallback& on_progress) {
        (void)on_progress;
        return send_command(cmd);
    }

    // Event frame echoes: daemon initiated events (no request_id), such as probe ' s task_log.
    // Parameter is (event_type, data).
    using EventCallback = std::function<void(const std::string& event_type,
                                             const nlohmann::json& data)>;

    // Whether or not to support the reception of daemon's voluntary walk event frames.
    // Only the WebSocket backend is supported; Unix socket is requesting a - response and returns to false.
    virtual bool supports_events() const { return false; }

    // Enter the event pump cycle: continuously receive the frame of event from daemon, re-route through cb until should_stop()
    // Returns true or connect disconnected. In **, you call your own ** running cycle (with send_command).
    // Do not parallel. The default empty is achieved (no backend for push-back is supported).
    virtual void pump_events(EventCallback /*cb*/,
                             std::function<bool()> /*should_stop*/,
                             std::chrono::milliseconds /*poll*/ =
                                 std::chrono::milliseconds(20)) {}
};

// WebSocketClient plant (achievement at cli_ws_client.cpp, avoiding direct reliance on cli_main.cpp)
// libwebsockets head. host/port from --url or default 127.0.0.1:30928.
std::unique_ptr<IDaemonClient> make_websocket_client(const std::string& host, int port);

}  // namespace core
}  // namespace r2r
