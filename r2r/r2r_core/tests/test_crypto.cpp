// crypto module module testing: AES-256-GCM seals / unseals, HKDF-KEK, encryption frames.
// In the absence of root grabs, this is a direct proof that "flows are indeed encrypted": it is asserted that the secret != expressly,
// Wrong key unsolved, tampered with by GCM tag.
#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "r2r/core/crypto.hpp"

using namespace r2r::core;

TEST_CASE("gcm seal/open round-trips", "[crypto]") {
    std::string key(crypto::kKeyLen, '\x01');
    std::string plaintext = "R2R dispatch payload: run marker on node_b";

    auto sealed = crypto::gcm_seal(key, plaintext);
    // The secret is different from the express (really encrypted) and the nonce/tag length corresponds to the GCM.
    REQUIRE(sealed.ciphertext != plaintext);
    REQUIRE(sealed.nonce.size() == crypto::kNonceLen);
    REQUIRE(sealed.tag.size() == crypto::kTagLen);

    auto opened = crypto::gcm_open(key, sealed.nonce, sealed.ciphertext, sealed.tag);
    REQUIRE(opened.has_value());
    REQUIRE(*opened == plaintext);
}

TEST_CASE("gcm wrong key fails to decrypt", "[crypto]") {
    std::string key(crypto::kKeyLen, '\x01');
    std::string wrong(crypto::kKeyLen, '\x02');
    auto sealed = crypto::gcm_seal(key, "secret");
    // The error key GCM authentication failed nullopt (not to throw, not to return the message).
    REQUIRE_FALSE(crypto::gcm_open(wrong, sealed.nonce, sealed.ciphertext, sealed.tag).has_value());
}

TEST_CASE("gcm detects tampering", "[crypto]") {
    std::string key(crypto::kKeyLen, '\x03');
    auto sealed = crypto::gcm_seal(key, "important message");
    // Motion of a secret section of the tag verification failed.
    if (!sealed.ciphertext.empty()) sealed.ciphertext[0] ^= 0xFF;
    REQUIRE_FALSE(crypto::gcm_open(key, sealed.nonce, sealed.ciphertext, sealed.tag).has_value());
}

TEST_CASE("KEK derivation is deterministic and secret-bound", "[crypto]") {
    // Same as cluster_secret; different from KEK.
    auto k1 = crypto::derive_kek("shared_secret_A");
    auto k2 = crypto::derive_kek("shared_secret_A");
    auto k3 = crypto::derive_kek("shared_secret_B");
    REQUIRE(k1 == k2);
    REQUIRE(k1 != k3);
    REQUIRE(k1.size() == crypto::kKeyLen);
}

TEST_CASE("encrypted frame pack/unpack with kid", "[crypto]") {
    std::string key(crypto::kKeyLen, '\x07');
    std::string plaintext = "{\"cmd\":\"__dispatch__\",\"sid\":\"abc\"}";
    uint32_t kid = 42;

    std::string frame = crypto::pack_frame(kid, key, plaintext);
    // It's an encrypted frame, can read kid, and has nothing to say about it.
    REQUIRE(crypto::is_encrypted_frame(frame));
    REQUIRE(crypto::peek_frame_kid(frame).value() == kid);
    REQUIRE(frame.find(plaintext) == std::string::npos);

    auto out = crypto::unpack_frame(key, frame);
    REQUIRE(out.has_value());
    REQUIRE(*out == plaintext);
}

TEST_CASE("plaintext is not mistaken for an encrypted frame", "[crypto]") {
    // decrypt_in's transmissible premise: the normal JSON / string is not miscalculated as an encryption frame.
    REQUIRE_FALSE(crypto::is_encrypted_frame("{\"success\":true}"));
    REQUIRE_FALSE(crypto::is_encrypted_frame(""));
    REQUIRE_FALSE(crypto::is_encrypted_frame("R2R"));  // Shorter than frame
    REQUIRE(crypto::peek_frame_kid("{\"x\":1}") == std::nullopt);
}

TEST_CASE("frame kid is authenticated (tampering kid breaks decryption)", "[crypto]") {
    std::string key(crypto::kKeyLen, '\x09');
    std::string frame = crypto::pack_frame(100, key, "payload");
    // kid changed 5..8 (magic4+ver1), changed aad → GCM authentication after changing kid.
    frame[5] ^= 0xFF;
    REQUIRE_FALSE(crypto::unpack_frame(key, frame).has_value());
}

#include "r2r/core/auth_manager.hpp"
#include <limits>
#include <thread>

TEST_CASE("RPC authentication binds binary body and selector and rejects replay", "[auth]") {
    AuthManager sender("test-secret",60), receiver("test-secret",60), wrong("different",60);
    const std::string selector="r2r/rpc/node/__file_chunk__", body("binary\0body",11);
    const auto wire=sender.seal_rpc(selector,"sender",body);
    std::string value, identity;
    REQUIRE_FALSE(receiver.open_rpc("r2r/rpc/other/__file_chunk__",wire,value,identity));
    auto tampered=wire;tampered.back()^=1;
    REQUIRE_FALSE(receiver.open_rpc(selector,tampered,value,identity));
    REQUIRE_FALSE(wrong.open_rpc(selector,wire,value,identity));
    REQUIRE(receiver.open_rpc(selector,wire,value,identity));
    REQUIRE(value==body);REQUIRE(identity=="sender");
    REQUIRE_FALSE(receiver.open_rpc(selector,wire,value,identity));
    REQUIRE(value.empty());REQUIRE(identity.empty());
    REQUIRE_FALSE(receiver.open_rpc(selector,body,value,identity));
    for(const auto& malformed:std::vector<std::string>{"R2RA1",std::string("R2RA1\xff\xff\xff\xff",9)})
        REQUIRE_FALSE(receiver.open_rpc(selector,malformed,value,identity));
    REQUIRE(receiver.open_rpc(selector,sender.seal_rpc(selector,"sender",body),value,identity));
}

TEST_CASE("RPC replay windows allow sustained traffic and bounded reordering", "[auth]") {
    AuthManager sender("test-secret", 60), receiver("test-secret", 60);
    const std::string selector = "r2r/rpc/node/__file_chunk__";
    std::string output, identity;
    std::vector<std::string> frames;
    for (int i = 0; i < 4098; ++i) frames.push_back(sender.seal_rpc(selector, "sender", "payload"));
    REQUIRE(receiver.open_rpc(selector, frames.back(), output, identity));
    REQUIRE(receiver.open_rpc(selector, frames[2], output, identity));
    REQUIRE_FALSE(receiver.open_rpc(selector, frames[2], output, identity));
    REQUIRE_FALSE(receiver.open_rpc(selector, frames[1], output, identity));
    bool admitted = true;
    for (int i = 0; i < 70000; ++i) {
        if (!receiver.open_rpc(selector, sender.seal_rpc(selector, "sender", "payload"), output, identity)) {
            admitted = false;
            break;
        }
    }
    REQUIRE(admitted);
    REQUIRE_FALSE(receiver.open_rpc(selector, frames.back(), output, identity));
    AuthManager restarted("test-secret", 60);
    REQUIRE(receiver.open_rpc(selector, restarted.seal_rpc(selector, "sender", "new epoch"), output, identity));
    REQUIRE(output == "new epoch");
}

TEST_CASE("Bootstrap timestamp bounds reject integer extremes", "[auth]") {
    AuthManager manager("test-secret", 60);
    for (const auto timestamp : {std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()}) {
        REQUIRE_FALSE(manager.login("sender", timestamp, manager.compute_signature("sender", timestamp)));
        REQUIRE_FALSE(manager.verify_signature("sender", timestamp, manager.compute_signature("sender", timestamp)));
    }
}

TEST_CASE("RPC sequences and replay admission are safe across transport workers", "[auth]") {
    AuthManager sender("test-secret", 60), receiver("test-secret", 60);
    const std::string selector = "r2r/rpc/node/work";
    std::atomic<bool> admitted{true};
    std::vector<std::thread> workers;
    for (int worker = 0; worker < 8; ++worker) {
        workers.emplace_back([&] {
            for (int i = 0; i < 100; ++i) {
                const auto wire = sender.seal_rpc(selector, "sender", "payload");
                std::string output, identity;
                if (!receiver.open_rpc(selector, wire, output, identity) || output != "payload" || identity != "sender")
                    admitted.store(false);
                if (receiver.open_rpc(selector, wire, output, identity)) admitted.store(false);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    REQUIRE(admitted.load());
}
