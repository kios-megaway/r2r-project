#include "r2r/core/crypto.hpp"

#include <cstring>
#include <stdexcept>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

namespace r2r::core::crypto {

namespace {

// Large-end / reads the u32, frame for kid. No htonl to pull into <arpa/inet.h>, to write on site.
void put_u32_be(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>(v & 0xFF));
}

uint32_t get_u32_be(const unsigned char* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

const char kMagic[4] = {'R', '2', 'R', 'E'};
// Frame Fixed Part Length :magic(4)+ver(1)+kid(4)+nonce(12)+tag(16)=37


}  // namespace

std::string hkdf_sha256(const std::string& ikm, const std::string& salt,
                        const std::string& info, size_t outlen) {
    // Extract: PRK = HMAC-SHA256(salt, ikm)
    unsigned char prk[EVP_MAX_MD_SIZE];
    unsigned int prk_len = 0;
    HMAC(EVP_sha256(), salt.data(), static_cast<int>(salt.size()),
         reinterpret_cast<const unsigned char*>(ikm.data()), ikm.size(), prk, &prk_len);

    // Expand: Only < = 32B, single round T(1) = HMAC (PRK, information → 0x01) is sufficient (SHA256 output 32B).
    if (outlen > 32) throw std::runtime_error("hkdf_sha256: outlen>32 not supported");
    std::string t_input = info;
    t_input.push_back(static_cast<char>(0x01));
    unsigned char okm[EVP_MAX_MD_SIZE];
    unsigned int okm_len = 0;
    HMAC(EVP_sha256(), prk, prk_len,
         reinterpret_cast<const unsigned char*>(t_input.data()), t_input.size(), okm, &okm_len);

    return std::string(reinterpret_cast<char*>(okm), outlen);
}

std::string derive_kek(const std::string& cluster_secret) {
    // The fixed salt/info: and cluster_secret nodes are the same as KEK. info indicates the use , for cross-purpose collision protection.
    return hkdf_sha256(cluster_secret, "r2r-kek-salt-v1", "r2r-key-wrap", kKeyLen);
}

Sealed gcm_seal(const std::string& key, const std::string& plaintext, const std::string& aad) {
    if (key.size() != kKeyLen) throw std::runtime_error("gcm_seal: bad key length");

    Sealed out;
    out.nonce.resize(kNonceLen);
    if (RAND_bytes(reinterpret_cast<unsigned char*>(out.nonce.data()), kNonceLen) != 1)
        throw std::runtime_error("gcm_seal: RAND_bytes failed");

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) throw std::runtime_error("gcm_seal: ctx alloc failed");

    // RAII is going to release ctx, or leak if any of :'s steps fail.
    struct CtxGuard {
        EVP_CIPHER_CTX* c;
        ~CtxGuard() { if (c) EVP_CIPHER_CTX_free(c); }
    } guard{ctx};

    if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1)
        throw std::runtime_error("gcm_seal: EncryptInit failed");
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, kNonceLen, nullptr) != 1)
        throw std::runtime_error("gcm_seal: set ivlen failed");
    if (EVP_EncryptInit_ex(ctx, nullptr, nullptr,
                           reinterpret_cast<const unsigned char*>(key.data()),
                           reinterpret_cast<const unsigned char*>(out.nonce.data())) != 1)
        throw std::runtime_error("gcm_seal: key/iv init failed");

    int len = 0;
    if (!aad.empty()) {
        if (EVP_EncryptUpdate(ctx, nullptr, &len,
                              reinterpret_cast<const unsigned char*>(aad.data()),
                              static_cast<int>(aad.size())) != 1)
            throw std::runtime_error("gcm_seal: aad update failed");
    }

    out.ciphertext.resize(plaintext.size());
    if (!plaintext.empty()) {
        if (EVP_EncryptUpdate(ctx,
                              reinterpret_cast<unsigned char*>(out.ciphertext.data()), &len,
                              reinterpret_cast<const unsigned char*>(plaintext.data()),
                              static_cast<int>(plaintext.size())) != 1)
            throw std::runtime_error("gcm_seal: encrypt update failed");
    }
    int final_len = 0;
    if (EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(out.ciphertext.data()) + len,
                            &final_len) != 1)
        throw std::runtime_error("gcm_seal: encrypt final failed");

    out.tag.resize(kTagLen);
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, kTagLen,
                            reinterpret_cast<unsigned char*>(out.tag.data())) != 1)
        throw std::runtime_error("gcm_seal: get tag failed");

    return out;
}

std::optional<std::string> gcm_open(const std::string& key, const std::string& nonce,
                                    const std::string& ciphertext, const std::string& tag,
                                    const std::string& aad) {
    if (key.size() != kKeyLen || nonce.size() != kNonceLen || tag.size() != kTagLen)
        return std::nullopt;

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return std::nullopt;
    struct CtxGuard {
        EVP_CIPHER_CTX* c;
        ~CtxGuard() { if (c) EVP_CIPHER_CTX_free(c); }
    } guard{ctx};

    if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1)
        return std::nullopt;
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, kNonceLen, nullptr) != 1)
        return std::nullopt;
    if (EVP_DecryptInit_ex(ctx, nullptr, nullptr,
                           reinterpret_cast<const unsigned char*>(key.data()),
                           reinterpret_cast<const unsigned char*>(nonce.data())) != 1)
        return std::nullopt;

    int len = 0;
    if (!aad.empty()) {
        if (EVP_DecryptUpdate(ctx, nullptr, &len,
                              reinterpret_cast<const unsigned char*>(aad.data()),
                              static_cast<int>(aad.size())) != 1)
            return std::nullopt;
    }

    std::string plaintext;
    plaintext.resize(ciphertext.size());
    if (!ciphertext.empty()) {
        if (EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(plaintext.data()), &len,
                              reinterpret_cast<const unsigned char*>(ciphertext.data()),
                              static_cast<int>(ciphertext.size())) != 1)
            return std::nullopt;
    }

    // Sets the expected tag, and then Final to authenticate. Tag does not match →Final returns non-one → returns Nullopt.
    if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kTagLen,
                            const_cast<char*>(tag.data())) != 1)
        return std::nullopt;
    int final_len = 0;
    if (EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(plaintext.data()) + len,
                            &final_len) != 1)
        return std::nullopt;  // Could not close temporary folder: %s

    return plaintext;
}

// The encryption framework -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --

bool is_encrypted_frame(std::string_view data) {
    if (data.size() < kFrameHeaderLen) return false;
    return std::memcmp(data.data(), kMagic, 4) == 0 &&
           static_cast<uint8_t>(data[4]) == kFrameVersion;
}

std::string pack_frame(uint32_t kid, const std::string& key, const std::string& plaintext) {
    if (key.size() != kKeyLen) throw std::runtime_error("pack_frame: bad key length");

    // kid, as aad:, writes in the frame that , is tied to the tag, protection middleman to change the kid inducement with the wrong key.
    std::string aad;
    put_u32_be(aad, kid);
    Sealed s = gcm_seal(key, plaintext, aad);

    std::string frame;
    frame.reserve(kFrameHeaderLen + s.ciphertext.size());
    frame.append(kMagic, 4);
    frame.push_back(static_cast<char>(kFrameVersion));
    put_u32_be(frame, kid);
    frame.append(s.nonce);
    frame.append(s.tag);
    frame.append(s.ciphertext);
    return frame;
}

std::optional<uint32_t> peek_frame_kid(const std::string& frame) {
    if (!is_encrypted_frame(frame)) return std::nullopt;
    return get_u32_be(reinterpret_cast<const unsigned char*>(frame.data()) + 5);
}

std::optional<std::string> unpack_frame(const std::string& key, const std::string& frame) {
    if (!is_encrypted_frame(frame)) return std::nullopt;

    const char* p = frame.data();
    uint32_t kid = get_u32_be(reinterpret_cast<const unsigned char*>(p) + 5);
    std::string nonce(p + 9, kNonceLen);
    std::string tag(p + 9 + kNonceLen, kTagLen);
    std::string ciphertext(p + kFrameHeaderLen, frame.size() - kFrameHeaderLen);

    std::string aad;
    put_u32_be(aad, kid);
    return gcm_open(key, nonce, ciphertext, tag, aad);
}

}  // namespace r2r::core::crypto
