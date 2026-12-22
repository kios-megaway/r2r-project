#include "r2r/core/auth_manager.hpp"
#include <spdlog/spdlog.h>
#include <sstream>
#include <iomanip>
#include <cstring>

#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>  // CRYPTO_memcmp (continuous time comparison)
#include <nlohmann/json.hpp>
#include <memory>
#include <limits>

namespace r2r::core {

AuthManager::AuthManager(const std::string& secret, int ttl_seconds)
    : secret_(secret), ttl_seconds_(ttl_seconds), rpc_epoch_(generate_token_string().substr(0, 32)) {}

std::string AuthManager::compute_signature(const std::string& uuid, int64_t timestamp) {
    std::stringstream ss;
    ss << uuid << timestamp;
    std::string data = ss.str();

    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int len;

    HMAC(EVP_sha256(),
         secret_.c_str(), secret_.length(),
         reinterpret_cast<const unsigned char*>(data.c_str()), data.length(),
         hash, &len);

    std::stringstream hex_ss;
    hex_ss << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < len; ++i) {
        hex_ss << std::setw(2) << (int)hash[i];
    }
    return hex_ss.str();
}

std::string AuthManager::rpc_mac(std::string_view selector, std::string_view header, std::string_view payload) {
    std::unique_ptr<HMAC_CTX, decltype(&HMAC_CTX_free)> context(HMAC_CTX_new(), HMAC_CTX_free);
    if (!context || HMAC_Init_ex(context.get(), secret_.data(), static_cast<int>(secret_.size()), EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("RPC HMAC initialization failed");
    for (const auto part : {selector, header, payload}) {
        const auto length = std::to_string(part.size()) + ":";
        if (HMAC_Update(context.get(), reinterpret_cast<const unsigned char*>(length.data()), length.size()) != 1 ||
            HMAC_Update(context.get(), reinterpret_cast<const unsigned char*>(part.data()), part.size()) != 1)
            throw std::runtime_error("RPC HMAC update failed");
    }
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    if (HMAC_Final(context.get(), digest, &size) != 1)
        throw std::runtime_error("RPC HMAC finalization failed");
    static const char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(size * 2);
    for (unsigned int i = 0; i < size; ++i) {
        result += hex[digest[i] >> 4];
        result += hex[digest[i] & 15];
    }
    return result;
}

std::string AuthManager::seal_rpc(const std::string& selector, const std::string& uuid, const std::string& payload) {
    auto sequence = rpc_sequence_.load(std::memory_order_relaxed);
    for (;;) {
        if (sequence == std::numeric_limits<uint64_t>::max())
            throw std::runtime_error("RPC sequence exhausted");
        if (rpc_sequence_.compare_exchange_weak(sequence, sequence + 1, std::memory_order_relaxed)) break;
    }
    ++sequence;
    static const char hex[] = "0123456789abcdef";
    std::string nonce = rpc_epoch_ + std::string(16, '0');
    for (int shift = 60; shift >= 0; shift -= 4) nonce += hex[(sequence >> shift) & 15];
    nlohmann::json header = {{"uuid", uuid}, {"ts", std::time(nullptr)}, {"nonce", nonce}};
    header["sig"] = rpc_mac(selector, header.dump(), payload);
    const auto text = header.dump();
    const auto size = static_cast<uint32_t>(text.size());
    std::string frame;
    frame.reserve(9 + text.size() + payload.size());
    frame = "R2RA1";
    for (int shift = 24; shift >= 0; shift -= 8) frame.push_back(static_cast<char>(size >> shift));
    frame += text;
    frame += payload;
    return frame;
}

bool AuthManager::open_rpc(const std::string& selector, const std::string& frame, std::string& payload, std::string& sender) {
    payload.clear();
    sender.clear();
    try {
        if (frame.size() < 9 || frame.compare(0, 5, "R2RA1") != 0) return false;
        uint32_t length = 0;
        for (size_t i = 5; i < 9; ++i) length = (length << 8) | static_cast<unsigned char>(frame[i]);
        if (length == 0 || length > 4096 || length > frame.size() - 9) return false;
        auto header = nlohmann::json::parse(frame.substr(9, length));
        if (!header.is_object() || header.size() != 4 || !header.at("ts").is_number_integer()) return false;
        const auto uid = header.at("uuid").get<std::string>();
        const auto nonce = header.at("nonce").get<std::string>();
        const auto signature = header.at("sig").get<std::string>();
        const auto timestamp = header.at("ts").get<int64_t>();
        const auto now = static_cast<int64_t>(std::time(nullptr));
        if (uid.empty() || uid.size() > 512 || nonce.size() != 64 || signature.size() != 64 ||
            timestamp < now - 300 || timestamp > now + 300 || nonce.compare(32, 16, std::string(16, '0')) != 0) return false;
        uint64_t sequence = 0;
        for (size_t i = 0; i < nonce.size(); ++i) {
            const char digit = nonce[i];
            if (!((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f'))) return false;
            if (i >= 48) sequence = (sequence << 4) | static_cast<uint64_t>(digit <= '9' ? digit - '0' : digit - 'a' + 10);
        }
        if (sequence == 0) return false;
        header.erase("sig");
        const std::string_view body(frame.data() + 9 + length, frame.size() - 9 - length);
        const auto expected = rpc_mac(selector, header.dump(), body);
        if (CRYPTO_memcmp(expected.data(), signature.data(), expected.size()) != 0) return false;
        const auto key = uid + "/" + nonce.substr(0, 32);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (now >= rpc_gc_after_) {
                for (auto it = rpc_replay_.begin(); it != rpc_replay_.end();) {
                    if (it->second.expires < now) it = rpc_replay_.erase(it);
                    else ++it;
                }
                rpc_gc_after_ = now + 1;
            }
            auto it = rpc_replay_.find(key);
            if (it == rpc_replay_.end()) {
                if (rpc_replay_.size() >= 65536) return false;
                it = rpc_replay_.emplace(key, ReplayWindow{}).first;
            }
            auto& window = it->second;
            if (sequence > window.highest) {
                const auto delta = sequence - window.highest;
                if (delta >= window.seen.size()) window.seen.reset();
                else window.seen <<= static_cast<size_t>(delta);
                window.highest = sequence;
                window.seen.set(0);
            } else {
                const auto age = window.highest - sequence;
                if (age >= window.seen.size() || window.seen[static_cast<size_t>(age)]) return false;
                window.seen.set(static_cast<size_t>(age));
            }
            window.expires = now + 601;
        }
        payload.assign(body.data(), body.size());
        sender = uid;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::optional<std::string> AuthManager::login(const std::string& uuid, int64_t timestamp, const std::string& signature) {
    // 1. Time stamp check (5-minute window)
    std::time_t now = std::time(nullptr);
    if (timestamp < now - 300 || timestamp > now + 300) {
        spdlog::warn("[Auth] Login failed: Timestamp skew from {}", uuid);
        return std::nullopt;
    }

    // 2. Signature authentication
    std::string expected = compute_signature(uuid, timestamp);
    if (expected.size()!=signature.size() || CRYPTO_memcmp(expected.data(),signature.data(),expected.size())!=0) {
        spdlog::warn("[Auth] Login failed: Invalid signature from {}", uuid);
        return std::nullopt;
    }

    // 3. Generates strong random Token
    std::string token = generate_token_string();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        active_tokens_[token] = {uuid, now + ttl_seconds_};
    }

    spdlog::info("[Auth] Login success: {}", uuid);
    return token;
}

bool AuthManager::verify_signature(const std::string& uuid, int64_t timestamp, const std::string& signature) {
    // 1. Timetamp window (→300s): takes into account network clock deviations while limiting the re-opening window to 5 minutes.
    std::time_t now = std::time(nullptr);
    if (timestamp < now - 300 || timestamp > now + 300) {
        spdlog::warn("[Auth] Signature rejected: timestamp skew from {}", uuid);
        return false;
    }

    // The 2. constant time comparison, time-proof side channel. The length varies from direct failure (the CRYPTO_memcmp requirement, etc.).
    std::string expected = compute_signature(uuid, timestamp);
    if (expected.size() != signature.size()) {
        spdlog::warn("[Auth] Signature rejected: bad length from {}", uuid);
        return false;
    }
    if (CRYPTO_memcmp(expected.data(), signature.data(), expected.size()) != 0) {
        spdlog::warn("[Auth] Signature rejected: invalid signature from {}", uuid);
        return false;
    }
    return true;
}

bool AuthManager::verify_token(const std::string& token, std::string& out_requester_uid) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = active_tokens_.find(token);
    if (it == active_tokens_.end()) return false;

    if (std::time(nullptr) > it->second.expiry) {
        active_tokens_.erase(it);
        return false;
    }

    out_requester_uid = it->second.requester_uid;
    return true;
}

std::string AuthManager::generate_token_string() {
    unsigned char buffer[32]; // 256-bit randomness
    if (RAND_bytes(buffer, sizeof(buffer)) != 1) {
        throw std::runtime_error("OpenSSL RAND_bytes failed");
    }

    std::stringstream ss;
    ss << std::hex << std::setfill('0');
    for (int i = 0; i < 32; ++i) {
        ss << std::setw(2) << (int)buffer[i];
    }
    return ss.str();
}

} // namespace r2r::core
