#pragma once

// Cluster session key management. The two roles share a class, the behavior is divided by role:
//
//   CA   : Generates a / rotational cluster session key (session_key + monotonous key_id/epoch), response node
//          Key request. The current key + has the previous round of the ( rotation window , allows ) to be unsolved.
//   node : received multiple versions of {key_id -> session_key} from CA that hold , to decrypt the key to kid.
//
// Key uses see the crypto.hpp:KEK(cluster_secret-derived )-encaping the session_key-only ;.
// This type of key life cycle and search is only used for business traffic encryption.
// Specific AES-GCM to crypto::. Line secure (daemon multi-line access to ).

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace r2r::core {

class KeyManager {
public:
    // is_ca: is not a CA role in this node. cluster_secret is used to create a key ) for KEK( to unseal the /.
    KeyManager(bool is_ca, const std::string& cluster_secret);

    bool is_ca() const { return is_ca_; }

    // On the side of the CA -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
    // Generates a new session key ,key_id =, the previous + 1( from 1 to ). The old key keeps a window for rotation.
    // Returns the new key_id. Only CA meaningful (node calls are logically wrong , returns to 0).
    uint32_t issue_new_key();

    // Currently valid key_id(CA is used to broadcast heartbeats and encapsulate the ). No return 0 has been issued.
    uint32_t current_key_id() const;

    // The session key of a kid is packaged with KEK as a secure string (base64-in-JSON is assembled by a caller.
    // This returns the original bytes of {nonce,ct,tag} each hex). kid does not return nullopt.
    // For CA to respond to __key_request__.
    struct WrappedKey {
        uint32_t key_id;
        std::string nonce_hex;
        std::string ct_hex;
        std::string tag_hex;
    };
    std::optional<WrappedKey> wrap_key_for_delivery(uint32_t key_id) const;

    // On the side of Node -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
    // Received CA's distributed envelope key , unsealed with KEK and placed in a local multi-version table. Successfully returned true.
    // Unlocking failed (KEK does not match = cluster_secret with ) returning to false.
    bool install_wrapped_key(uint32_t key_id, const std::string& nonce_hex,
                             const std::string& ct_hex, const std::string& tag_hex);

    // _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _
    // Take the original 32B session key of a kid (for crypto: pack_frame/unpack_frame). No fullopt.
    std::optional<std::string> key_for(uint32_t key_id) const;

    // Do you have a valid key to (current_key_id in your hand )? node judges "Did I get the key?"
    bool has_valid_key() const;

    // All key_id( diagnostic / status demonstrations are held with ).
    std::string describe() const;

    // Sets the key file path and drops the disk immediately. Worker process (fork out, no KeyManager) when the load is encrypted
    // From this document read Session Key - daemon→worker Conduit is a strict semi-working , that cannot walk away from , with a key
    // You can rotate, stay in the primitive and no more conduit messages, so you can use the file (0600, with Machine_id Trust Model: Threat is
    // Net sniffing is not local 0600 disks. Keys automatically rewrites when changes (issue/intall). Empty path = no drops.
    void set_key_file(const std::string& path);

private:
    bool is_ca_;
    std::string kek_;  // crypto::derive_kek(cluster_secret) results ,32B
    std::string key_file_path_;
    void write_key_file_locked() const;  // Caller must hold mutex_

    mutable std::mutex mutex_;
    std::map<uint32_t, std::string> keys_;  // key_id -> 32B session_key
    uint32_t current_key_id_ = 0;

    // :CA side of the rotation window retains only the most recent N to delete the ( from the current ),. node side also prevents unlimited growth.
    static constexpr size_t kMaxKeptKeys = 3;
    void prune_locked();
};

}  // namespace r2r::core
