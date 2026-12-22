#pragma once

#include <string>
#include <map>
#include <mutex>
#include <ctime>
#include <optional>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <string_view>
#include <unordered_map>

namespace r2r::core {

struct TokenInfo {
    std::string requester_uid;
    std::time_t expiry;
};

class AuthManager {
public:
    AuthManager(const std::string& secret, int ttl_seconds);

    // Bootstrap identity proof; ordinary authenticated RPC uses seal_rpc/open_rpc.
    std::string compute_signature(const std::string& uuid, int64_t timestamp);

    // Login processing: authenticate signature and issue Token
    std::optional<std::string> login(const std::string& uuid, int64_t timestamp, const std::string& signature);

    // Bootstrap identity proof with a timestamp window; not a replay-safe RPC envelope.
    bool verify_signature(const std::string& uuid, int64_t timestamp, const std::string& signature);

    std::string seal_rpc(const std::string& selector, const std::string& uuid, const std::string& payload);
    bool open_rpc(const std::string& selector, const std::string& frame, std::string& payload, std::string& sender);

    // Verify Token Validity
    bool verify_token(const std::string& token, std::string& out_requester_uid);

private:
    std::string generate_token_string();
    std::string rpc_mac(std::string_view selector, std::string_view header, std::string_view payload);
    struct ReplayWindow {
        uint64_t highest = 0;
        std::bitset<4096> seen;
        int64_t expires = 0;
    };

private:
    std::string secret_;
    int ttl_seconds_;

    std::mutex mutex_;
    std::map<std::string, TokenInfo> active_tokens_;
    std::string rpc_epoch_;
    std::atomic<uint64_t> rpc_sequence_{0};
    std::unordered_map<std::string, ReplayWindow> rpc_replay_;
    int64_t rpc_gc_after_ = 0;
};

} // namespace r2r::core
