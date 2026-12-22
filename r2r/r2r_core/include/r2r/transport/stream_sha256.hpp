#pragma once

#include <openssl/evp.h>
#include <cstddef>
#include <cstdint>
#include <string>

namespace r2r::transport {

/**
 * Incremental SHA256: Feeding with the byte stream, passing by calculations, once at the end of finalize.
 *
 * Why don't you use the one-time compute_sha256/envpkg:sha256_file:
 * Stream file transfer does not read the entire file into memory, nor does it want to reread the disk for the count of Hashi.
 * Release the EVP_DigestUpdate to the end of pread, the receiver to the same end of pwrite
 * The algorithm is the same as the envpkg::sha256_file (cli_env_pkg.cpp:85).
 * A lowercase summary of hex for the same input output.
 *
 * It is not possible to copy (possess EVP_MD_CTX* naked resources) and move. finalize should not be followed by update.
 */
class StreamSha256 {
public:
    StreamSha256() {
        ctx_ = EVP_MD_CTX_new();
        if (ctx_ && EVP_DigestInit_ex(ctx_, EVP_sha256(), nullptr) != 1) {
            EVP_MD_CTX_free(ctx_);
            ctx_ = nullptr;
        }
    }

    ~StreamSha256() {
        if (ctx_) EVP_MD_CTX_free(ctx_);
    }

    StreamSha256(const StreamSha256&) = delete;
    StreamSha256& operator=(const StreamSha256&) = delete;

    StreamSha256(StreamSha256&& other) noexcept : ctx_(other.ctx_) {
        other.ctx_ = nullptr;
    }
    StreamSha256& operator=(StreamSha256&& other) noexcept {
        if (this != &other) {
            if (ctx_) EVP_MD_CTX_free(ctx_);
            ctx_ = other.ctx_;
            other.ctx_ = nullptr;
        }
        return *this;
    }

    /// Whether or not the construction is successful (false when OpenSSL distribution/initialization failed)
    bool valid() const { return ctx_ != nullptr; }

    /// Feed a byte. Len=0 is a valid empty operation.
    void update(const void* data, size_t len) {
        if (ctx_ && len > 0) EVP_DigestUpdate(ctx_, data, len);
    }

    /**
     * End and return lowercase hex summary. Failed to return empty string.
     * ctx has been called by final and should no longer be update (this category is not reset).
     */
    std::string finalize() {
        if (!ctx_) return "";
        unsigned char md[EVP_MAX_MD_SIZE];
        unsigned int md_len = 0;
        if (EVP_DigestFinal_ex(ctx_, md, &md_len) != 1) return "";
        static const char* hex = "0123456789abcdef";
        std::string out;
        out.reserve(md_len * 2);
        for (unsigned int i = 0; i < md_len; ++i) {
            out.push_back(hex[md[i] >> 4]);
            out.push_back(hex[md[i] & 0xF]);
        }
        return out;
    }

private:
    EVP_MD_CTX* ctx_ = nullptr;
};

} // namespace r2r::transport
