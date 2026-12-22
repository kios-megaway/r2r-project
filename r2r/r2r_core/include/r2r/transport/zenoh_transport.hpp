#pragma once

#include "r2r/types.hpp"
#include "r2r/core/r2r_context.hpp"
#include "r2r/core/primitives.hpp"
#include "r2r/transport/blob_transfer.hpp"
#include "r2r/transport/link_metrics.hpp"
#include <condition_variable>
#include "r2r/transport/file_transfer_registry.hpp"

#include "r2r/core/bounded_executor.hpp"
#include <zenoh.hxx>
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>
#include <thread>
#include <atomic>
#include <mutex>
#include <functional>
#include <vector>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <chrono>

namespace r2r::transport {

class ZenohTransport {
public:
    // The fourth parameter is blob as it is called. It wasn't in your signature, so...
    // TransportManager can only empty vector - Cross-Node blob for prim_handler_
    // It's broken here (and silent, the caller can't detect it).
    using RpcHandler = std::function<r2r::core::ExecutionResult(
        const std::string&, const std::string&, const std::string&,
        const std::vector<r2r::Blob>&)>;
    using StreamCallback = std::function<void(const std::string& topic, std::string_view data)>;
    using SignalCallback = std::function<void(const std::string& uuid, bool success, const std::string& src)>;
    // The original log byline (probe command): worker sent the log frame by r2r/task/log/**.
    // The resolution of the original (JSON) is referred to the daemon and forwarded to CLI.
    using LogCallback = std::function<void(const nlohmann::json& log_entry)>;

    ZenohTransport(const std::string& mode,
                               const std::vector<std::string>& endpoints,
                               const std::string& listen_ip,
                               const std::string& local_uuid,
                               int bidding_window_ms,
                               std::shared_ptr<r2r::core::R2RContext> ctx,
                               int listen_port = 7447,
                               const std::vector<std::string>& listen_endpoints = {},
                               const TransportConfig& options = {});
    ~ZenohTransport();

    void start();
    void stop();

    // --- L1 ---
    void update_local_state(const ResourceStatus& res, const Pose3D& pose);
    std::vector<PeerInfo> get_peers() const;
    nlohmann::json network_status() const;
    bool probe_peer(const std::string& target_uuid);
    void probe_stale_peers(int64_t stale_ms);

    // --- L2 ---
    void publish_stream(const std::string& topic, const std::vector<uint8_t>& data);
    void subscribe_stream(const std::string& topic, StreamCallback cb);
    struct StreamSample { bool received=false, truncated=false;size_t original_size=0;std::vector<uint8_t> data; };
    StreamSample capture_stream(const std::string& topic,int timeout_ms,size_t max_bytes);
    bool capture_blob(const std::string& key, int timeout_ms, std::string& data);
    std::shared_ptr<void> tap_stream(const std::string& topic, std::function<void(std::string_view)> callback);
    void unsubscribe_stream(const std::string& topic);

    // --- L3 ---
    void register_rpc_handler(RpcHandler handler);

    /**
     * Launching remote RPC, carrying blob
     *
     * blob Transfer Not with Requestee: First push to the swath, then send RPC with only metadata envelopes
     * (See blob_transfer.hpp's justification for "sender push instead of receiver pull" - pulls
     * The Zenoh return thread creates a embedded barrier to get.
     * blobs is fully consistent with the format on the space-time line and prior to the change, and the old nodes are not affected.
     */
    r2r::core::ExecutionResult call_remote_rpc(const std::string& target_uuid,
                                              const std::string& prim,
                                              const std::string& params,
                                              const std::vector<r2r::Blob>& blobs = {});

    /**
     * One block, get, retrieve the original response.
     *
     * The fraction response is a binary frame, not a JSON, so it is not possible to repeat the success determination of blocking_get.
     * Open this method for use by TransportManager.
     */
    bool blocking_get_payload(const std::string& selector, const std::string& payload,
                             uint64_t timeout_ms, std::string& reply_out);

    // DAG result blobs use the same checked shard fetch as RPC return blobs.
    bool fetch_return_blobs(const std::string& owner_uuid, const std::vector<BlobMeta>& metas,
                            std::vector<r2r::Blob>& out);

    // --- flow file transfer (transfer command, no limit, no memory) ---
    // Progress echo: Return to false means that the caller requests a suspension (e. g. CLI disconnect) and the transtask ceases.
    using FileProgressCallback = std::function<bool(uint64_t bytes_done, uint64_t total)>;
    // A remote path resolutioner (@/ spread + prevent ./ cross), injected by daemon (logical at daemon_main).
    using PathResolver = std::function<std::string(const std::string& path, std::string* err)>;
    void set_path_resolver(PathResolver r) { path_resolver_ = std::move(r); }

    /**
     * push: Push local file streaming to a remote end (launcher, running at a normal worker thread).
     * bounded windows pread/ push; bottom __file_open__/
     * __file_close__. Long-range recv files, contrasts to sha256, atom rename.
     * returns {access, message, bytes, share256}.
     */
    nlohmann::json stream_file_to(const std::string& target_uuid, const std::string& remote_path,
                                  bool force, const std::string& local_path,
                                  const FileProgressCallback& progress);

    /**
     * pull: From the remote stream to the local (launcher, running at the normal worker thread).
     * __file_open_(send) takes token+ size composing in __file_read_sequence/pwrite
     * Local temporary file + Incremental Hash → __file_close__ to take the remote Hashbi against the atomic rename.
     * returns {access, message, bytes, share256}.
     */
    nlohmann::json fetch_file_streaming(const std::string& target_uuid,
                                        const std::string& remote_path,
                                        const std::string& local_path, bool force,
                                        const FileProgressCallback& progress);

    /// Recursively lined remote directory (jumping sign link), returns {success, root, entries:[{rel_path,size,is_dir}]}.
    nlohmann::json list_remote_tree(const std::string& target_uuid,
                                    const std::string& remote_path);

    // --- Signal ---
    void broadcast_signal(const std::string& signal_uuid, bool success);
    void set_signal_callback(SignalCallback cb);
    void set_log_callback(LogCallback cb);

private:
    void heartbeat_loop();
    void link_monitor_loop();
    void record_transfer(const std::string& uuid, uint64_t bytes, double seconds,
                         const std::string& source = "transfer");
    int64_t link_freshness_ms() const;
    void on_heartbeat(const zenoh::Sample& sample);
    void on_rpc_query(const zenoh::Query& query);
    void on_signal(const zenoh::Sample& sample);
    void on_primitive_log(const zenoh::Sample& sample);

    /**
     * Receiver side: Take one and fall into the reserve area (inline __blob_push__)
     *
     * Write only temporary storage and do not trigger the origin schedule -- the real call is made by the subsequent metadata envelope
     * RPC initiates. The payload is a binary frame (see frame_shard_push), not a JSON, so it must be
     * Synchronising "%s"
     */
    bool handle_blob_shard_query(const zenoh::Query& query, const std::string& payload);

    /**
     * Response: Hand over a piece from the temporary storage area (inline __blob_fetch__)
     *
     * The direction of the return is the opposite of the entry, for the reasons given in the blob_transfer.hpp BlobOutbox comment:
     * The response is generated in this Zenoh internal circuit, if the fraction is pushed here to the caller
     * This is the embedded blocking of get. So the answerer only saves and calls back.
     */
    bool handle_blob_fetch_query(const zenoh::Query& query, const std::string& payload);

    /**
     * Response: Responding to blob requests (inline language __blob_request__) during the deployment of cross-node tasks
     *
     * For scenario: Step A implements output blob at node 1, step B at node 2 relies on A.
     * Node 2 initiates this request to Node 1 when local no-A blob is found.
     */
    bool handle_blob_request_query(const zenoh::Query& query, const std::string& payload);


    /**
     * Send side: Push blob one by one to the temporary storage area of the target node and return metadata
     *
     * Repeats the queryable (inline original __blob_push__), without opening the channel: queryable
     * As stated at node startup, there is no "subscribe to unbuilt" window -- that's not necessary
     * The reason for pub/sub is that one piece of blob is not available as a whole.
     *
     * Any push failure is a failure as a whole: the caller gives the wrongs as a result, rather than sending out a cross-reference forever.
     * Incompetent RPC.
     */
    bool push_blobs_to(const std::string& target_uuid, const std::vector<r2r::Blob>& blobs,
                       std::vector<BlobMeta>& metas_out, std::string* error_out);

    /// One-time blocking of get, only concern for success (as determined by JSON's success field)
    bool blocking_get(const std::string& selector, const std::string& payload,
                      uint64_t timeout_ms);

    // --- Flowed file transfer to the handler (both running within the Zenoh internal circuit, only doing local IO + reply,
    //     Never start blocking get, so don't trigger get's dead lock) ---
    void reply_file_json(const zenoh::Query& query, const nlohmann::json& value);
    void handle_file_open_query(const zenoh::Query& query, const std::string& payload);
    void handle_file_chunk_query(const zenoh::Query& query, const std::string& payload);
    void handle_file_read_query(const zenoh::Query& query, const std::string& payload);
    void handle_file_close_query(const zenoh::Query& query, const std::string& payload);
    void handle_list_tree_query(const zenoh::Query& query, const std::string& payload);

    // Load encrypted entry.
    // encrypt_out: encrypt=on and if it holds a valid session key, seal it into a encryption frame (crypto::pack_frame);
    //   Otherwise return as it is (unencrypted / has not yet received the key downgrade specification, with greyscale). All RPC/signal/
    //   stream/log's senders adjust it before put/reply/set_value.
    // decrypt_in: If the data received is encrypted (crypto::is_encrypted_frame), the key to the kid is used.
    //   Unable to unlock empty strings (discard); non-encrypted frame returns as it is (compatible with used / nodes).
    // Heart beats with __key_request_ keep explicit, without going through these two functions.
    std::string encrypt_out(const std::string& plaintext);
    // returns {ok, plaintext}. ok=false indicates that it is a encryption frame that cannot be unsolved (no key / authentication failed) and discards the caller.
    bool decrypt_in(const std::string& data, std::string& out);

private:
    std::string local_uuid_;
    std::string local_ip_;
    int bidding_window_ms_; // Add ] save configuration to [
    std::shared_ptr<r2r::core::R2RContext> context_;

    std::unique_ptr<zenoh::Session> session_;
    std::unique_ptr<zenoh::Publisher> heartbeat_pub_;
    std::unique_ptr<zenoh::Subscriber> heartbeat_sub_;

    TransportConfig network_options_;
    std::string mode_;
    std::vector<std::string> connect_endpoints_, listen_endpoints_;
    std::thread heartbeat_thread_, link_monitor_thread_;
    std::mutex monitor_mutex_;
    std::condition_variable monitor_changed_;
    std::atomic<bool> running_{false};

    struct PeerEntry {
        PeerInfo info;
        LinkMetrics metrics;
        bool link_probe_supported = false;
        std::chrono::steady_clock::time_point last_seen;
        bool name_conflict_warned = false;  // The name of the robot repeats the name of the machine.
    };
    mutable std::mutex peers_mutex_;
    std::mutex probe_mutex_;
    std::map<std::string, PeerEntry> peers_;

    ResourceStatus local_res_;
    Pose3D local_pose_;
    std::mutex state_mutex_;

    std::mutex subs_mutex_;
    std::map<std::string, std::unique_ptr<zenoh::Subscriber>> stream_subs_;

    std::unique_ptr<zenoh::Queryable> rpc_queryable_;
    RpcHandler rpc_handler_;
    // Separate user/control queues: slow user code cannot starve heartbeats or bids.
    std::unique_ptr<r2r::core::BoundedExecutor> user_rpc_executor_;
    std::unique_ptr<r2r::core::BoundedExecutor> control_rpc_executor_;
    std::unique_ptr<r2r::core::BoundedExecutor> data_rpc_executor_;
    void enqueue_rpc_query(const zenoh::Query& query);

    // Blob Request Processor: Responding to __blob_request_Quest
    using BlobRequestHandler = std::function<std::vector<r2r::Blob>(const std::string&, const std::string&)>;
    BlobRequestHandler blob_request_handler_;

public:
    void set_blob_request_handler(BlobRequestHandler handler) { blob_request_handler_ = std::move(handler); }

private:
    // TTL and the total amount ceiling: The sender may have dropped half.
    // Or a subsequent RPC never comes, or a failed end will eat up the memory.
    BlobStagingArea blob_staging_;

    // blob id's single-module number. Atom's: multiple scheduling threads may be combined with the launch of RPC with blob,
    // Two blob in the same microsecond separate from it.
    std::atomic<uint64_t> blob_seq_{0};

    // Return direction: Respondents store blob to remove. unique_ptr because it uses local_uuid_
    // Constructs, and the order of initialization of the members is not easily dependent, and is built in a construction function.
    std::unique_ptr<BlobOutbox> blob_outbox_;

    // The process state of the flow file transfer (to which open/chunk/read/close has been transferred). It is also constructed
    // Function built (to generate token with local_uuid_).
    std::unique_ptr<FileTransferRegistry> file_registry_;
    // A remote path resolutioner (@/ + anti-crossing), injected by daemon; when not injected, the open was turned down.
    PathResolver path_resolver_;

    std::unique_ptr<zenoh::Publisher> signal_pub_;
    std::unique_ptr<zenoh::Subscriber> signal_sub_;
    SignalCallback signal_callback_;
    std::unique_ptr<zenoh::Subscriber> log_sub_;
    LogCallback log_callback_;
};

} // namespace r2r::transport
