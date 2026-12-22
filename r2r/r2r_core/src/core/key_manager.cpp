#include "r2r/core/key_manager.hpp"

#include "r2r/core/crypto.hpp"

#include <spdlog/spdlog.h>

#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <unistd.h>

#include <openssl/rand.h>

namespace r2r::core {

namespace {

std::string to_hex(const std::string& raw) {
    std::stringstream ss;
    ss << std::hex << std::setfill('0');
    for (unsigned char c : raw) ss << std::setw(2) << static_cast<int>(c);
    return ss.str();
}

std::optional<std::string> from_hex(const std::string& hex) {
    if (hex.size() % 2 != 0) return std::nullopt;
    std::string out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        auto nib = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return out;
}

}  // namespace

KeyManager::KeyManager(bool is_ca, const std::string& cluster_secret)
    : is_ca_(is_ca), kek_(crypto::derive_kek(cluster_secret)) {}

uint32_t KeyManager::issue_new_key() {
    if (!is_ca_) {
        spdlog::warn("[KeyManager] issue_new_key called on non-CA node — ignored");
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    uint32_t new_id = current_key_id_ + 1;

    std::string key;
    key.resize(crypto::kKeyLen);
    if (RAND_bytes(reinterpret_cast<unsigned char*>(key.data()), crypto::kKeyLen) != 1)
        throw std::runtime_error("KeyManager: RAND_bytes failed");

    keys_[new_id] = std::move(key);
    current_key_id_ = new_id;
    prune_locked();
    write_key_file_locked();  // Drop the disc for workker reading (including new windows after rotation)
    spdlog::info("[KeyManager] CA issued session key id={}", new_id);
    return new_id;
}

uint32_t KeyManager::current_key_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_key_id_;
}

std::optional<KeyManager::WrappedKey> KeyManager::wrap_key_for_delivery(uint32_t key_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = keys_.find(key_id);
    if (it == keys_.end()) return std::nullopt;

    // Covers the 32B session with KEK. kid binds the aad, with the id it claims.
    std::string aad;
    aad.push_back(static_cast<char>((key_id >> 24) & 0xFF));
    aad.push_back(static_cast<char>((key_id >> 16) & 0xFF));
    aad.push_back(static_cast<char>((key_id >> 8) & 0xFF));
    aad.push_back(static_cast<char>(key_id & 0xFF));

    crypto::Sealed s = crypto::gcm_seal(kek_, it->second, aad);
    WrappedKey w;
    w.key_id = key_id;
    w.nonce_hex = to_hex(s.nonce);
    w.ct_hex = to_hex(s.ciphertext);
    w.tag_hex = to_hex(s.tag);
    return w;
}

bool KeyManager::install_wrapped_key(uint32_t key_id, const std::string& nonce_hex,
                                     const std::string& ct_hex, const std::string& tag_hex) {
    auto nonce = from_hex(nonce_hex);
    auto ct = from_hex(ct_hex);
    auto tag = from_hex(tag_hex);
    if (!nonce || !ct || !tag) {
        spdlog::warn("[KeyManager] install: bad hex in wrapped key {}", key_id);
        return false;
    }

    std::string aad;
    aad.push_back(static_cast<char>((key_id >> 24) & 0xFF));
    aad.push_back(static_cast<char>((key_id >> 16) & 0xFF));
    aad.push_back(static_cast<char>((key_id >> 8) & 0xFF));
    aad.push_back(static_cast<char>(key_id & 0xFF));

    auto session_key = crypto::gcm_open(kek_, *nonce, *ct, *tag, aad);
    if (!session_key) {
        // KEK is not (cluster_secret inconsistent) or the seal is tampered with.
        spdlog::warn("[KeyManager] install: unwrap failed for key {} (wrong cluster_secret?)",
                     key_id);
        return false;
    }
    if (session_key->size() != crypto::kKeyLen) {
        spdlog::warn("[KeyManager] install: unwrapped key {} has bad length", key_id);
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    keys_[key_id] = std::move(*session_key);
    if (key_id > current_key_id_) current_key_id_ = key_id;
    prune_locked();
    write_key_file_locked();  // worker will not decrypt ) until worker reads ('s new key.
    spdlog::info("[KeyManager] node installed session key id={}", key_id);
    return true;
}

std::optional<std::string> KeyManager::key_for(uint32_t key_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = keys_.find(key_id);
    if (it == keys_.end()) return std::nullopt;
    return it->second;
}

bool KeyManager::has_valid_key() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_key_id_ != 0 && keys_.count(current_key_id_) > 0;
}

std::string KeyManager::describe() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::stringstream ss;
    ss << "current=" << current_key_id_ << " held=[";
    bool first = true;
    for (const auto& [id, _] : keys_) {
        if (!first) ss << ",";
        ss << id;
        first = false;
    }
    ss << "]";
    return ss.str();
}

void KeyManager::prune_locked() {
    // Keep only the recent kMaxKeptKeys (map in key_id ascending order, delete the smallest). The rotation window relies on this:
    // The old key left more than a few , to be rotated in the instant, and still the old ; could be removed from the limitless growth.
    while (keys_.size() > kMaxKeptKeys) {
        keys_.erase(keys_.begin());
    }
}

void KeyManager::set_key_file(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    key_file_path_ = path;
    if (!key_file_path_.empty()) write_key_file_locked();
}

void KeyManager::write_key_file_locked() const {
    if (key_file_path_.empty()) return;
    // Formats : for each line of "current=<kid>" or "<kid> <hexkey>". 0600, atoms write ( provisional document +rename).
    // worker reads the (worker_zenoh_bridge side ) on mtime cache.
    std::string tmp = key_file_path_ + ".tmp";
    // O_CREAT|O_TRUNC|O_WRONLY, 0600
    int fd = ::open(tmp.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0) {
        spdlog::warn("[KeyManager] cannot write key file {}: {}", tmp, std::strerror(errno));
        return;
    }
    std::string body = "current=" + std::to_string(current_key_id_) + "\n";
    for (const auto& [id, key] : keys_) {
        body += std::to_string(id) + " " + to_hex(key) + "\n";
    }
    ssize_t n = ::write(fd, body.data(), body.size());
    ::close(fd);
    if (n != static_cast<ssize_t>(body.size())) {
        spdlog::warn("[KeyManager] short write to key file {}", tmp);
        ::unlink(tmp.c_str());
        return;
    }
    if (::rename(tmp.c_str(), key_file_path_.c_str()) != 0) {
        spdlog::warn("[KeyManager] rename key file failed: {}", std::strerror(errno));
        ::unlink(tmp.c_str());
    }
}

}  // namespace r2r::core
