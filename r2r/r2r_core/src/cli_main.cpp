#include "cli_plan_review.hpp"
#include "cli_i18n.hpp"
#include "r2r/core/local_credentials.hpp"
#include "r2r/core/packaged_runtime.hpp"
#include "cli_top.hpp"
#include "cli_capture.hpp"
#include <map>
#include <set>
#include <iomanip>
/**
 * @file cli_main.cpp
 * Command-line and interactive clients for the R2R management protocol.
 * Both modes share handle_line() for parsing, dispatch, and output. WebSocket
 * is the default transport; --socket selects a local Unix socket. Offline
 * commands dispatch before connecting to Daemon.
 */

#include <optional>
#include "r2r/core/daemon_protocol.hpp"
#include "r2r/core/robot_model.hpp"
#include "cli_client.hpp"
#include "cli_completion.hpp"
#include <poll.h>
#include <fcntl.h>
#include <cerrno>
#include "cli_project.hpp"  // project load resolves the project directory to a config path

#include <filesystem>
#include <cstdio>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <iostream>
#include <sstream>
#include <cstring>
#include <chrono>
#include <thread>
#include <fstream>
#include <vector>
#include <algorithm>
#include <csignal>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <readline/readline.h>
#include <readline/history.h>
#include <arpa/inet.h>

using json = nlohmann::json;
using namespace r2r::core;

std::optional<int> try_native_command(const std::vector<std::string>& args);

// Offline command dispatch; no Daemon connection is required.
int run_lint(const std::vector<std::string>& args);

// Offline command dispatch; no Daemon connection is required.
int run_scaffold(const std::vector<std::string>& args);

// Offline command dispatch; no Daemon connection is required.
int run_edit(const std::vector<std::string>& args);

// Offline command dispatch; no Daemon connection is required.
int run_project(const std::vector<std::string>& args);

// Offline command dispatch; no Daemon connection is required.
int run_env(const std::vector<std::string>& args);

// Offline command dispatch; no Daemon connection is required.
int run_pack(const std::vector<std::string>& args);
int run_install(const std::vector<std::string>& args);
int run_secret(const std::vector<std::string>& args);
int run_msg(const std::vector<std::string>& args);

// Offline command dispatch; no Daemon connection is required.
int run_doctor(const std::vector<std::string>& args);

// Ctrl+C shuts down the active transfer socket. This wakes a blocking read and
// lets Daemon observe the disconnected client and clean up temporary files.
static volatile std::sig_atomic_t g_transfer_fd = -1;        // Current Stream Transfer fd (-1= None)
// Shared cancellation state lives in libr2r_core for Unix and WebSocket clients.
extern volatile std::sig_atomic_t g_transfer_cancelled;  // Ctrl+C Trigger Canceled
static void transfer_sigint_handler(int) {
    g_transfer_cancelled = 1;
    int fd = g_transfer_fd;
    if (fd >= 0) ::shutdown(fd, SHUT_RDWR);  // Interrupted blocking read + to make daemon write fail
}

// Based on the --token, the environment variable, the specified file, the Socket token file of the current user.
// Defines in cli_ws_client.cpp, shared by Unix Socket with the WebSocket client.
extern std::string g_local_token;
static void load_local_token(const std::string& explicit_token, const std::string& socket_path) {
    if (!explicit_token.empty()) { g_local_token = explicit_token; return; }
    if (const char* t = std::getenv("R2R_LOCAL_TOKEN"); t && *t) { g_local_token = t; return; }
    if (const char* p = std::getenv("R2R_LOCAL_TOKEN_FILE"); p && *p) {
        g_local_token = r2r::core::read_local_token(p);
        return;
    }
    g_local_token = socket_path.empty() ? std::string() :
        r2r::core::read_local_token(r2r::core::local_token_path(socket_path));
}
// token is injected into the command params (returns a copy with __token; no token as it is).
static DaemonCommand with_token(const DaemonCommand& cmd) {
    if (g_local_token.empty()) return cmd;
    DaemonCommand c = cmd;
    if (!c.params.is_object()) c.params = nlohmann::json::object();
    c.params["__token"] = g_local_token;
    return c;
}

// Unix Socket Client Envelope
// Unix Socket client envelope.
//
// Key: daemon's connection semantic is "a connection command" - close immediately after processing an order
// Connection (daemon_server.cpp at the end of the handle line close (client_fd)).
// Multiple orders from the same fd: The second write will write to the closed connection.
//
// So send_command builds a connection to itself every time. This is fixed.
// run --wait's round of questions (and dozens of list_sessions/session_report) fixed the REPL.
// It's a series of commands -- the latter were hidden and bad, but very few of them were triggers.
class UnixSocketClient : public IDaemonClient {
public:
    UnixSocketClient(const std::string& socket_path) : socket_path_(socket_path) {}

    ~UnixSocketClient() override = default;

    // Detection of daemon accessibility (cut off at once) for friendly error at start-up.
    bool connect() override {
        int fd = open_conn();
        if (fd < 0) return false;
        close(fd);
        return true;
    }

    void disconnect() override {}  // No long connection to break, keep to compatible call points

    DaemonResponse send_command(const DaemonCommand& cmd) override {
        int fd = open_conn();
        if (fd < 0) {
            return DaemonResponse::error("Not connected to daemon");
        }
        // RAII Closes: Turns off this one-off connection regardless of the path.
        struct FdGuard {
            int fd;
            ~FdGuard() { if (fd >= 0) close(fd); }
        } guard{fd};

        // Serialization command (required for sensitive commands when injecting local token, daemon on local_auth)
        std::string msg = with_token(cmd).serialize();
        uint32_t msg_len = msg.size();
        uint32_t msg_len_net = htonl(msg_len);

        // Send Length
        if (write(fd, &msg_len_net, sizeof(msg_len_net)) != sizeof(msg_len_net)) {
            spdlog::error("Failed to write command length");
            return DaemonResponse::error("Write error");
        }

        // Sending Message
        if (write(fd, msg.c_str(), msg_len) != static_cast<ssize_t>(msg_len)) {
            spdlog::error("Failed to write command body");
            return DaemonResponse::error("Write error");
        }

        // Receiving Response Length
        uint32_t resp_len_net;
        if (read(fd, &resp_len_net, sizeof(resp_len_net)) != sizeof(resp_len_net)) {
            spdlog::error("Failed to read response length");
            return DaemonResponse::error("Read error");
        }

        uint32_t resp_len = ntohl(resp_len_net);
        if (resp_len > 10 * 1024 * 1024) {
            spdlog::error("Response too large: {} bytes", resp_len);
            return DaemonResponse::error("Response too large");
        }

        // Receive Response
        std::vector<char> buffer(resp_len);
        size_t total_read = 0;
        while (total_read < resp_len) {
            ssize_t n = read(fd, buffer.data() + total_read, resp_len - total_read);
            if (n <= 0) {
                spdlog::error("Failed to read response body");
                return DaemonResponse::error("Read error");
            }
            total_read += n;
        }

        std::string resp_str(buffer.begin(), buffer.end());

        // Parsing Response
        try {
            return DaemonResponse::deserialize(resp_str);
        } catch (const std::exception& e) {
            spdlog::error("Failed to parse response: {}", e.what());
            return DaemonResponse::error("Parse error");
        }
    }

    DaemonResponse completion_query(const DaemonCommand& cmd) override {
        // A separate nonblocking connection preserves the interactive connection
        // and enforces one deadline across connect/write/read, including short IO.
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) return DaemonResponse::error("Completion unavailable");
        struct Guard { int fd; ~Guard() { ::close(fd); } } guard{fd};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        auto ready = [&](short events) {
            while (std::chrono::steady_clock::now() < deadline) {
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
                pollfd pfd{fd, events, 0};
                int rc = ::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(1, ms)));
                if (rc > 0) return (pfd.revents & events) != 0;
                if (rc == 0 || errno != EINTR) return false;
            }
            return false;
        };
        sockaddr_un addr{}; addr.sun_family = AF_UNIX;
        if (socket_path_.size() >= sizeof(addr.sun_path)) return DaemonResponse::error("Socket path too long");
        std::memcpy(addr.sun_path, socket_path_.c_str(), socket_path_.size() + 1);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            if (errno != EINPROGRESS || !ready(POLLOUT)) return DaemonResponse::error("Completion unavailable");
            int error = 0; socklen_t len = sizeof(error);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0 || error) return DaemonResponse::error("Completion unavailable");
        }
        auto io = [&](char* data, size_t size, bool writing) {
            size_t offset = 0;
            while (offset < size && std::chrono::steady_clock::now() < deadline) {
                ssize_t n = writing ? ::send(fd, data + offset, size - offset, MSG_NOSIGNAL) : ::recv(fd, data + offset, size - offset, 0);
                if (n > 0) { offset += static_cast<size_t>(n); continue; }
                if (n == 0) return false;
                if (errno == EINTR) continue;
                if ((errno != EAGAIN && errno != EWOULDBLOCK) || !ready(writing ? POLLOUT : POLLIN)) return false;
            }
            return offset == size;
        };
        std::string body = with_token(cmd).serialize();
        uint32_t length = htonl(static_cast<uint32_t>(body.size()));
        if (!io(reinterpret_cast<char*>(&length), sizeof(length), true) || !io(body.data(), body.size(), true) ||
            !io(reinterpret_cast<char*>(&length), sizeof(length), false)) return DaemonResponse::error("Completion timeout");
        length = ntohl(length);
        if (length > 10 * 1024 * 1024) return DaemonResponse::error("Completion response too large");
        body.resize(length);
        if (!io(body.data(), body.size(), false)) return DaemonResponse::error("Completion timeout");
        try { return DaemonResponse::deserialize(body); }
        catch (...) { return DaemonResponse::error("Invalid completion response"); }
    }

    // Fluctuation: Cirque reading multiple frames after writing a command, intermediate frame (is_final==false) is retraced and the final frame returns the value.
    // daemon side-to-side truncated commands write successive progress frames and then end frames, and then close (see daemon_server)
    // unix_socket_thread Multi-frame adaptation).
    DaemonResponse send_command_streaming(const DaemonCommand& cmd,
                                          const ProgressCallback& on_progress) override {
        int fd = open_conn();
        if (fd < 0) return DaemonResponse::error("Not connected to daemon");

        // Exposure of this fd to SIGINT handler during Ctrl+C (it will shut down the block read)
        // daemon failed to write the progress frame → daemon side aborts the transfer of the cleanup temporary file. Load / unloads handler
        // With the / write-off fd in RAII, the abnormal path can be restored.
        g_transfer_cancelled = 0;
        auto old_handler = std::signal(SIGINT, transfer_sigint_handler);
        g_transfer_fd = fd;
        struct Guard {
            int fd; void (*old)(int);
            ~Guard() {
                g_transfer_fd = -1;
                std::signal(SIGINT, old);
                if (fd >= 0) close(fd);
            }
        } guard{fd, old_handler};

        std::string msg = with_token(cmd).serialize();  // Injecting Local Token
        uint32_t msg_len_net = htonl(static_cast<uint32_t>(msg.size()));
        if (write(fd, &msg_len_net, sizeof(msg_len_net)) != sizeof(msg_len_net) ||
            write(fd, msg.c_str(), msg.size()) != static_cast<ssize_t>(msg.size())) {
            return DaemonResponse::error("Write error");
        }

        // Read frame loops: read to is_final:true or connect to close.
        while (true) {
            uint32_t resp_len_net;
            ssize_t hn = read(fd, &resp_len_net, sizeof(resp_len_net));
            if (g_transfer_cancelled) return DaemonResponse::error(r2r::cli::tr("传输已取消 (Ctrl+C)"));
            if (hn == 0) return DaemonResponse::error(r2r::cli::tr("连接在收到终帧前关闭"));
            if (hn != sizeof(resp_len_net)) return DaemonResponse::error("Read error");
            uint32_t resp_len = ntohl(resp_len_net);
            if (resp_len == 0 || resp_len > 10 * 1024 * 1024)
                return DaemonResponse::error("Response frame too large");

            std::vector<char> buffer(resp_len);
            size_t total_read = 0;
            while (total_read < resp_len) {
                ssize_t n = read(fd, buffer.data() + total_read, resp_len - total_read);
                if (g_transfer_cancelled) return DaemonResponse::error(r2r::cli::tr("传输已取消 (Ctrl+C)"));
                if (n <= 0) return DaemonResponse::error("Read error");
                total_read += static_cast<size_t>(n);
            }

            DaemonResponse resp;
            try {
                resp = DaemonResponse::deserialize(std::string(buffer.begin(), buffer.end()));
            } catch (...) { return DaemonResponse::error("Parse error"); }

            bool is_final = resp.data.is_object() && resp.data.value("is_final", true);
            if (is_final) return resp;
            if (on_progress) on_progress(resp);
        }
    }

private:
    // Build a new connection to daemon and return to fd (failed to return to -1, caller responsible for close).
    int open_conn() {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            spdlog::error("Failed to create socket: {}", strerror(errno));
            return -1;
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);
        if (::connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            spdlog::error("Failed to connect to daemon at {}: {}", socket_path_, strerror(errno));
            close(fd);
            return -1;
        }
        return fd;
    }

    std::string socket_path_;
};

// ---------------------------------------------------------------------------
// Structured issue printing (correction error, etc.). Extracted from print_response for sharing of lint sub-commands
// - plan_validator and daemon produced the same {severity, code, step_id,
// field, message, hint} issues array, where humans can only read and render.
// ---------------------------------------------------------------------------
void print_issues(const json& issues) {
    int idx = 1;
    for (const auto& issue : issues) {
        std::cout << "\n" << idx++ << ". ";

        std::string severity = issue.value("severity", "error");
        if (severity == "error") {
            std::cout << "\033[1;31m[ERROR]\033[0m ";
        } else if (severity == "warning") {
            std::cout << "\033[1;33m[WARNING]\033[0m ";
        } else {
            std::cout << "[INFO] ";
        }

        // Note: nlohmann json's .emtty() against ** string** always false (it's only available)
        // All right, let's just get it out of here and get it out.
        // Otherwise, empty step_id "" will be printed as "step ''".
        auto field_str = [&](const char* key) -> std::string {
            return issue.contains(key) && issue[key].is_string()
                       ? issue[key].get<std::string>() : std::string();
        };

        std::string step_id = field_str("step_id");
        if (!step_id.empty()) {
            std::cout << r2r::cli::tr("步骤 '") << step_id << "': ";
        }

        std::cout << issue.value("message", "Unknown error") << "\n";

        std::string field = field_str("field");
        if (!field.empty()) std::cout << r2r::cli::tr("   字段: ") << field << "\n";
        std::string code = field_str("code");
        if (!code.empty()) std::cout << r2r::cli::tr("   错误码: ") << code << "\n";
        std::string hint = field_str("hint");
        if (!hint.empty())
            std::cout << r2r::cli::tr("   \033[1;36m💡 建议: ") << hint << "\033[0m\n";
    }
    std::cout << std::endl;
}

// Print response (human readable, coloured)
void print_response(const DaemonResponse& resp) {
    if (resp.success) {
        std::cout << "\033[1;32m[SUCCESS]\033[0m " << resp.message << std::endl;
        if (!resp.data.empty() && !resp.data.is_null()) {
            std::cout << resp.data.dump(2) << std::endl;
        }
    } else {
        std::cout << "\033[1;31m[ERROR]\033[0m " << resp.message << std::endl;

        // Structural verification errors (issues arrays) are rendered separately and the rest are directly dump.
        if (!resp.data.empty() && !resp.data.is_null()) {
            if (resp.data.contains("issues") && resp.data["issues"].is_array()) {
                std::cout << r2r::cli::tr("\n\033[1;33m详细错误:\033[0m\n");
                print_issues(resp.data["issues"]);
            } else {
                std::cout << resp.data.dump(2) << std::endl;
            }
        }
    }
}

// -json mode: Output a complete response object for consumption in scripts, etc.
// The output of the entire {success, message, data}, not just data - scripts can read both results and messages.
// There is another exit code for success or failure.
void print_json(const DaemonResponse& resp) {
    json j;
    j["success"] = resp.success;
    j["message"] = resp.message;
    j["data"] = resp.data;
    std::cout << j.dump(2) << std::endl;
}

// Print response to barrier type commands
//
// There are two practical reasons to write a single print_response without repeating it:
//
// 1) The three commands** return also if they have not been reached to access=true** (data read = false).
//    The reason is that DaemonResponse::error() will lose data, and timeout is the one that needs to see the details.
//    Time -- to a few nodes, who's missing, how much. With print_response, it's gonna be overtime.
//    Green [SUCCESS], just to show that the best thing to look at is okay.
// 2)'s original JSON skew_us / waited_us, which are unfriendly to people, needs to be replaced by milliseconds and explained.
void print_barrier_response(const DaemonResponse& resp) {
    if (!resp.success) {
        std::cout << "\033[1;31m[ERROR]\033[0m " << resp.message << std::endl;
        return;
    }

    const auto& d = resp.data;
    bool reached = d.value("reached", false);

    if (reached) {
        std::cout << "\033[1;32m[REACHED]\033[0m " << resp.message << std::endl;
    } else {
        // Yellow rather than red: Timeout is a normal result branch, not an error in the order.
        std::cout << "\033[1;33m[NOT REACHED]\033[0m " << resp.message << std::endl;
    }

    auto ms = [](int64_t us) { return static_cast<double>(us) / 1000.0; };

    if (d.contains("waited_us")) {
        std::cout << r2r::cli::tr("  实际等待: ") << ms(d.value("waited_us", 0LL)) << " ms\n";
    }
    // Precision looking at skew, not reached - reached=true just means no timeout.
    if (d.value("target_us", 0LL) > 0) {
        std::cout << r2r::cli::tr("  睡眠精度: ") << ms(d.value("skew_us", 0LL))
                  << r2r::cli::tr(" ms（正数=晚于目标）\n");
    }
    if (d.value("retargeted", false)) {
        std::cout << r2r::cli::tr("  \033[1;36m等待途中集群时间被校正，剩余等待已重算\033[0m\n");
    }
    if (d.value("latched", false)) {
        std::cout << r2r::cli::tr("  信号在进入等待前就已到达（") << ms(d.value("latched_ago_us", 0LL))
                  << r2r::cli::tr(" ms 前），未实际阻塞\n");
    }

    if (d.contains("expected")) {
        std::cout << r2r::cli::tr("  到达: ") << d.value("arrived_count", 0) << "/"
                  << d.value("expected", 0) << "  [";
        bool first = true;
        for (const auto& a : d.value("arrived", json::array())) {
            if (!first) std::cout << ", ";
            std::cout << a.get<std::string>();
            first = false;
        }
        std::cout << "]\n";
        if (d.contains("missing")) {
            std::cout << r2r::cli::tr("  \033[1;31m未到达: ");
            bool f2 = true;
            for (const auto& m : d["missing"]) {
                if (!f2) std::cout << ", ";
                std::cout << m.get<std::string>();
                f2 = false;
            }
            std::cout << "\033[0m\n";
        }
        if (d.contains("pruned_stale")) {
            std::cout << r2r::cli::tr("  （已清掉 ") << d.value("pruned_stale", 0)
                      << r2r::cli::tr(" 条上一轮的陈旧到达记录）\n");
        }
    }

    // The upper limit of the barrier's accuracy is the quality of time synchronization.
    // Both of them have "cluster moments" that only make sense in this node -- that must be said.
    // If not, the user will think that the nodes are already aligned.
    bool auth = d.value("ntp_authority", false);
    bool synced = d.value("cluster_synced", false);
    if (!auth && !synced && d.value("target_us", 0LL) > 0) {
        std::cout << r2r::cli::tr("  \033[1;33m注意: 本节点既非 NTP 权威也未被集群同步过，"
                     "此处的\"集群时刻\"只在本节点内有意义。\n"
                     "        跨节点对齐请先跑 ntp_sync（局域网）或 ntp_sync_online\033[0m\n");
    }
}

// epoch microseconds are currently available. run --wait uses this to distinguish between "new post-launch" sessions and historical sessions.
static int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// Run<task> [json] [-wait]: facilitate sealing.
//
// execute_task is "go back" (daemon Runs from detached) without it.
// session_id, too, does not wait. --wait fills in the closed loop:
//   1) remembers the launch of the execute_task;
//   2) round of list_sessions for task_name matches and starts later than the start of the session;
//   3) receive the session_id and consult the session_report until status leaves RNING;
//   4) print the final and the first failed step (responsible for failure).
//
// Known limits: (task_name, started_us) accepts a session, and the same name is sent with a possible error.
// This post is part of our special coverage “Risk of Risks” in the planning document.
static int do_run(IDaemonClient& client, const std::string& task_name,
                  const json& params, bool wait, bool json_mode) {
    DaemonCommand ex;
    ex.command = "execute_task";
    ex.params["task_name"] = task_name;
    ex.params["params"] = params;

    int64_t start_us = now_us();
    auto resp = client.send_command(ex);

    if (!resp.success) {
        if (json_mode) print_json(resp); else print_response(resp);
        return 1;
    }
    if (!wait) {
        if (json_mode) print_json(resp); else print_response(resp);
        return 0;
    }

    // --- finds the corresponding session of this task ---
    std::string sid;
    for (int i = 0; i < 50 && sid.empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        DaemonCommand ls;
        ls.command = "list_sessions";
        ls.params["limit"] = 20;
        auto lr = client.send_command(ls);
        if (lr.success && lr.data.contains("sessions")) {
            for (const auto& s : lr.data["sessions"]) {
                if (s.value("task_name", "") == task_name &&
                    s.value("started_us", (int64_t)0) >= start_us - 1000000) {
                    sid = s.value("session_id", "");
                    break;
                }
            }
        }
    }

    if (sid.empty()) {
        std::cout << r2r::cli::tr("\033[1;33m[WARN]\033[0m 任务已下发，但未能在超时内定位到会话。"
                     "用 `r2r_cli list sessions` 手动查看。\n");
        return 0;  // It's working.
    }

    if (!json_mode) {
        std::cout << r2r::cli::tr("会话 ") << sid << r2r::cli::tr(" 执行中，等待终态...\n") << std::flush;
    }

    // --- Rotation to Final ---
    json summary;
    for (int i = 0; i < 600; ++i) {  // Upper limit approximately 600*0.5s = 5min; Ctrl-C interrupted
        DaemonCommand sr;
        sr.command = "session_report";
        sr.params["session_id"] = sid;
        sr.params["include_events"] = false;
        auto rr = client.send_command(sr);
        if (rr.success && rr.data.contains("summary")) {
            summary = rr.data["summary"];
            std::string st = summary.value("status", "RUNNING");
            if (st != "RUNNING") break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    std::string status = summary.value("status", "UNKNOWN");
    bool ok = (status == "COMPLETED");

    if (json_mode) {
        json j;
        j["success"] = ok;
        j["session_id"] = sid;
        j["summary"] = summary;
        std::cout << j.dump(2) << std::endl;
    } else {
        const char* color = ok ? "\033[1;32m" : "\033[1;31m";
        std::cout << color << "[" << status << r2r::cli::tr("]\033[0m 会话 ") << sid
                  << r2r::cli::tr("  步骤 ") << summary.value("completed_steps", 0) << "/"
                  << summary.value("total_steps", 0) << r2r::cli::tr(" 完成");
        if (summary.value("failed_steps", 0) > 0) {
            std::cout << "，" << summary.value("failed_steps", 0) << r2r::cli::tr(" 失败");
        }
        std::cout << "\n";
        if (!ok && !summary.value("first_failed_step", std::string()).empty()) {
            std::cout << r2r::cli::tr("  首个失败步骤: ") << summary.value("first_failed_step", std::string())
                      << "\n";
            std::string detail = summary.value("first_error_detail", std::string());
            if (!detail.empty()) std::cout << r2r::cli::tr("  原因: ") << detail << "\n";
            std::cout << r2r::cli::tr("  完整事件: r2r_cli session ") << sid << "\n";
        }
    }
    return ok ? 0 : 1;
}

// ---------------------------------------------------------------------------
// probe <primitive_id> [k=v ...]: Run an original and print its logger output in real time.
//
// Purpose: To quickly verify whether an primitive function is normal - especially for permanent tasks (execute does not return, depend)
// while not r2r.is_cancelled() round of questions. logger in the primitive is sent back by Zenoh in real time.
// Daemon, daemon push through WebSocket here. Process:
//   1) Group a minimum one-step plan inside object_plan with a single name;
//   2) Round of list_sessions claims session_id according to the only name;
//   3) installs SIGINT handler (only stop sign, no kill process), enters pump_events observation,
//      Print logs by session_id filtering, by level top colour;
//   4) Ctrl-C → Quits observation status → cancel (global) restores SIGINT back to REPL.
//
// Only the WebSocket backend is available (daemon is needed); unix socket backend gives a switcher hint.
// ---------------------------------------------------------------------------

// SIGINT stop sign: Ctrl-C set 1 during observe state. Use volatile sig_atomic_t,
// The minimum action (mark) is done only in the signal processor, while the rest of the judgement is done in the main cycle.
static volatile std::sig_atomic_t g_probe_stop = 0;
static void probe_sigint_handler(int) { g_probe_stop = 1; }

static int do_probe(IDaemonClient& client, const std::string& primitive_id,
                    const json& params, bool json_mode) {
    if (!client.supports_events()) {
        std::cout << r2r::cli::tr("\033[1;33m[probe]\033[0m 当前后端不支持实时事件推送。\n")
                  << r2r::cli::tr("  probe 需要 WebSocket 连接，请改用:\n")
                  << r2r::cli::tr("    r2r_cli --url ws://HOST:PORT   然后 probe ") << primitive_id << "\n";
        return 1;
    }

    // 1. Group Minimum One Step Plan. The only name of the plug-in (daemon's execute_dynamic_task with plan["name"]
    //    task_name) and use it to recognize this session.
    std::string uniq = "probe_" + primitive_id + "_" + std::to_string(now_us());
    json plan;
    plan["name"] = uniq;
    plan["steps"] = json::array();
    plan["steps"].push_back(json{
        {"step_id", "s1"},
        {"action", primitive_id},
        {"params", params},
    });

    DaemonCommand ic;
    ic.command = "inject_plan";
    ic.params["plan"] = plan;
    int64_t start_us = now_us();
    auto resp = client.send_command(ic);
    if (!resp.success) {
        if (json_mode) print_json(resp); else print_response(resp);
        return 1;
    }

    // 2. recognizes session_id (repeated do_run model: task_name==uniq + start time).
    std::string sid;
    for (int i = 0; i < 25 && sid.empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        DaemonCommand ls;
        ls.command = "list_sessions";
        ls.params["limit"] = 20;
        auto lr = client.send_command(ls);
        if (lr.success && lr.data.contains("sessions")) {
            for (const auto& s : lr.data["sessions"]) {
                if (s.value("task_name", "") == uniq &&
                    s.value("started_us", (int64_t)0) >= start_us - 1000000) {
                    sid = s.value("session_id", "");
                    break;
                }
            }
        }
    }
    if (sid.empty()) {
        std::cout << r2r::cli::tr("\033[1;33m[probe]\033[0m 已下发但未能定位到会话——"
                     "原语可能启动失败（竞价无节点/编译失败）。\n"
                     "  用 `list sessions` 或 daemon 日志排查。\n");
        return 1;
    }

    if (!json_mode) {
        std::cout << r2r::cli::tr("\033[1;36m[probe]\033[0m 原语 ") << primitive_id
                  << r2r::cli::tr(" 已启动 (session ") << sid << ")\n"
                  << r2r::cli::tr("  实时日志中… 按 Ctrl-C 停止并取消\n")
                  << std::string(64, '-') << "\n" << std::flush;
    }

    // 3. contains SIGINT handler (marks only) into the observation state.
    g_probe_stop = 0;
    auto old_handler = std::signal(SIGINT, probe_sigint_handler);

    auto on_event = [&](const std::string& event_type, const json& data) {
        if (event_type != "task_log") return;
        // daemon Radio Full Volume Log, CLI side filtered by session_id only shows this probe.
        if (data.value("session_id", "") != sid) return;
        if (json_mode) {
            std::cout << data.dump() << "\n" << std::flush;
            return;
        }
        std::string level = data.value("level", "INFO");
        std::string msg = data.value("message", "");
        std::string prim = data.value("primitive", "?");
        const char* color = level == "ERROR"    ? "\033[31m"
                          : level == "CRITICAL" ? "\033[35m"
                          : level == "WARNING"  ? "\033[33m"
                          : level == "DEBUG"    ? "\033[36m"
                                                : "\033[32m";
        std::cout << color << "[" << prim << "] " << level << ": "
                  << msg << "\033[0m\n" << std::flush;
    };

    client.pump_events(on_event, []() { return g_probe_stop != 0; },
                       std::chrono::milliseconds(20));

    // 4. restores SIGINT, cancels sessions (currently the global cancel_all, REPL single probe scene is acceptable).
    std::signal(SIGINT, old_handler);
    g_probe_stop = 0;

    if (!json_mode) {
        std::cout << std::string(64, '-') << "\n"
                  << r2r::cli::tr("\033[1;33m[probe]\033[0m 观察结束，正在取消 session ") << sid << " …\n"
                  << std::flush;
    }
    DaemonCommand cc;
    cc.command = "cancel";
    cc.params = json::object();
    auto cr = client.send_command(cc);
    if (!json_mode) {
        if (cr.success) std::cout << r2r::cli::tr("\033[1;32m[probe]\033[0m 已取消。\n");
        else            std::cout << r2r::cli::tr("\033[1;31m[probe]\033[0m 取消失败: ") << cr.message << "\n";
    }
    return cr.success ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Command distribution: parsing a line to build DaemonCommand to send a blouse printing.
//
// REPL shares this function with the one-time command mode, which runs the same logic and does not drift.
// Returns the exit code (0 failed / 1), which is the one-time mode by which the process exit code is set.
// running for REPL perception quit/exit/shutdown; one-time mode ignored.
// json_mode is used for print_json output (script consumption), otherwise humans can read colour output.
// ---------------------------------------------------------------------------
static int interaction_token_command(const std::vector<std::string>& args, bool json_mode);
int handle_line(IDaemonClient& client, const std::string& line, bool json_mode, bool& running);

// Context-aware words are prepared once per Tab attempt; readline owns strdup results.
static std::vector<std::string> g_cli_candidates;
char* cli_generator(const char*, int state) {
    static size_t index;
    if (!state) index = 0;
    return index < g_cli_candidates.size() ? strdup(g_cli_candidates[index++].c_str()) : nullptr;
}

// Activities during REPL client for tab to send back list_remote_dir RPC (readline not available)
// user-data pointer, only file-level static. Only REPL main loop preset, read-only for the duration.
static IDaemonClient* g_repl_client = nullptr;

// Remote directory completion: sync once in readline return** list_remote_dir RPC (with timeout)
// Catalogue entry is a candidate. text is the part of the currently completed path segment (after @/). Use a static cache outside of a closed envelope.
// Candidate, generator press state returns one by one.
static std::vector<std::string> g_remote_candidates;
char* remote_dir_generator(const char* text, int state) {
    static size_t idx, len;
    if (!state) { idx = 0; len = strlen(text); }
    while (idx < g_remote_candidates.size()) {
        const std::string& c = g_remote_candidates[idx++];
        if (strncmp(c.c_str(), text, len) == 0) return strdup(c.c_str());
    }
    return nullptr;
}

char** cli_completion(const char* text, int start, int end) {
    (void)end;
    rl_attempted_completion_over = 1;
    rl_completion_suppress_append = 0;
    std::string buf(rl_line_buffer ? rl_line_buffer : "");
    auto query = [](const DaemonCommand& request) {
        return g_repl_client ? g_repl_client->completion_query(request) : DaemonResponse::error("No client");
    };
    auto completion = r2r::cli::complete(buf.substr(0, start), text, query);
    if (completion.kind == r2r::cli::CompletionKind::Words) {
        g_cli_candidates = std::move(completion.words);
        return rl_completion_matches(text, cli_generator);
    }
    if (completion.kind == r2r::cli::CompletionKind::Files) {
        // @file is a validate syntax marker, not part of the filesystem path.
        if (text[0] == '@') {
            g_cli_candidates.clear();
            for (int state = 0; char* match = rl_filename_completion_function(text + 1, state); ++state) {
                g_cli_candidates.push_back("@" + std::string(match)); free(match);
            }
            return rl_completion_matches(text, cli_generator);
        }
        return rl_completion_matches(text, rl_filename_completion_function);
    }
    std::string arg(text);
    auto colon = arg.find(':');
    bool looks_remote = (colon != std::string::npos && colon > 0 &&
                         arg.substr(0, colon).find('/') == std::string::npos);
    if (!looks_remote) {
        // This machine file is completed (readline self-packing; no completion_over to take over).
        return rl_completion_matches(text, rl_filename_completion_function);
    }
    // Remote Directory Completion: Synchronize the remote directory (with a timeout, failed / timeout, no candidate, no hang).
    rl_attempted_completion_over = 1;
    if (!g_repl_client) return nullptr;
    std::string uuid = arg.substr(0, colon);
    std::string path = arg.substr(colon + 1);   // It may contain @/, it may be a partial name.
    std::string dir;
    auto slash = path.find_last_of('/');
    if (slash == std::string::npos) dir = path;             // No / → whole paragraph as directory prefix
    else dir = path.substr(0, slash + 1);                   // Last / has been a directory.
    DaemonCommand dc; dc.command = "list_remote_dir";
    dc.params["remote_uuid"] = uuid;
    dc.params["path"] = dir.empty() ? "@/" : dir;
    g_remote_candidates.clear();
    try {
        auto resp = g_repl_client->completion_query(dc);
        if (resp.success && resp.data.contains("entries")) {
            for (const auto& e : resp.data["entries"]) {
                std::string name = e.value("name", "");
                if (name.empty()) continue;
                if (e.value("is_dir", false)) name += "/";
                // The candidate is a complete arg form (uuid:dir+name), which is replaced by the correct entire paragraph.
                g_remote_candidates.push_back(uuid + ":" + dir + name);
            }
        }
    } catch (...) { /* Overtime / is out of line. No candidate. */ }
    return rl_completion_matches(text, remote_dir_generator);
}

void print_help() {
    std::cout << "  --locale en|zh|auto            - Interface language (R2R_LANG overrides system locale)\n";
    std::cout << "  harness capabilities|trace [JSON|@file] - Query capability contracts and execution evidence\n";
    std::cout << "  capture start|list|status|stop|read|export|delete - Channel recording (export ID --out FILE)\n";
    std::cout << "  top / htop [--once] [--steps] [--gpu] [--session ID] [--step ID] [--node UID] [--interval MS] [--sort cpu|memory] [--offset N] [--limit N]\n";
    std::cout << "\n"
              << "========================================\n"
              << "  R2R CLI v1.1 - Available Commands\n"
              << "========================================\n"
              << "  status                          - Show daemon status\n"
              << "  list tasks                      - List available tasks\n"
              << "  task list|get|load|reload|run|remove - Manage task definitions without restarting\n"
              << "  list peers                      - List connected peers\n"
              << r2r::cli::tr("  list nodes [--group X]          - List all nodes (local + peers); --group 只列该分组\n")
              << "  list groups                     - Summarize which nodes are in each group\n"
              << "  list primitives [--warm]        - List primitives (capability catalog)\n"
              << "  list sessions                   - List recent/active sessions\n"
              << "  describe <primitive_id>         - Show one primitive's spec\n"
              << "  session <id> [inspect|events [after] [limit]] - Query session or cursor page\n"
              << "  validate <plan_json|@file>      - Dry-run validate a plan (no execution)\n"
              << "  execute_task <name> [params]    - Execute a task (async, returns immediately)\n"
              << r2r::cli::tr("  run <name> [params] [--wait]    - Execute a task; --wait blocks to终态\n")
              << "  warmup_task <name> [params]     - Warmup task: clear cache and preload primitives\n"
              << "  conversation status|snapshot|events|watch|reply <session> ... - Inspect or continue dialogue\n"
              << "  memory <open|read|append|replace|clear|delete|list|stats|gc> [JSON|@file] - Manage LLM history\n"
              << "  arbitration describe <session> [scope_path] [after_intent] - Inspect capability contracts\n"
              << "  task_event <session> <source> <JSON|@file> - Submit a dynamic Task event\n"
              << "  device list|get|query|reconcile - Inspect grants, query service receipt or reconcile\n"
              << "  inject_plan <plan_json>         - Inject a dynamic task plan\n"
              << "  signal <uuid> [status]          - Broadcast a signal (status: 0/1, default 1)\n"
              << "  trigger <name> [delay_ms]       - Broadcast time-synced signal (default 500ms)\n"
              << r2r::cli::tr("  probe <primitive_id> [k=v ...]  - 跑一个原语并实时看它的 logger 输出;\n")
              << r2r::cli::tr("                                    Ctrl-C 停止观察并取消 (仅 ws 后端)\n")
              << "  cancel                          - Cancel all running tasks\n"
              << "  cancel <session_id>             - Cancel one session (ids: sessions)\n"
              << "  cancel --task <name>            - Cancel all running sessions of one task\n"
              << "  cancel [--force]                - Repeat or --force: kill workers still cleaning up\n"
              << "  job list | job status|run|stop|enable|disable|reset|history <id>\n"
              << r2r::cli::tr("                                  - Job 层：自启 / 守护 / 定时（jobs.yaml）\n")
              << "  key <issue|verify <id>|verify-all|status>\n"
              << r2r::cli::tr("                                    - CA 密钥体系:签发/轮换(仅CA)、验证节点持钥、\n")
              << r2r::cli::tr("                                      验证全集群、查看本节点角色/密钥状态\n")
              << r2r::cli::tr("  scheduler status|migrate       - 查看副本与画像、迁移状态分片\n")
              << "  network [status]               - Show routes, probe RTT/loss and observed goodput\n"
              << "  ntp_sync                        - LAN sync: align every peer to THIS node's\n"
              << "                                    clock (no internet needed)\n"
              << "  ntp_sync_online [server]        - Sync this node to NTP first, then push the\n"
              << "                                    correction to every peer in the cluster\n"
              << "  wait_until <when>               - Block until a cluster instant.\n"
              << "                                    <when> = 5s | 500ms | 14:30 | 14:30:05\n"
              << "                                    or @<epoch_us> for an exact instant\n"
              << "  wait_for <signal> [timeout_s]   - Block until a named signal arrives from\n"
              << "                                    anywhere in the cluster (default 30s)\n"
              << "  barrier <name> [n] [timeout_s]  - Rendezvous: block until n nodes reach it\n"
              << "                                    (n omitted = all known nodes)\n"
              << "  transfer <src> <dst> [-r] [--force]\n"
              << r2r::cli::tr("                                    - 跨节点文件/目录传输（push/pull，方向由\n")
              << r2r::cli::tr("                                      哪端是 远端id:路径 判定；-r 递归）\n")
              << "  workflow <definitions|run|get|list|cancel|reconcile|publish|events|calls|devices>\n"
              << "                                    - Workflow service (0.7); run ID --input FILE --request-key KEY [--wait]\n"
              << "  shutdown                        - Shutdown daemon\n"
              << "  help                            - Show this help\n"
              << "  quit/exit                       - Exit CLI\n"
              << "========================================\n"
              << r2r::cli::tr("  本地命令（不连 daemon，直接跑）：\n")
              << r2r::cli::tr("    project <create|edit|env|export|import> - 工程脚手架与迁移\n")
              << r2r::cli::tr("    new <primitive|task|resource|managed-action> - 生成原语/任务/资源包骨架\n")
              << r2r::cli::tr("    edit <primitive_id>             - 编辑原语 spec（向导）\n")
              << r2r::cli::tr("    pack <目录|id> [--out X.tar.gz] - 打包原语（folder-based）\n")
              << r2r::cli::tr("    install <X.tar.gz> [--force]    - 安装原语包到原语目录\n")
              << r2r::cli::tr("    env <create|install|list> ...   - 命名 Python 环境管理\n")
              << r2r::cli::tr("    secret <get|set <值>|generate> [--config P] - 读写工程 config 的集群密钥\n")
              << r2r::cli::tr("    msg <list|show|hash|check> ...  - 端口数据类型（ROS2 .msg 兼容）\n")
              << r2r::cli::tr("    lint [--primitives-dir D] [--manifest M] [--tasks T] [--json] - 离线校验配置\n")
              << r2r::cli::tr("    doctor [--config P] [--json]    - 启动前静态体检（路径/端口/venv/manifest/spec）\n")
              << "========================================\n"
              << "  One-shot mode (for scripts):\n"
              << "    r2r_cli interaction token <principal> --config <gateway.json> [--json] (local secret)\n"
              << "    r2r_cli <command> [args...] [--json] [--socket PATH] [--token TOK]\n"
              << "========================================\n"
              << r2r::cli::tr("  list 默认精简显示；加 --all 看完整字段，--json 输出机器可读。\n")
              << "========================================\n"
              << std::endl;
}

// Simple rendering of the list series. daemon always returns the complete data; only the most important fields of each category are selected here
// Shows a line by line, avoiding defaults to fill the screen with /spec, which is the full capacity of /CPU/. --all when calling
// Go print_response output complete JSON, don't come in here.
//
// Returns true to indicate that it has been downscaling; false to indicate that the sub-command does not streamline the view (the caller retreats to)
// Complete output) so that there is no need for all sub-commands here.
bool print_list_compact(const std::string& subcmd, const DaemonResponse& resp) {
    if (!resp.success) return false;   // Failed to walk generic error rendering
    const auto& d = resp.data;

    if (subcmd == "nodes") {
        if (!d.contains("nodes") || !d["nodes"].is_array()) return false;
        for (const auto& n : d["nodes"]) {
            bool local = n.value("is_local", false);
            size_t ncap = n.contains("capabilities") && n["capabilities"].is_array()
                              ? n["capabilities"].size() : 0;
            // (a) The [ in-house ] identification does not show IP (daemon does not return to IP);
            // Remote node display [remote] + IP.
            if (local) {
                std::cout << r2r::cli::tr("  \033[1;32m[本机]\033[0m ") << n.value("uuid", "?");
            } else {
                std::cout << r2r::cli::tr("  \033[1;34m[远程]\033[0m ") << n.value("uuid", "?")
                          << "  " << n.value("ip", "?");
            }
            std::cout << "  (" << ncap << " capabilities)";
            // Grouping labels: Some appear as [g1,g2] at the end of the line.
            if (n.contains("groups") && n["groups"].is_array() && !n["groups"].empty()) {
                std::cout << "  \033[0;36m[";
                bool first = true;
                for (const auto& g : n["groups"]) {
                    if (!first) std::cout << ",";
                    std::cout << g.get<std::string>();
                    first = false;
                }
                std::cout << "]\033[0m";
            }
            // Name of robot: Some display; renamed red hint (requirements.name will fail due to ambiguity)
            if (n.contains("name")) {
                std::cout << "  \033[1m" << n.value("name", "") << "\033[0m";
                if (n.value("name_conflict", false)) std::cout << r2r::cli::tr(" \033[1;31m(名称重复)\033[0m");
            }
            // Robotic model: There are examples of the manufacturer / products.
            if (n.contains("robot") && n["robot"].is_object() && n["robot"].contains("vendor")) {
                std::string rv = n["robot"].value("vendor", ""), rp = n["robot"].value("product", "");
                std::cout << "  " << rv << (rp.empty() ? "" : "/" + rp);
            }
            std::cout << "\n";
        }
        std::cout << "\n" << d["nodes"].size()
                  << r2r::cli::tr(" 个节点。完整能力/电量/CPU 用 list nodes --all\n");
        return true;
    }

    if (subcmd == "primitives") {
        if (!d.contains("primitives") || !d["primitives"].is_array()) return false;
        // Press id to sort better to scan
        std::vector<const json*> items;
        for (const auto& p : d["primitives"]) items.push_back(&p);
        std::sort(items.begin(), items.end(),
                  [](const json* a, const json* b) {
                      return a->value("reference", a->value("id", "")) < b->value("reference", b->value("id", ""));
                  });
        for (const auto* p : items) {
            std::cout << "  " << p->value("reference", p->value("id", "?"));
            std::string lang = p->value("lang", "");
            if (!lang.empty()) std::cout << " [" << lang << "]";
            // Selective metadata: Only visible, R2R.X [python] v1.2.0 by alice-like
            std::string ver = p->value("version", "");
            std::string author = p->value("author", "");
            if (!ver.empty()) std::cout << " v" << ver;
            if (!author.empty()) std::cout << " by " << author;
            // Compatible machine type: robots=Unitree/G1,AgileX-styled with talent
            if (p->contains("compatible") && (*p)["compatible"].is_array() &&
                !(*p)["compatible"].empty()) {
                std::cout << " robots=";
                bool first = true;
                for (const auto& r : (*p)["compatible"]) {
                    if (!first) std::cout << ",";
                    std::cout << r2r::core::RobotModel::from_json(r).to_string();
                    first = false;
                }
            }
            std::cout << "\n";
        }
        if (d.contains("coverage")) {
            const auto& c = d["coverage"];
            std::cout << "\n" << c.value("total", 0) << r2r::cli::tr(" 个原语（cpp ")
                      << c.value("cpp", 0) << " + python " << c.value("python", 0)
                      << r2r::cli::tr("）。spec/参数详情用 describe <id>，完整用 list primitives --all\n");
        }
        return true;
    }

    if (subcmd == "sessions") {
        if (!d.contains("sessions") || !d["sessions"].is_array()) return false;
        for (const auto& s : d["sessions"]) {
            std::string st = s.value("status", "?");
            const char* color = st == "COMPLETED" ? "\033[1;32m"
                              : st == "FAILED"    ? "\033[1;31m"
                              : st == "RUNNING"   ? "\033[1;36m" : "\033[0m";
            std::cout << "  " << s.value("session_id", "?") << "  "
                      << color << st << "\033[0m  "
                      << s.value("task_name", "?") << "  ("
                      << s.value("completed_steps", 0) << "/"
                      << s.value("total_steps", 0) << r2r::cli::tr(" 步");
            if (s.value("failed_steps", 0) > 0)
                std::cout << ", " << s.value("failed_steps", 0) << r2r::cli::tr(" 失败");
            std::cout << ")\n";
        }
        std::cout << "\n" << d["sessions"].size()
                  << r2r::cli::tr(" 个会话。事件序列用 session <id>，完整用 list sessions --all\n");
        return true;
    }

    if (subcmd == "peers") {
        if (!d.contains("peers") || !d["peers"].is_array()) return false;
        for (const auto& p : d["peers"]) {
            std::cout << "  " << p.value("uuid", "?") << "  " << p.value("ip", "")
                      << "  bat=" << (p.value("battery_soc", -1.0) < 0.0
                          ? std::string("unknown") : std::to_string(p.value("battery_soc", -1.0)))
                      << "  rtt=" << (p.value("link_measured", false)
                          ? std::to_string(p.value("rtt_ms", 0.0)) + "ms" : "unknown") << "\n";
        }
        std::cout << "\n" << d["peers"].size()
                  << r2r::cli::tr(" 个邻居。全部字段用 list peers --all；某设备完整信息（含能力）用 ")
                  << r2r::cli::tr("list peers <设备id>\n");
        return true;
    }

    // tasks returns a pure string array, which is simple and does not require special processing.
    return false;
}

int handle_line(IDaemonClient& client, const std::string& line, bool json_mode, bool& running) {
    // Parsing Commands
    std::istringstream iss(line);
    std::string cmd;
    iss >> cmd;

    if (cmd == "interaction") {
        std::vector<std::string> args; std::string arg;
        while (iss >> std::quoted(arg)) args.push_back(arg);
        return interaction_token_command(args,json_mode);
    }

    // Send-and-print small tools to reuse most simple commands.
    auto send_print = [&](const DaemonCommand& dcmd) -> int {
        auto resp = client.send_command(dcmd);
        if (json_mode) print_json(resp); else print_response(resp);
        return resp.success ? 0 : 1;
    };

    // Local command: Not even a sub-order for daemon (the same set of run_* as main was assigned earlier). REPL also needs to be able to use them.
    // And REPL only goes to handle_line, so here's the intercept; otherwise secret/new/... will be hit in r2r>.
    // Consider it a daemon command to issue (unknown command). One-time mode is already assigned to main early, not here.
    if (cmd == "secret" || cmd == "msg" || cmd == "new" || cmd == "edit" || cmd == "lint" ||
        cmd == "build" || cmd == "pack" || cmd == "install" || cmd == "env" || cmd == "doctor" ||
        (cmd == "project" && [&]{ std::istringstream p(line); std::string a, sub; p >> a >> sub;
             return sub != "load" && sub != "reload" && sub != "current"; }())) {
        // Cuts the remaining token into args (after cmd).
        std::vector<std::string> args;
        std::string tok;
        while (iss >> tok) args.push_back(tok);
        auto native_args = args;
        native_args.insert(native_args.begin(), cmd);
        if (auto native = try_native_command(native_args)) return *native;
        if (cmd == "secret")  return run_secret(args);
        if (cmd == "msg")     return run_msg(args);
        if (cmd == "new")     return run_scaffold(args);
        if (cmd == "edit")    return run_edit(args);
        if (cmd == "lint")    return run_lint(args);
        if (cmd == "pack")    return run_pack(args);
        if (cmd == "install") return run_install(args);
        if (cmd == "env")     return run_env(args);
        if (cmd == "project") return run_project(args);
        if (cmd == "doctor")  return run_doctor(args);
    }

    if (cmd == "quit" || cmd == "exit") {
        std::cout << "Goodbye!" << std::endl;
        running = false;
        return 0;
    } else if (cmd == "help" || cmd == "?") {
        print_help();
        return 0;
    } else if (cmd == "capture") {
        return r2r::cli::run_capture(client, iss, json_mode);
    } else if (cmd == "top" || cmd == "htop") {
        return r2r::cli::run_top(client, iss, json_mode);
    } else if (cmd == "scheduler") {
        std::string sub;iss>>sub;
        DaemonCommand request;
        if(sub=="migrate") {
            std::string session,service,key,target,extra;
            iss>>session>>service>>key>>target>>extra;
            if(session.empty() || service.empty() || key.empty() || target.empty() || !extra.empty()) {
                std::cerr<<r2r::cli::tr("用法: scheduler migrate <session> <service> <affinity_key> <target_replica> [--json]\n");return 1;
            }
            request.command="scheduler_migrate";
            request.params={{"session_id",session},{"service_id",service},{"affinity_key",key},{"target_replica",target}};
        } else {
            std::string extra;iss>>extra;
            if((!sub.empty() && sub!="status") || !extra.empty()) {
                std::cerr<<r2r::cli::tr("用法: scheduler [status] | scheduler migrate <session> <service> <affinity_key> <target_replica> [--json]\n");return 1;
            }
            request.command="scheduler_status";
        }
        return send_print(request);
    } else if (cmd == "network") {
        std::string sub, extra;
        iss >> sub >> extra;
        if ((!sub.empty() && sub != "status") || !extra.empty()) {
            std::cerr << r2r::cli::tr("用法: network [status] [--json]\n");
            return 1;
        }
        DaemonCommand request; request.command = "network_status";
        auto response = client.send_command(request);
        if (json_mode || !response.success) {
            if (json_mode) print_json(response); else print_response(response);
            return response.success ? 0 : 1;
        }
        const auto& data = response.data;
        std::cout << "node=" << data.value("node_uid", "") << " mode=" << data.value("mode", "")
                  << " interface=" << data.value("interface_ip", "") << "\n";
        std::cout << "listen=" << data["listen"].dump() << " connect=" << data["connect"].dump() << "\n";
        for (const auto& peer : data["peers"]) {
            const auto& link = peer["link"];
            auto metric = [&](const char* key) { return link[key].is_null() ? std::string("unknown") : link[key].dump(); };
            std::cout << "  " << peer.value("uuid", "") << " " << peer.value("ip", "")
                << " rtt=" << metric("rtt_ms") << "ms jitter=" << metric("jitter_ms")
                << "ms probe_loss=" << metric("probe_loss_rate")
                << " throughput=" << metric("throughput_mbps") << "Mbps"
                << " age=" << link["sample_age_ms"] << "ms";
            if (!link.value("last_error", "").empty()) std::cout << " error=" << link["last_error"];
            std::cout << "\n";
        }
        return 0;
    } else if (cmd == "status") {
        DaemonCommand dcmd;
        dcmd.command = "status";
        dcmd.params = json::object();
        return send_print(dcmd);
    } else if (cmd == "task") {
        std::string sub,value,extra;iss>>sub;
        if(sub!="list" && sub!="get" && sub!="load" && sub!="reload" && sub!="run" && sub!="remove") {
            std::cout<<r2r::cli::tr("用法: task list | get <id> | load <任务文件或目录> | reload | run <id> [JSON参数] | remove <id>\n");return 1;
        }
        DaemonCommand request;request.command="task_"+sub;request.params=json::object();
        if(sub=="get" || sub=="run" || sub=="remove" || sub=="load") {
            iss>>std::quoted(value);
            if(value.empty()){std::cout<<r2r::cli::tr("缺少任务 ID 或路径\n");return 1;}
            if(sub=="load")request.params["source"]=std::filesystem::absolute(value).string();
            else request.params["task_id"]=value;
        }
        if(sub=="run") {
            std::getline(iss,extra);
            if(extra.find_first_not_of(" \t")!=std::string::npos) {
                try {request.params["params"]=json::parse(extra);}catch(const std::exception& error){std::cout<<error.what()<<"\n";return 1;}
            }
        } else if(iss>>extra){std::cout<<r2r::cli::tr("多余参数: ")<<extra<<"\n";return 1;}
        if(sub=="load" || sub=="reload" || sub=="remove" || sub=="run") {
            DaemonCommand query;query.command="task_list";
            const auto current=client.send_command(query);
            if(!current.success){if(json_mode)print_json(current);else print_response(current);return 1;}
            request.params["expected_revision"]=current.data.at("revision");
        }
        return send_print(request);
    } else if (cmd == "list") {
        std::string subcmd;
        iss >> subcmd;
        // The rest of the section looks for the --all / --warm logo (location is irrelevant).
        std::string rest;
        std::getline(iss, rest);
        bool show_all = rest.find("--all") != std::string::npos;
        // --group <X>: The client side filters list nodes by group (daemon returns groups at each node).
        std::string group_filter;
        {
            std::istringstream gs(rest);
            std::string t;
            while (gs >> t) {
                if (t == "--group") { if (gs >> t) group_filter = t; }
                else if (t.rfind("--group=", 0) == 0) group_filter = t.substr(8);
            }
        }
        DaemonCommand dcmd;
        dcmd.params = json::object();
        if (subcmd == "groups") {
            // list groups: A summary of each group of members by the list_nodes back-end client.
            dcmd.command = "list_nodes";
            auto resp = client.send_command(dcmd);
            if (json_mode) { print_json(resp); return resp.success ? 0 : 1; }
            if (!resp.success || !resp.data.contains("nodes")) { print_response(resp); return 1; }
            std::map<std::string, std::vector<std::string>> by_group;
            for (const auto& n : resp.data["nodes"]) {
                std::string uuid = n.value("uuid", "?");
                if (n.contains("groups") && n["groups"].is_array())
                    for (const auto& g : n["groups"]) by_group[g.get<std::string>()].push_back(uuid);
            }
            if (by_group.empty()) {
                std::cout << r2r::cli::tr("（无节点声明分组）\n");
            } else {
                for (const auto& [g, members] : by_group) {
                    std::cout << "  \033[0;36m" << g << "\033[0m (" << members.size() << ")\n";
                    for (const auto& m : members) std::cout << "      " << m << "\n";
                }
            }
            return 0;
        } else if (subcmd == "tasks") {
            dcmd.command = "list_tasks";
        } else if (subcmd == "peers") {
            dcmd.command = "list_peers";
            // Selective device id: `list peers <id>` only check the device and print complete information (including capacity).
            // Take the first non-marked token from the rest when uuid.
            std::istringstream rs(rest);
            std::string tok;
            while (rs >> tok) {
                if (tok.rfind("--", 0) == 0) continue;  // Skip --all/-json etc
                dcmd.params["uuid"] = tok;
                show_all = true;  // Specifies that = needs complete information, complete printing
                break;
            }
        } else if (subcmd == "nodes") {
            dcmd.command = "list_nodes";
        } else if (subcmd == "primitives") {
            dcmd.command = "list_primitives";
            if (rest.find("--warm") != std::string::npos) dcmd.params["warm"] = true;
        } else if (subcmd == "sessions") {
            dcmd.command = "list_sessions";
        } else {
            std::cout << r2r::cli::tr("Usage: list [tasks|peers|nodes|primitives|sessions|groups] [--all] [--group X]\n"
                         "  list nodes --group X  只列属于分组 X 的节点\n"
                         "  list groups           汇总每个分组有哪些节点") << std::endl;
            return 1;
        }
        auto resp = client.send_command(dcmd);
        // --group filter (list nodes only): Delete the groups node that does not contain that value in situ, and then follow the normal display.
        if (!group_filter.empty() && subcmd == "nodes" && resp.success &&
            resp.data.contains("nodes") && resp.data["nodes"].is_array()) {
            json kept = json::array();
            for (const auto& n : resp.data["nodes"]) {
                bool hit = false;
                if (n.contains("groups") && n["groups"].is_array())
                    for (const auto& g : n["groups"])
                        if (g.get<std::string>() == group_filter) { hit = true; break; }
                if (hit) kept.push_back(n);
            }
            resp.data["nodes"] = kept;
        }
        // --json is always complete (script consumption); --all is walking in full colour dump; default is walking to streamline view.
        // Simplified view does not apply (the tasks/ failed / structure is abnormal) back to full rendering.
        if (json_mode) {
            print_json(resp);
        } else if (show_all || !print_list_compact(subcmd, resp)) {
            print_response(resp);
        }
        return resp.success ? 0 : 1;
    } else if (cmd == "describe") {
        std::string pid;
        iss >> pid;
        if (pid.empty()) {
            std::cout << "Usage: describe <primitive_id>" << std::endl;
            return 1;
        }
        DaemonCommand dcmd;
        dcmd.command = "describe_primitive";
        dcmd.params["primitive_id"] = pid;
        return send_print(dcmd);
    } else if (cmd == "list-remote-dir" || cmd == "lsr") {
        // Diagnosing the / raw order: Directly list the remote directory (which is used to complete the base of the transfer tab).
        // See what daemon returns to some uuid/path (entries / resolved_path / message).
        std::string uuid, path;
        iss >> uuid >> path;
        if (uuid.empty()) {
            std::cout << r2r::cli::tr("用法: list-remote-dir <uuid> [远端路径(默认 @/)]") << std::endl;
            return 1;
        }
        DaemonCommand dcmd;
        dcmd.command = "list_remote_dir";
        dcmd.params["remote_uuid"] = uuid;
        dcmd.params["path"] = path.empty() ? "@/" : path;
        return send_print(dcmd);
    } else if (cmd == "transfer") {
        // Two-way: push < domestic file > < remote id: remote path > / pull < remote id: remote path > < local document >
        // The direction is determined by " which parameter contains the remote id:" (which contains the ':' and which does not contain the '/' before the colon).
        // A remote path can be used as a prefix to the @/ for a remote project root. The byte of the file is no more than the socket:daemon side-read the / writing disk.
        // The logo can be found in any position (-r/--force can be around both path parameters): first pick up the flag, and then take it out.
        // The rest of the nonflag token is in order a1/a2.
        bool force = false, recursive = false;
        std::vector<std::string> pos;
        std::string tok;
        while (iss >> tok) {
            if (tok == "--force") force = true;
            else if (tok == "-r" || tok == "--recursive") recursive = true;
            else pos.push_back(tok);
        }
        std::string a1 = pos.size() > 0 ? pos[0] : "";
        std::string a2 = pos.size() > 1 ? pos[1] : "";
        auto usage = [] {
            std::cout << r2r::cli::tr("用法:\n"
                         "  推送: transfer <本机路径> <远端id:远端路径> [-r] [--force]\n"
                         "  拉取: transfer <远端id:远端路径> <本机路径> [-r] [--force]\n"
                         "  -r 递归传目录；远端路径可用 @/ 前缀表示远端工程根") << std::endl;
        };
        if (a1.empty() || a2.empty()) { usage(); return 1; }
        // Determines whether token is "remote": contains ':' and the previous part of the colon is not empty and does not contain '/' (not like local path).
        auto is_remote = [](const std::string& s) {
            auto c = s.find(':');
            return c != std::string::npos && c > 0 && s.substr(0, c).find('/') == std::string::npos;
        };
        bool a1r = is_remote(a1), a2r = is_remote(a2);
        auto split_remote = [](const std::string& s, std::string& uuid, std::string& path) {
            auto c = s.find(':'); uuid = s.substr(0, c); path = s.substr(c + 1);
            return !uuid.empty() && !path.empty();
        };
        // This end of ~ / ~/ is being developed into $HOME (this path is read and written by daemon, which shares this CLI;
        // The ~ of the remote path is carried out by the remote daemon with its own $HOME, except here.
        auto expand_tilde = [](std::string p) -> std::string {
            if (p == "~" || p.rfind("~/", 0) == 0) {
                const char* home = std::getenv("HOME");
                if (home && *home) p = std::string(home) + p.substr(1);
            }
            return p;
        };
        if (a2r && !a1r) a1 = expand_tilde(a1);   // push: a1 is the source
        else if (a1r && !a2r) a2 = expand_tilde(a2);  // Pull: a2 is the target.
        DaemonCommand dcmd;
        if (a2r && !a1r) {
            // push: a1='s , a2= remote id: path
            std::string uuid, rpath;
            if (!split_remote(a2, uuid, rpath)) { std::cout << r2r::cli::tr("远端目标格式错: ") << a2 << std::endl; return 1; }
            std::error_code ec;
            if (!std::filesystem::exists(a1, ec)) { std::cout << r2r::cli::tr("本机路径不存在: ") << a1 << std::endl; return 1; }
            if (std::filesystem::is_directory(a1, ec) && !recursive) {
                std::cout << r2r::cli::tr("是目录，请加 -r 递归传输: ") << a1 << std::endl; return 1;
            }
            dcmd.command = "transfer_file";
            dcmd.params["local_file"] = a1;
            dcmd.params["remote_uuid"] = uuid;
            dcmd.params["remote_path"] = rpath;
            dcmd.params["force"] = force;
            dcmd.params["recursive"] = recursive;
        } else if (a1r && !a2r) {
            // pull: a1= remote id: path , a2= engine path
            std::string uuid, rpath;
            if (!split_remote(a1, uuid, rpath)) { std::cout << r2r::cli::tr("远端源格式错: ") << a1 << std::endl; return 1; }
            dcmd.command = "pull_file";
            dcmd.params["remote_uuid"] = uuid;
            dcmd.params["remote_path"] = rpath;
            dcmd.params["local_file"] = a2;
            dcmd.params["force"] = force;
            dcmd.params["recursive"] = recursive;
        } else {
            std::cout << r2r::cli::tr("无法判断方向：需恰好一个参数是 <远端id:远端路径>。\n");
            usage();
            return 1;
        }
        // Fluid transtask: Real time progress to stderr (stdout's JSON mode remains clean).
        auto on_progress = [](const DaemonResponse& pr) {
            const auto& d = pr.data;
            std::string fname = d.value("filename", "");
            uint64_t fb = d.value("file_bytes", (uint64_t)0);
            uint64_t ft = d.value("file_total", (uint64_t)0);
            int pct = d.value("pct", -1);
            auto human = [](uint64_t b) -> std::string {
                const char* u[] = {"B","KiB","MiB","GiB","TiB"};
                double v = (double)b; int i = 0;
                while (v >= 1024.0 && i < 4) { v /= 1024.0; ++i; }
                char buf[48]; std::snprintf(buf, sizeof(buf), "%.1f %s", v, u[i]); return buf;
            };
            std::cerr << "\r\033[K[transfer] " << fname << "  " << human(fb);
            if (ft) std::cerr << " / " << human(ft);
            if (pct >= 0) std::cerr << "  (" << pct << "%)";
            std::cerr << r2r::cli::tr("  [Ctrl+C 取消]") << std::flush;
        };
        auto resp = client.send_command_streaming(dcmd, on_progress);
        std::cerr << "\r\033[K" << std::flush;  // Clear the progress line.
        if (g_transfer_cancelled) {
            // Ctrl+C shutdown socket: CLI side end here; daemon side next chunk
            // The boundary (→1MiB) suspends the transtask and deletes the temporary file (which does not drop the final disc) after it has been detected that the writing failed.
            std::cerr << r2r::cli::tr("\033[1;33m[transfer]\033[0m 已取消（daemon 将在当前分块后停止并清理临时文件）\n");
            return 130;  // 128+SIGINT, follow the practice.
        }
        if (json_mode) print_json(resp); else print_response(resp);
        return resp.success ? 0 : 1;
    } else if (cmd == "harness") {
        try {
            std::string action, raw;iss >> action;std::getline(iss,raw);
            auto start=raw.find_first_not_of(" \t");json params=json::object();
            if(start!=std::string::npos) {
                raw=raw.substr(start);
                if(raw.front()=='@') {std::ifstream input(raw.substr(1));if(!input)throw std::invalid_argument("cannot open Harness request file");input>>params;}
                else params=json::parse(raw);
            }
            if(!params.is_object() || (action!="capabilities" && action!="trace"))
                throw std::invalid_argument("Usage: harness capabilities|trace [JSON|@file]");
            DaemonCommand request;request.command=action=="trace"?"session_trace":"capability_catalog";request.params=std::move(params);
            return send_print(request);
        }catch(const std::exception& error){auto response=DaemonResponse::error(error.what());if(json_mode)print_json(response);else print_response(response);return 1;}
    } else if (cmd == "memory") {
        try {
            std::string action, raw;iss >> action;std::getline(iss,raw);
            auto start=raw.find_first_not_of(" \t");
            json params=json::object();
            if(start!=std::string::npos) {
                raw=raw.substr(start);
                if(raw.front()=='@') {std::ifstream input(raw.substr(1));if(!input)throw std::invalid_argument("cannot open memory request file");input>>params;}
                else params=json::parse(raw);
            }
            if(action.empty() || !params.is_object())throw std::invalid_argument("Usage: memory <action> [JSON|@file]");
            params["action"]=action;
            DaemonCommand request;request.command="memory";request.params=std::move(params);
            return send_print(request);
        }catch(const std::exception& error){auto response=DaemonResponse::error(error.what());if(json_mode)print_json(response);else print_response(response);return 1;}
    } else if (cmd == "conversation") {
        try {
            std::string sub,sid,extra;iss >> sub >> std::quoted(sid);
            if(sid.empty())throw std::invalid_argument("Usage: conversation status|snapshot|events|watch|reply <session> ...");
            DaemonCommand request;request.params={{"session_id",sid}};
            if(sub=="status")request.command="conversation_status";
            else if(sub=="snapshot")request.command="conversation_snapshot";
            else if(sub=="events" || sub=="watch") {
                request.command="conversation_events";std::string after;iss >> after;
                if(!after.empty()) {if(after.find_first_not_of("0123456789")!=std::string::npos)throw std::invalid_argument("after must be a nonnegative integer");request.params["after"]=std::stoull(after);}
            } else if(sub=="reply") {
                std::string source,id,text;iss >> std::quoted(source) >> std::quoted(id) >> std::quoted(text);
                if(source.empty() || id.empty() || text.empty())throw std::invalid_argument("Usage: conversation reply <session> <source> <event_id> <quoted_text>");
                request.command="conversation_reply";request.params["source"]=source;request.params["event_id"]=id;request.params["text"]=text;
            } else throw std::invalid_argument("Usage: conversation status|snapshot|events|watch|reply <session> ...");
            if(iss >> extra)throw std::invalid_argument("unexpected conversation argument");
            if(sub=="watch") {
                g_probe_stop=0;
                const auto previous=std::signal(SIGINT,probe_sigint_handler);
                struct RestoreSignal {decltype(previous) handler;~RestoreSignal(){std::signal(SIGINT,handler);}} restore{previous};
                while(!g_probe_stop) {
                    auto response=client.send_command(request);
                    if(!response.success){if(json_mode)print_json(response);else print_response(response);return 1;}
                    if(!response.data.value("events",json::array()).empty() || response.data.value("truncated",false)) {if(json_mode)print_json(response);else print_response(response);}
                    request.params["after"]=response.data.at("next_cursor");
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                return 0;
            }
            return send_print(request);
        } catch(const std::exception& e){auto response=DaemonResponse::error(e.what());if(json_mode)print_json(response);else print_response(response);return 1;}
    } else if (cmd == "arbitration") {
        try {
            std::string sub,sid,path,after,extra;iss >> sub >> std::quoted(sid);
            if(sub!="describe" || sid.empty())throw std::invalid_argument("Usage: arbitration describe <session> [scope_path] [after_intent]");
            iss >> std::quoted(path) >> std::quoted(after);
            if(iss >> extra)throw std::invalid_argument("unexpected arbitration argument");
            DaemonCommand request;request.command="arbitration_describe";
            request.params={{"session_id",sid},{"scope_path",path.empty()?"/task":path},{"after",after}};
            return send_print(request);
        }catch(const std::exception& e){auto response=DaemonResponse::error(e.what());if(json_mode)print_json(response);else print_response(response);return 1;}
    } else if (cmd == "task_event") {
        try {
            std::string session,source,raw;iss >> std::quoted(session) >> std::quoted(source);
            std::getline(iss,raw);auto begin=raw.find_first_not_of(" \t");
            if(session.empty() || source.empty() || begin==std::string::npos)
                throw std::invalid_argument("Usage: task_event <session_id> <source> <event_json|@file>");
            raw.erase(0,begin);json event;
            if(raw.front()=='@') {std::ifstream input(raw.substr(1));if(!input)throw std::invalid_argument("cannot open Task event file");event=json::parse(input);}
            else event=json::parse(raw);
            DaemonCommand request;request.command="task_event";
            request.params={{"session_id",session},{"source",source},{"event",event}};
            return send_print(request);
        }catch(const std::exception& error) {
            auto response=DaemonResponse::error(error.what());if(json_mode)print_json(response);else print_response(response);return 1;
        }
    } else if (cmd == "device") {
        try {
        std::string sub,activation,extra;iss >> std::quoted(sub);
        DaemonCommand request;request.params=json::object();
        if(sub=="list" || sub=="get") {
            request.command="task_devices";
            if(sub=="get") {iss >> std::quoted(activation);if(activation.empty())throw std::invalid_argument("Usage: device get <activation_id>");request.params["activation_id"]=activation;}
            if(iss >> extra)throw std::invalid_argument("unexpected device query argument");
        } else if(sub=="query") {
            iss >> std::quoted(activation);
            if(activation.empty() || (iss >> extra))throw std::invalid_argument("Usage: device query <activation_id>");
            request.command="query_task_device";request.params["activation_id"]=activation;
        } else if(sub=="reconcile") {
            std::string file;iss >> std::quoted(activation) >> std::quoted(file);
            if(activation.empty() || file.empty() || file.front()!='@' || (iss >> extra))
                throw std::invalid_argument("Usage: device reconcile <activation_id> @controller-receipt.json");
            std::ifstream input(file.substr(1));if(!input)throw std::invalid_argument("cannot open controller receipt");
            request.command="reconcile_task_device";request.params["activation_id"]=activation;
            request.params["receipt"]=json::parse(input);
        } else throw std::invalid_argument("Usage: device list | get <activation_id> | query <activation_id> | reconcile <activation_id> @receipt.json");
        return send_print(request);
        } catch(const std::exception& e) {
            auto response=DaemonResponse::error(e.what());
            if(json_mode)print_json(response);else print_response(response);
            return 2;
        }
    } else if (cmd == "session") {
        try {
            std::string sid,sub,extra;iss >> std::quoted(sid) >> sub;
            if(sid.empty())throw std::invalid_argument("Usage: session <id> [inspect | events [after] [limit]]");
            DaemonCommand request;request.params["session_id"]=sid;
            if(sub.empty())request.command="session_report";
            else if(sub=="inspect")request.command="session_inspect";
            else if(sub=="events") {
                request.command="session_events";
                for(const auto* key:{"after","limit"}) {
                    std::string number;if(!(iss >> number))break;
                    if(number.empty() || number.find_first_not_of("0123456789")!=std::string::npos)
                        throw std::invalid_argument(std::string(key)+" must be a nonnegative integer");
                    request.params[key]=std::stoull(number);
                }
            } else throw std::invalid_argument("Usage: session <id> [inspect | events [after] [limit]]");
            if(iss >> extra)throw std::invalid_argument("unexpected session argument");
            return send_print(request);
        } catch(const std::exception& e) {
            auto response=DaemonResponse::error(e.what(),json::object(),"INVALID_ARGUMENT");
            if(json_mode)print_json(response);else print_response(response);
            return 2;
        }
    } else if (cmd == "project") {
        // Run-time project operations ( even daemon): load < directory > / reload [-force] / current.
        // create/edit/export/import/run has been diverted from main to local run_project, not here.
        std::string sub;
        iss >> sub;
        DaemonCommand dcmd;
        if (sub == "load") {
            std::string dir, tok; bool force = false;
            while (iss >> tok) { if (tok == "--force") force = true; else if (dir.empty()) dir = tok; }
            if (dir.empty()) { std::cout << r2r::cli::tr("用法: project load <工程目录> [--force]") << std::endl; return 1; }
            // Parsing the project directory to the absolute path of config/node.yaml (daemon to load it).
            r2r::project::ProjectManifest pm; std::string proj_root;
            if (!r2r::project::load_project(dir, pm, proj_root)) {
                std::cout << r2r::cli::tr("未找到工程（缺 project.yaml）: ") << dir << std::endl; return 1;
            }
            std::string cfg_path = (std::filesystem::path(proj_root) / pm.config_rel).string();
            dcmd.command = "load_project";
            dcmd.params["config_path"] = cfg_path;
            dcmd.params["force"] = force;
            return send_print(dcmd);
        } else if (sub == "reload") {
            std::string tok; bool force = false;
            while (iss >> tok) if (tok == "--force") force = true;
            dcmd.command = "reload_project";
            dcmd.params["force"] = force;
            return send_print(dcmd);
        } else if (sub == "current") {
            dcmd.command = "current_project";
            return send_print(dcmd);
        } else {
            std::cout << r2r::cli::tr("用法: project <load <目录>|reload|current> [--force]") << std::endl;
            return 1;
        }
    } else if (cmd == "validate") {
        // validate <plan_json | @file>
        std::string rest;
        std::getline(iss, rest);
        // Remove the lead space.
        size_t s = rest.find_first_not_of(" \t");
        if (s == std::string::npos) {
            std::cout << "Usage: validate <plan_json | @file.json>" << std::endl;
            return 1;
        }
        rest = rest.substr(s);
        bool strict_validation = false, review_validation = false;
        while (rest.rfind("--strict ", 0) == 0 || rest.rfind("--review ", 0) == 0) {
            const auto end = rest.find(' ');
            strict_validation = strict_validation || rest.substr(0, end) == "--strict";
            review_validation = review_validation || rest.substr(0, end) == "--review";
            rest.erase(0, rest.find_first_not_of(" ", end));
        }

        std::string plan_str;
        if (rest[0] == '@') {
            std::string path = rest.substr(1);
            std::ifstream f(path);
            if (!f) {
                std::cout << r2r::cli::tr("无法读取文件: ") << path << std::endl;
                return 1;
            }
            std::stringstream ss;
            ss << f.rdbuf();
            plan_str = ss.str();
        } else {
            plan_str = rest;
        }

        json plan;
        try {
            plan = json::parse(plan_str);
        } catch (const std::exception& e) {
            std::cout << "Invalid JSON plan: " << e.what() << std::endl;
            return 1;
        }

        DaemonCommand dcmd;
        dcmd.command = "validate_plan";
        dcmd.params["plan"] = plan;
        dcmd.params["strict"] = strict_validation;
        dcmd.params["review"] = review_validation;
        auto resp = client.send_command(dcmd);
        if (json_mode) {
            print_json(resp);
        } else {
            // validate_plan, even if the plan is not legal, success=true (declared as data.valid) is not the only one who is not in charge of the project.
            // So here's the data rendering instead of the print_response branch of success or failure.
            bool valid = resp.data.value("valid", false);
            if (valid) {
                std::cout << "\033[1;32m[VALID]\033[0m " << resp.message << std::endl;
            } else {
                std::cout << "\033[1;31m[INVALID]\033[0m " << resp.message << std::endl;
            }
            if (resp.data.contains("issues") && resp.data["issues"].is_array() &&
                !resp.data["issues"].empty()) {
                print_issues(resp.data["issues"]);
            }
        }
        if (!json_mode && resp.data.contains("review")) r2r::cli::print_plan_review(resp.data["review"]);
        // Invalid plans return a nonzero exit code for authoring checks.
        return resp.data.value("valid", false) ? 0 : 1;
    } else if (cmd == "signal") {
        std::string uuid;
        iss >> uuid;
        if (uuid.empty()) {
            std::cout << "Usage: signal <uuid> [status]" << std::endl;
            return 1;
        }
        int status = 1;
        iss >> status;  // Save default for failure
        DaemonCommand dcmd;
        dcmd.command = "signal";
        dcmd.params["uuid"] = uuid;
        dcmd.params["status"] = (status != 0);
        return send_print(dcmd);
    } else if (cmd == "trigger") {
        std::string signal_name;
        iss >> signal_name;
        if (signal_name.empty()) {
            std::cout << "Usage: trigger <name> [delay_ms]" << std::endl;
            return 1;
        }
        int delay_ms = 500;
        iss >> delay_ms;
        DaemonCommand dcmd;
        dcmd.command = "trigger";
        dcmd.params["name"] = signal_name;
        dcmd.params["delay_ms"] = delay_ms;
        return send_print(dcmd);
    } else if (cmd == "workflow") {
        try {
            std::string sub, id, token;
            iss >> std::quoted(sub);
            const std::set<std::string> known = {"definitions", "run", "get", "list", "cancel", "reconcile", "publish", "events", "calls", "devices"};
            if (!known.count(sub)) throw std::runtime_error("workflow definitions|run|get|list|cancel|reconcile|publish|events|calls|devices");
            DaemonCommand request;
            request.command = "workflow_" + (sub == "run" ? std::string("start") : sub);
            request.params = json::object();
            if (sub == "run" || sub == "get" || sub == "cancel" || sub == "reconcile" || sub == "events" || sub == "calls" || sub == "publish") {
                if (!(iss >> std::quoted(id)) || id.empty()) throw std::runtime_error("workflow " + sub + " requires an ID");
                request.params[sub == "run" ? "workflow" : sub == "publish" ? "event" : "run_id"] = id;
            }
            bool wait = false;
            const std::map<std::string, std::set<std::string>> allowed = {
                {"run", {"--input", "--request-key", "--wait"}}, {"list", {"--limit"}},
                {"events", {"--after", "--limit"}}, {"reconcile", {"--cancel"}},
                {"publish", {"--correlation", "--event-id", "--payload", "--ttl"}}};
            std::set<std::string> seen;
            while (iss >> std::quoted(token)) {
                auto found = allowed.find(sub);
                if (found == allowed.end() || !found->second.count(token) || !seen.insert(token).second)
                    throw std::runtime_error("unexpected or repeated workflow option: " + token);
                if (token == "--wait") { wait = true; continue; }
                if (token == "--cancel") { request.params["cancel"] = true; continue; }
                std::string value;
                if (!(iss >> std::quoted(value))) throw std::runtime_error("missing value: " + token);
                if (token == "--input" || token == "--payload") {
                    std::ifstream file(value, std::ios::binary);
                    if (!file) throw std::runtime_error("cannot read JSON file: " + value);
                    file.seekg(0, std::ios::end);
                    if (file.tellg() > 65536) throw std::runtime_error("workflow input/payload exceeds 64 KiB");
                    file.seekg(0);
                    request.params[token == "--input" ? "input" : "payload"] = json::parse(file);
                } else if (token == "--request-key") request.params["request_key"] = value;
                else if (token == "--correlation") request.params["correlation"] = value;
                else if (token == "--event-id") request.params["event_id"] = value;
                else if (token == "--ttl") request.params["ttl_s"] = json::parse(value);
                else request.params[token == "--limit" ? "limit" : "after"] = json::parse(value);
            }
            if (sub == "run" && (!request.params.contains("input") || !request.params.contains("request_key")))
                throw std::runtime_error("workflow run ID --input FILE.json --request-key KEY [--wait]");
            if (sub == "publish" && (!request.params.contains("correlation") || !request.params.contains("event_id") || !request.params.contains("payload")))
                throw std::runtime_error("workflow publish EVENT --correlation KEY --event-id ID --payload FILE.json [--ttl SECONDS]");
            auto response = client.send_command(request);
            if (wait && response.success) {
                auto rid = response.data.at("id").get<std::string>();
                while (response.success && (response.data.value("state", "") == "RUNNING" || response.data.value("state", "") == "PENDING")) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    request.command = "workflow_get";
                    request.params = {{"run_id", rid}};
                    response = client.send_command(request);
                }
            }
            if (json_mode) print_json(response); else print_response(response);
            return response.success && (!wait || response.data.value("state", "") == "COMPLETED") ? 0 : 1;
        } catch (const std::exception& e) {
            auto response = DaemonResponse::error(e.what());
            if (json_mode) print_json(response); else print_response(response);
            return 2;
        }
    } else if (cmd == "job") {
        // Job floor: Job list job status →stop→enable →disable →history → → → → →
        std::string sub, id, tok;
        iss >> sub;
        const bool known = sub == "list" || sub == "status" || sub == "run" || sub == "stop" ||
                           sub == "enable" || sub == "disable" || sub == "reset" || sub == "history";
        if (!known) {
            std::cout << r2r::cli::tr("用法: job list\n"
                         "      job status|stop|enable|disable|reset <id>\n"
                         "      job run <id> [key=value ...]\n"
                         "      job history <id> [--limit N]\n");
            return 1;
        }
        DaemonCommand dcmd;
        dcmd.command = "job_" + sub;
        dcmd.params = json::object();
        if (sub != "list") {
            iss >> id;
            if (id.empty()) { std::cout << r2r::cli::tr("用法: job ") << sub << " <id>\n"; return 1; }
            dcmd.params["id"] = id;
        }
        if (sub == "run") {
            json args = json::object();
            while (iss >> tok) {
                if (tok == "--arg") continue;
                const auto eq = tok.find('=');
                if (eq == std::string::npos || eq == 0) { std::cout << r2r::cli::tr("参数须为 key=value: ") << tok << "\n"; return 1; }
                const std::string v = tok.substr(eq + 1);
                json jv;
                try { jv = json::parse(v); } catch (...) { jv = v; }
                args[tok.substr(0, eq)] = jv;
            }
            if (!args.empty()) dcmd.params["args"] = args;
        } else if (sub == "history") {
            while (iss >> tok) {
                if (tok == "--limit") continue;
                try { dcmd.params["limit"] = std::stoi(tok); } catch (...) {}
            }
        }
        return send_print(dcmd);
    } else if (cmd == "cancel") {
        // cancel All running sessions
        // cancel <session_id> cancels only this session (id see sessions)
        // cancel --task < task name > Cancel all running sessions of the task
        // You can add --force /-f: Kill with those who are still working.
        DaemonCommand dcmd;
        dcmd.command = "cancel";
        dcmd.params = json::object();
        std::string tok;
        while (iss >> tok) {
            if (tok == "--force" || tok == "-f") {
                dcmd.params["force"] = true;
            } else if (tok == "--task" || tok == "-t") {
                std::string name;
                if (!(iss >> name)) { std::cout << r2r::cli::tr("用法: cancel --task <任务名> [--force]\n"); return 1; }
                dcmd.params["task_name"] = name;
            } else if (!tok.empty() && tok[0] == '-') {
                std::cout << r2r::cli::tr("用法: cancel [<session_id> | --task <任务名>] [--force]\n"); return 1;
            } else if (dcmd.params.contains("session_id")) {
                std::cout << r2r::cli::tr("一次只能取消一个会话；按任务取消用 --task\n"); return 1;
            } else {
                dcmd.params["session_id"] = tok;
            }
        }
        if (dcmd.params.contains("session_id") && dcmd.params.contains("task_name")) {
            std::cout << r2r::cli::tr("session_id 与 --task 只能给一个\n"); return 1;
        }
        return send_print(dcmd);
    } else if (cmd == "key") {
        // CA Key system: keep issue →verify <uuid> →verify-all →status. All go daemon.
        std::string sub;
        iss >> sub;
        DaemonCommand dcmd;
        if (sub == "issue") {
            dcmd.command = "issue_key";
            dcmd.params = json::object();
        } else if (sub == "verify") {
            std::string uuid; iss >> uuid;
            if (uuid.empty()) { std::cout << r2r::cli::tr("用法: key verify <node_uuid>\n"); return 1; }
            dcmd.command = "verify_node";
            dcmd.params["uuid"] = uuid;
        } else if (sub == "verify-all") {
            dcmd.command = "verify_cluster";
            dcmd.params = json::object();
        } else if (sub == "status") {
            dcmd.command = "key_status";
            dcmd.params = json::object();
        } else {
            std::cout << r2r::cli::tr("用法: key <issue|verify <uuid>|verify-all|status>\n"
                         "  issue       签发/轮换集群会话密钥(仅 CA 节点)\n"
                         "  verify <id> 验证某节点是否持有当前有效集群密钥\n"
                         "  verify-all  验证集群内所有已知节点\n"
                         "  status      本节点角色/密钥状态\n");
            return 1;
        }
        return send_print(dcmd);
    } else if (cmd == "probe") {
        std::string prim_id;
        iss >> prim_id;
        if (prim_id.empty()) {
            std::cout << "Usage: probe <primitive_id> [key=value ...]" << std::endl;
            return 1;
        }
        // The remaining token resolution is a key=value parameter. Values are extrapolated (other than a int/float/bool/ string),
        // Otherwise, the parameters in the spec numeric /ble will be rejected by the plan verifier because they are actually string.
        json params = json::object();
        std::string kv;
        while (iss >> kv) {
            auto eq = kv.find('=');
            if (eq == std::string::npos) continue;
            std::string key = kv.substr(0, eq);
            std::string val = kv.substr(eq + 1);
            if (val == "true" || val == "false") {
                params[key] = (val == "true");
                continue;
            }
            // Try the integer number; try the floating point; fail to leave a string. Use idx to ensure that the entire token is consumed.
            try {
                size_t idx = 0;
                long long iv = std::stoll(val, &idx);
                if (idx == val.size()) { params[key] = iv; continue; }
            } catch (...) {}
            try {
                size_t idx = 0;
                double dv = std::stod(val, &idx);
                if (idx == val.size()) { params[key] = dv; continue; }
            } catch (...) {}
            params[key] = val;
        }
        return do_probe(client, prim_id, params, json_mode);
    } else if (cmd == "execute_task" || cmd == "run") {
        std::string task_name;
        iss >> task_name;
        if (task_name.empty()) {
            std::cout << "Usage: " << cmd << " <task_name> [json_params]"
                      << (cmd == "run" ? " [--wait]" : "") << std::endl;
            return 1;
        }

        std::string rest;
        std::getline(iss, rest);

        // run supports --wait: Remove it from the rest of the string, the rest being JSON params.
        bool wait = false;
        if (cmd == "run") {
            size_t pos = rest.find("--wait");
            if (pos != std::string::npos) {
                wait = true;
                rest.erase(pos, 6);
            }
        }

        json params = json::object();
        size_t s = rest.find_first_not_of(" \t");
        if (s != std::string::npos) {
            std::string ptxt = rest.substr(s);
            // To finish the blanks.
            size_t e = ptxt.find_last_not_of(" \t");
            if (e != std::string::npos) ptxt = ptxt.substr(0, e + 1);
            if (!ptxt.empty()) {
                try {
                    params = json::parse(ptxt);
                } catch (const std::exception& e) {
                    std::cout << "Invalid JSON params: " << e.what() << std::endl;
                    return 1;
                }
            }
        }

        if (cmd == "run") {
            return do_run(client, task_name, params, wait, json_mode);
        }
        DaemonCommand dcmd;
        dcmd.command = "execute_task";
        dcmd.params["task_name"] = task_name;
        dcmd.params["params"] = params;
        return send_print(dcmd);
    } else if (cmd == "warmup_task") {
        std::string task_name;
        iss >> task_name;
        if (task_name.empty()) {
            std::cout << "Usage: warmup_task <task_name> [json_params]" << std::endl;
            return 1;
        }
        std::string params_str;
        std::getline(iss, params_str);
        json params = json::object();
        if (!params_str.empty() && params_str.find_first_not_of(" \t") != std::string::npos) {
            try {
                params = json::parse(params_str);
            } catch (const std::exception& e) {
                std::cout << "Invalid JSON params: " << e.what() << std::endl;
                return 1;
            }
        }
        DaemonCommand dcmd;
        dcmd.command = "warmup_task";
        dcmd.params["task_name"] = task_name;
        dcmd.params["params"] = params;
        return send_print(dcmd);
    } else if (cmd == "inject_plan") {
        std::string plan_str;
        std::getline(iss, plan_str);
        if (plan_str.empty() || plan_str.find_first_not_of(" \t") == std::string::npos) {
            std::cout << "Usage: inject_plan <plan_json>" << std::endl;
            return 1;
        }
        json plan;
        try {
            plan = json::parse(plan_str);
        } catch (const std::exception& e) {
            std::cout << "Invalid JSON plan: " << e.what() << std::endl;
            return 1;
        }
        DaemonCommand dcmd;
        dcmd.command = "inject_plan";
        dcmd.params["plan"] = plan;
        return send_print(dcmd);
    } else if (cmd == "ntp_sync" || cmd == "ntp_sync_online") {
        std::string server;
        iss >> server;
        DaemonCommand dcmd;
        dcmd.command = cmd;
        dcmd.params = json::object();
        if (!server.empty()) {
            if (cmd == "ntp_sync_online") {
                dcmd.params["server"] = server;
            } else {
                std::cout << r2r::cli::tr("提示: ntp_sync 是局域网模式，不使用 NTP 服务器地址（已忽略 '")
                          << server << r2r::cli::tr("'）。需要联网授时请用 ntp_sync_online\n");
            }
        }
        auto resp = client.send_command(dcmd);
        if (json_mode) {
            print_json(resp);
        } else {
            print_response(resp);
            // Details of the perpeer: The aggregate line has only "a few successes" and the check needs to look at the correction of each perpeer with RTT.
            if (resp.success && resp.data.contains("peers")) {
                for (const auto& p : resp.data["peers"]) {
                    if (p.value("success", false)) {
                        std::cout << "  " << p.value("uuid", "?")
                                  << r2r::cli::tr(": 校正 ") << p.value("correction_us", 0)
                                  << r2r::cli::tr(" us (同步前差 ") << p.value("before_diff_us", 0)
                                  << " us, RTT " << p.value("rtt_us", 0) << " us)\n";
                    } else {
                        std::cout << "  " << p.value("uuid", "?")
                                  << r2r::cli::tr(": 失败 - ") << p.value("error", "?") << "\n";
                    }
                }
            }
        }
        return resp.success ? 0 : 1;
    } else if (cmd == "wait_until") {
        std::string when;
        iss >> when;
        if (when.empty()) {
            std::cout << "Usage: wait_until <5s|500ms|14:30|14:30:05|@epoch_us>\n";
            return 1;
        }
        DaemonCommand dcmd;
        dcmd.command = "wait_until";
        dcmd.params = json::object();
        if (when[0] == '@') {
            try {
                dcmd.params["at_us"] = std::stoll(when.substr(1));
            } catch (...) {
                std::cout << "Bad @epoch_us value: " << when << "\n";
                return 1;
            }
        } else if (when.find(':') != std::string::npos) {
            dcmd.params["at"] = when;
        } else {
            dcmd.params["in"] = when;
        }
        if (!json_mode)
            std::cout << r2r::cli::tr("等待中（阻塞至目标时刻，Ctrl-C 可中断 daemon）...\n") << std::flush;
        auto resp = client.send_command(dcmd);
        if (json_mode) print_json(resp); else print_barrier_response(resp);
        return resp.success ? 0 : 1;
    } else if (cmd == "wait_for") {
        std::string signal_name;
        iss >> signal_name;
        if (signal_name.empty()) {
            std::cout << "Usage: wait_for <signal_name> [timeout_s]\n";
            return 1;
        }
        double timeout_s = 30.0;
        iss >> timeout_s;
        DaemonCommand dcmd;
        dcmd.command = "wait_for";
        dcmd.params = json::object();
        dcmd.params["name"] = signal_name;
        dcmd.params["timeout_s"] = timeout_s;
        if (!json_mode)
            std::cout << r2r::cli::tr("等待信号 '") << signal_name << r2r::cli::tr("'（最多 ") << timeout_s
                      << "s）...\n" << std::flush;
        auto resp = client.send_command(dcmd);
        if (json_mode) print_json(resp); else print_barrier_response(resp);
        return resp.success ? 0 : 1;
    } else if (cmd == "barrier" || cmd == "distributed_barrier") {
        std::string name;
        iss >> name;
        if (name.empty()) {
            std::cout << "Usage: barrier <name> [expected_nodes] [timeout_s]\n";
            return 1;
        }
        long expected = 0;
        double timeout_s = 30.0;
        iss >> expected;
        iss >> timeout_s;
        DaemonCommand dcmd;
        dcmd.command = "distributed_barrier";
        dcmd.params = json::object();
        dcmd.params["name"] = name;
        if (expected > 0) dcmd.params["expected"] = expected;
        dcmd.params["timeout_s"] = timeout_s;
        if (!json_mode)
            std::cout << r2r::cli::tr("在屏障 '") << name << r2r::cli::tr("' 上等待")
                      << (expected > 0 ? (" " + std::to_string(expected) + r2r::cli::tr(" 个节点"))
                                       : std::string(r2r::cli::tr("当前已知的全部节点")))
                      << r2r::cli::tr("（最多 ") << timeout_s << "s）...\n" << std::flush;
        auto resp = client.send_command(dcmd);
        if (json_mode) print_json(resp); else print_barrier_response(resp);
        return resp.success ? 0 : 1;
    } else if (cmd == "shutdown") {
        DaemonCommand dcmd;
        dcmd.command = "shutdown";
        dcmd.params = json::object();
        int rc = send_print(dcmd);
        running = false;
        return rc;
    } else {
        std::cout << "Unknown command: " << cmd << std::endl;
        std::cout << "Type 'help' for available commands." << std::endl;
        return 1;
    }
}

std::optional<int> try_native_command(const std::vector<std::string>& args);


static int interaction_token_command(const std::vector<std::string>& args, bool json_mode) {
    try {
        if(args.size()!=4 || args[0]!="token" || args[2]!="--config")
            throw std::runtime_error("Usage: r2r_cli interaction token <principal> --config <gateway.json> [--json]");
        std::ifstream config_file(args[3]);
        if(!config_file)throw std::runtime_error("cannot read gateway config");
        const auto config=nlohmann::json::parse(config_file);
        const auto& principal=args[1];
        bool declared=false;
        for(const auto& client:config.value("clients",nlohmann::json::array()))if(client==principal)declared=true;
        if(config.value("client_token_env",nlohmann::json::object()).contains(principal))declared=true;
        if(!declared)throw std::runtime_error("unknown interaction principal");
        std::string state;
        if(config.contains("state_path"))state=config.at("state_path").get<std::string>();
        else {
            const char* xdg=std::getenv("XDG_STATE_HOME"); const char* home=std::getenv("HOME");
            if(xdg && *xdg)state=xdg;
            else if(home && *home)state=std::string(home)+"/.local/state";
            else throw std::runtime_error("cannot determine gateway state directory");
            state+="/r2r/interaction.sqlite3";
        }
        if(state==":memory:")throw std::runtime_error("CLI token lookup requires persistent gateway state");
        if(std::filesystem::path(state).is_relative())
            state=(std::filesystem::absolute(args[3]).parent_path()/state).string();
        const int fd=::open((state+".tokens.json").c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        if(fd<0)throw std::runtime_error("cannot read interaction token file; start gateway first as the same local user");
        struct stat info{};
        if(fstat(fd,&info)!=0 || !S_ISREG(info.st_mode) || info.st_uid!=geteuid() || (info.st_mode&0077) || info.st_nlink!=1 || info.st_size>65536) {
            ::close(fd);throw std::runtime_error("interaction token file must be an owner-only regular file (0600)");
        }
        std::string raw;char buffer[4096];ssize_t size;
        while((size=::read(fd,buffer,sizeof(buffer)))>0) {
            raw.append(buffer,static_cast<size_t>(size));
            if(raw.size()>65536)break;
        }
        ::close(fd);
        if(size<0 || raw.size()>65536)throw std::runtime_error("cannot read bounded interaction token file");
        const auto data=nlohmann::json::parse(raw);
        if(data.value("schema_version","")!="r2r.interaction.tokens.v1")throw std::runtime_error("invalid token file version");
        const auto token=data.at("tokens").at(principal).get<std::string>();
        if(token.size()<24 || token.size()>1024 || std::any_of(token.begin(),token.end(),[](unsigned char c){return c<=32 || c>=127;}))
            throw std::runtime_error("invalid interaction token");
        if(json_mode)std::cout<<nlohmann::json{{"principal",principal},{"token",token}}.dump()<<'\n';
        else std::cout<<token<<'\n';
        return 0;
    } catch(const std::exception&) {
        // Do not echo credential-bearing parser input or malformed token values.
        std::cerr<<"Interaction token lookup failed. Use: r2r_cli interaction token <principal> --config <gateway.json> [--json]. "
                   "Start the gateway first and check the principal, state path, file owner and 0600 permissions.\n";
        return 1;
    }
}

int main(int argc, char** argv) {
    // Runtime library selection may exec the binary again. Preserve argv until
    // that completes so an explicit --locale survives the restart.
    try {
        if (r2r::core::PackagedRuntime::prepare_libraries(argc, argv)) return 0;
    } catch (const std::exception& e) {
        std::cerr << "Runtime library selection failed: " << e.what() << '\n';
        return 2;
    }
    try {
        r2r::cli::initialize_locale(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\n";
        return 2;
    }

    // Report closed connections through EPIPE instead of terminating on SIGPIPE.
    signal(SIGPIPE, SIG_IGN);

    // Keep diagnostics on stderr so --json stdout remains parseable.
    spdlog::set_default_logger(spdlog::stderr_color_mt("r2r_cli"));
    spdlog::set_level(spdlog::level::warn);
    try {
        if (auto root = r2r::core::PackagedRuntime::locate_root()) {
            if (::setenv("R2R_ROOT", root->c_str(), 1) != 0)
                throw std::runtime_error("Cannot set R2R_ROOT");
        }
    } catch (const std::exception& e) {
        std::cerr << "Runtime path lookup failed: " << e.what() << "\n";
        return 2;
    }


    // Collects parameters, stripping off the global option --socket / --url / --json. The rest commands + to its parameters.
    //
    // Connect backend selection (default WebSocket, easily debugging across the machine):
    //   No --socket → WebSocket, default ws://127.0.0.1:30928
    //   --url ws://HOST:PORT → WebSocket, covering host+port (horizon daemon)
    //   --socket PATH → Forced removal machine unix socket (force_unix)
    std::string socket_path = "/tmp/r2r_daemon.sock";
    std::string ws_host = "127.0.0.1";
    int ws_port = 30928;
    bool force_unix = false;
    bool explicit_url = false;
    bool json_mode = false;
    std::string explicit_token;  // --token Visible Local Rights token
    std::vector<std::string> rest;

    // ws://host:port (or raw host:port / host) is analysed and ws_host/ws_port is filled in.
    auto parse_url = [&](const std::string& url) {
        std::string s = url;
        auto scheme = s.find("://");
        if (scheme != std::string::npos) s = s.substr(scheme + 3);
        auto colon = s.rfind(':');
        if (colon != std::string::npos) {
            ws_host = s.substr(0, colon);
            try { ws_port = std::stoi(s.substr(colon + 1)); } catch (...) {}
        } else if (!s.empty()) {
            ws_host = s;
        }
    };

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--json") {
            json_mode = true;
        } else if (a == "--socket") {
            if (i + 1 < argc) socket_path = argv[++i];
            force_unix = true;
        } else if (a.rfind("--socket=", 0) == 0) {
            socket_path = a.substr(9);
            force_unix = true;
        } else if (a == "--url") {
            explicit_url = true;
            if (i + 1 < argc) parse_url(argv[++i]);
        } else if (a.rfind("--url=", 0) == 0) {
            explicit_url = true;
            parse_url(a.substr(6));
        } else if (a == "--token") {
            if (i + 1 < argc) explicit_token = argv[++i];
        } else if (a.rfind("--token=", 0) == 0) {
            explicit_token = a.substr(8);
        } else {
            rest.push_back(a);
        }
    }
    // Determines that the local token (--token > Environment > token file with socket path) is not injected.
    // Only the unix backend transmits socket_path; the --url remote scenario socket_path is meaningless, depending on the --token/ environment.
    load_local_token(explicit_token, (force_unix || !explicit_url) ? socket_path : std::string());

    if (auto native = try_native_command(rest)) return *native;

    // Factories: --socket explicitly assigns to unix, otherwise the default WebSocket.
    auto make_client = [&]() -> std::unique_ptr<IDaemonClient> {
        if (force_unix) {
            return std::make_unique<UnixSocketClient>(socket_path);
        }
        return make_websocket_client(ws_host, ws_port);
    };
    // A human can read description to connect the target for the error hint.
    auto conn_desc = [&]() -> std::string {
        return force_unix ? ("unix socket " + socket_path)
                          : ("ws://" + ws_host + ":" + std::to_string(ws_port));
    };

    // Visible help: Not even daemon, print help and exit. help is pure local information and should not depend on daemon.
    // Note: ** cannot ** takes rest.empty() and enters it - no parameters are ** into interactive REPL** (see header notes to the document).
    // Bottom REPL entrance) , where rest.empty() was erroneously inserted, resulting in `r2r_cli` having no arguments but help
    // I can't get into the REPL (regression, fixed).
    if (!rest.empty() && (rest[0] == "help" || rest[0] == "-h" || rest[0] == "--help" || rest[0] == "?")) {
        print_help();
        return 0;
    }

    if (!rest.empty() && rest[0] == "interaction") {
        return interaction_token_command(std::vector<std::string>(rest.begin()+1,rest.end()),json_mode);
    }

    // lint sub-order: Dissociate from daemon at all.
    if (!rest.empty() && rest[0] == "lint") {
        std::vector<std::string> lint_args(rest.begin() + 1, rest.end());
        if (json_mode) lint_args.push_back("--json");
        return run_lint(lint_args);
    }

    // Offline command dispatch; no Daemon connection is required.
    if (!rest.empty() && rest[0] == "new") {
        std::vector<std::string> scaffold_args(rest.begin() + 1, rest.end());
        return run_scaffold(scaffold_args);
    }

    // Offline command dispatch; no Daemon connection is required.
    if (!rest.empty() && rest[0] == "edit") {
        std::vector<std::string> edit_args(rest.begin() + 1, rest.end());
        return run_edit(edit_args);
    }

    // project Sub-Code: create/edit/export/import/run is a purely local file operation, not even a daemon.
    // In this stream first; however, load/reload/current is to release to the socket path together with daemon (run-to-reload /).
    if (!rest.empty() && rest[0] == "project") {
        std::string sub = rest.size() > 1 ? rest[1] : "";
        bool daemon_sub = (sub == "load" || sub == "reload" || sub == "current");
        if (!daemon_sub) {
            std::vector<std::string> project_args(rest.begin() + 1, rest.end());
            return run_project(project_args);
        }
        // load/reload/current: The one-time socket path below, which is not in this diversion, is ordered by handle_line.
    }

    // env Sub-Order Family (venv Environmental Management): Pure local file operation, not even daemon, diverts first.
    if (!rest.empty() && rest[0] == "env") {
        std::vector<std::string> env_args(rest.begin() + 1, rest.end());
        return run_env(env_args);
    }

    // pack / install (original package distribution archive and installation): Pure local file operation, not even daemon, divert first.
    if (!rest.empty() && rest[0] == "pack") {
        std::vector<std::string> pack_args(rest.begin() + 1, rest.end());
        return run_pack(pack_args);
    }
    if (!rest.empty() && rest[0] == "install") {
        std::vector<std::string> install_args(rest.begin() + 1, rest.end());
        return run_install(install_args);
    }
    // msg sub-command: See / for port data type (.msg), purely local, not even daemon.
    if (!rest.empty() && rest[0] == "msg") {
        std::vector<std::string> msg_args(rest.begin() + 1, rest.end());
        return run_msg(msg_args);
    }
    // secret sub-command: cluster_secret of the reading and writing project config, a purely local file operation, not even daemon.
    if (!rest.empty() && rest[0] == "secret") {
        std::vector<std::string> secret_args(rest.begin() + 1, rest.end());
        return run_secret(secret_args);
    }

    // Offline command dispatch; no Daemon connection is required.
    if (!rest.empty() && rest[0] == "doctor") {
        std::vector<std::string> doctor_args(rest.begin() + 1, rest.end());
        if (json_mode) doctor_args.push_back("--json");
        return run_doctor(doctor_args);
    }

    // One-time command mode: There are non-optional parameters → connect, send one, exit.
    if (!rest.empty()) {
        auto client = make_client();
        if (!client->connect()) {
            std::cerr << "Failed to connect to daemon at " << conn_desc()
                      << ". Is r2r_daemon running?\n"
                      << r2r::cli::tr("  - WebSocket 端口来自 daemon config 的 network.vis.port\n")
                      << r2r::cli::tr("  - 指定端点: r2r --url ws://HOST:PORT <命令>\n")
                      << r2r::cli::tr("  - 或走本机 unix socket: r2r --socket /tmp/xxx.sock <命令>")
                      << std::endl;
            return 2;
        }
        // Puts the command + parameter back in a line and hands it to the same distribution logic as REPL.
        std::string line;
        for (size_t i = 0; i < rest.size(); ++i) {
            if (i) line += " ";
            if ((rest[0] == "workflow" || rest[0] == "device") && i > 0) {
                std::ostringstream quoted; quoted << std::quoted(rest[i]); line += quoted.str();
            } else line += rest[i];
        }
        bool running = true;  // One-time mode ignored
        int rc = handle_line(*client, line, json_mode, running);
        client->disconnect();
        return rc;
    }

    // - Interactive REPL mode -
    std::cout << "\n"
              << "========================================\n"
              << "  R2R CLI v1.1\n"
              << "  Connecting to daemon...\n"
              << "========================================\n"
              << std::endl;

    auto client = make_client();
    if (!client->connect()) {
        std::cerr << "Failed to connect to daemon at " << conn_desc()
                  << ". Is r2r_daemon running?" << std::endl;
        std::cerr << r2r::cli::tr("  指定端点: r2r --url ws://HOST:PORT   或走 unix: r2r --socket /tmp/xxx.sock")
                  << std::endl;
        return 1;
    }

    rl_attempted_completion_function = cli_completion;
    // Space-only break words: the default break-word contains : / @, etc., which crushes transfer's <uuid:@/path> parameters.
    // The text that led to the completion was only the last part, the start error. REPL command and
    // Parameters are separated by spaces, so the word sever is the smoothest (document name / path contains : @ / and is no longer cut).
    rl_completer_word_break_characters = const_cast<char*>(" \t\n");
    rl_bind_key('\t', rl_complete);
    g_repl_client = client.get();   // A remote directory query to complete tab (for the duration of REPL only)

    std::cout << "Connected (" << conn_desc() << ")! Type 'help' for available commands.\n" << std::endl;

    bool running = true;
    while (running) {
        char* input_raw = readline("r2r> ");
        if (!input_raw) {
            std::cout << "\nGoodbye!" << std::endl;
            break;
        }
        std::string line(input_raw);
        if (!line.empty()) {
            add_history(input_raw);
        }
        free(input_raw);

        if (line.empty()) continue;
        handle_line(*client, line, json_mode, running);
    }

    g_repl_client = nullptr;   // client is about to analyze.
    client->disconnect();
    return 0;
}
