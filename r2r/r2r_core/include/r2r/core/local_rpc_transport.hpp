#pragma once
#include <memory>
#include <string>
#include <string_view>
#include <nlohmann/json.hpp>

namespace r2r::core {
class LocalRpcConnection {
public:
    ~LocalRpcConnection();
    bool reply(std::string_view payload);
private:
    struct State;
    std::unique_ptr<State> state_;
    explicit LocalRpcConnection(int fd);
    friend class LocalRpcServer;
    friend class LocalRpcClient;
};
struct LocalRpcMessage {
    std::shared_ptr<LocalRpcConnection> connection;
    std::string nonce,payload;
};
class LocalRpcServer {
public:
    LocalRpcServer();
    ~LocalRpcServer();
    bool available() const;
    nlohmann::json address() const;
    bool receive(int timeout_ms,LocalRpcMessage& message);
    void wake() noexcept;
private:
    struct State;std::unique_ptr<State> state_;
};
class LocalRpcClient {
public:
    LocalRpcClient();
    ~LocalRpcClient();
    // A false result with transmitted=true has an uncertain remote outcome.
    bool exchange(const nlohmann::json& address,const std::string& nonce,std::string_view payload,
                  int timeout_ms,std::string& reply,bool& transmitted,std::string& error);
private:
    struct State;std::unique_ptr<State> state_;
};
} // namespace r2r::core
