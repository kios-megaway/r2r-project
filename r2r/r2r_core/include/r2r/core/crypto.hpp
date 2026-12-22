#pragma once

// Cluster Encryption Original: AES-256-GCM encapsulating / unsealed + HKDF-SHA256 key derivative + encryption frame format.
//
// Pure OpenSSL, no other project dependent , can be tested in separate units. The design goal is to get KeyManager and transfer layers
// Only here is the function , does not use EVP to write GCM to ( to create IV length /tag, and there is a silent error ).
//
// ( does not mix , with key_manager.hpp):
//   1) KEK envelope session key :gcm_seal/open directly uses ,plaintext as 32B session key.
//   2) payload encrypts :pack_frame/parse_frame with kid, business walking encryption frames.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace r2r::core::crypto {

// GCM constant. nonce 12B is the recommended GCM value ;tag 16B is the full authentication label.
constexpr size_t kNonceLen = 12;
constexpr size_t kTagLen = 16;
constexpr size_t kKeyLen = 32;  // AES-256

// HKDF-SHA256(RFC 5869). Handwritten extract+expand instead of EVP_KDF -- the latter in OpenSSL
// The API is unstable.
// expand only has one round. Returns outlen bytes.
std::string hkdf_sha256(const std::string& ikm, const std::string& salt,
                        const std::string& info, size_t outlen = kKeyLen);

// KEK( key encryption key ) from a cluster shared key. Fixed salt/info, with cluster_secret
// Node produces the same session key used by KEK, to seal /'s unsealed CA.
std::string derive_kek(const std::string& cluster_secret);

// Encapsulate the result of the :nonce + secret + tag. All three are sent to the other side with the message.
struct Sealed {
    std::string nonce;       // kNonceLen bytes
    std::string ciphertext;  // It's the same as the express term.
    std::string tag;         // kTagLen bytes
};

// AES-256-GCM encryption. key must be kKeyLen byte. nonce creates (RAND_bytes) at random inside.
// aad( additional authentication data , can be used for ) participation in tag calculations without encryption - to bind metadata such as kid.
// Failed (key length wrong /OpenSSL wrong ) throw std::runtime_error.
Sealed gcm_seal(const std::string& key, const std::string& plaintext,
                const std::string& aad = "");

// AES-256-GCM Decrypt + Authentication. Tag Verification Failed (Cyclicalally Modified/ Malformed Key) returns Nullopt,
// Do not drop the anomaly - Decrypt failure is when the normal ( received another key encryption message from the ), caller to discard or retry the key accordingly.
std::optional<std::string> gcm_open(const std::string& key, const std::string& nonce,
                                    const std::string& ciphertext, const std::string& tag,
                                    const std::string& aad = "");

// Encryption frame format (carrying) -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
// Online layout of :[magic "R2RE"(4)][ver(1)=0x01][kid(4 BE)][nonce(12)][tag(16)][ciphertext...]
// kid's frame states that the recipients of ( will select ) as their key and that the aad( as GCM binds , against kid to be modified to ).
// magic allows the decryption portal to detect whether "this is an encryption frame" — a non-encrypted frame of ( that says the old node of JSON/ is ) as it is.

constexpr size_t kFrameHeaderLen = 4 + 1 + 4 + kNonceLen + kTagLen;
constexpr uint8_t kFrameVersion = 0x01;

// data is the encryption frame ( for this module output to check magic + version).
bool is_encrypted_frame(std::string_view data);

// key seals the plaintext into a encryption frame. kid writes a frame and makes aad. key must be kKeyLen byte.
std::string pack_frame(uint32_t kid, const std::string& key, const std::string& plaintext);

// Decrypts the encryption frame, removes the kid (for callers to press kid to find key). The unencrypted frame returns the nullapt.
std::optional<uint32_t> peek_frame_kid(const std::string& frame);

// Use the key to decipher a frame of encryption. Key addresses the kid of the frame (Peek_frame_kid before taking the key).
// Could not close temporary folder: %s
std::optional<std::string> unpack_frame(const std::string& key, const std::string& frame);

}  // namespace r2r::core::crypto
