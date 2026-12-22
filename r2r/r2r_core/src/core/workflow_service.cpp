#include <r2r/core/workflow_service.hpp>
#include <chrono>
#include <spdlog/spdlog.h>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;
namespace r2r::core {
namespace {
constexpr size_t max_frame = 2 * 1048576;
void wait_fd(int fd, short events, std::chrono::steady_clock::time_point deadline) {
    for (;;) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) throw std::runtime_error("workflow service RPC timed out; query the original run before retrying");
        pollfd p{fd, events, 0};
        int rc = poll(&p, 1, static_cast<int>(remaining));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || !(p.revents & events)) throw std::runtime_error("workflow service connection lost; actions may require reconciliation");
        return;
    }
}
}
WorkflowServiceProcess::~WorkflowServiceProcess() { stop(); }
void WorkflowServiceProcess::start(const std::string& config, const std::string& python, const std::string& root) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (pid_ > 0) throw std::runtime_error("workflow service already started");
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) throw std::runtime_error("workflow socketpair failed");
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pair[1], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pair[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, pair[0]);
    posix_spawn_file_actions_addclose(&actions, pair[1]);
    std::vector<std::string> args{python, "-c", "import runpy,sys;sys.path.insert(0,sys.argv.pop(1));runpy.run_module('workflow.service',run_name='__main__')", root, "--config", config};
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    int rc = posix_spawnp(&pid_, python.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(pair[1]);
    if (rc != 0) { close(pair[0]); pid_ = -1; throw std::runtime_error("cannot start workflow Python interpreter"); }
    fd_ = pair[0];
    fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL) | O_NONBLOCK);
    try {
        auto ready = exchange(nullptr);
        if (!ready.value("success", false) || !ready.at("data").value("ready", false))
            throw std::runtime_error("workflow service startup rejected: " + ready.dump());
        healthy_ = true;
    } catch (...) { close(fd_); fd_ = -1; throw; }
}
nlohmann::json WorkflowServiceProcess::exchange(const nlohmann::json& message) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    if (!message.is_null()) {
        auto data = message.dump() + '\n';
        if (data.size() > max_frame) throw std::runtime_error("workflow RPC message exceeds 2 MiB");
        size_t offset = 0;
        while (offset < data.size()) {
            wait_fd(fd_, POLLOUT, deadline);
            auto count = send(fd_, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
            if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (count <= 0) throw std::runtime_error("workflow service request delivery is uncertain");
            offset += count;
        }
    }
    std::string reply;
    char buffer[8192];
    while (reply.empty() || reply.back() != '\n') {
        wait_fd(fd_, POLLIN, deadline);
        auto count = recv(fd_, buffer, sizeof(buffer), 0);
        if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (count <= 0) throw std::runtime_error("workflow service response lost");
        reply.append(buffer, count);
        if (reply.size() > max_frame) throw std::runtime_error("workflow RPC response exceeds 2 MiB");
    }
    return nlohmann::json::parse(reply);
}
nlohmann::json WorkflowServiceProcess::request(const std::string& method, const nlohmann::json& params) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (!healthy_) throw std::runtime_error("workflow service unavailable; restart daemon and reconcile unresolved actions");
    nlohmann::json reply;
    try { reply = exchange({{"schema_version", "r2r.workflow.rpc.v1"}, {"method", method}, {"params", params}}); }
    catch (...) { healthy_ = false; throw; }
    if (!reply.value("success", false)) throw std::runtime_error(reply.value("error", "workflow request rejected"));
    return reply.at("data");
}
void WorkflowServiceProcess::stop() {
    std::lock_guard<std::mutex> guard(mutex_);
    if (healthy_) {
        try {
            auto reply = exchange({{"schema_version", "r2r.workflow.rpc.v1"}, {"method", "shutdown"}, {"params", nlohmann::json::object()}});
            if (reply.value("success", false) && !reply.at("data").at("unresolved").empty())
                spdlog::warn("[Workflow] Unresolved actions retained on shutdown: {}", reply.at("data").at("unresolved").dump());
        } catch (const std::exception& e) {
            spdlog::warn("[Workflow] Shutdown acknowledgement unknown: {}", e.what());
        }
    }
    healthy_ = false;
    if (fd_ >= 0) { close(fd_); fd_ = -1; }
    if (pid_ <= 0) return;
    for (int attempt = 0; attempt < 40; ++attempt) {
        int status;
        auto rc = waitpid(pid_, &status, WNOHANG);
        if (rc == pid_ || (rc < 0 && errno == ECHILD)) { pid_ = -1; return; }
        if (attempt == 20) kill(pid_, SIGTERM);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    kill(pid_, SIGKILL);
    while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
    pid_ = -1;
}
}
