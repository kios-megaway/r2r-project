#pragma once

#include "r2r/types.hpp"
#include "r2r/core/r2r_context.hpp"
#include "r2r/core/primitives.hpp"
#include "r2r/transport/zenoh_transport.hpp"
#include "r2r/collab/collaboration_manager.hpp"
#include "r2r/transport/transport_layer.hpp"
#include "r2r.pb.h"

#include <memory>
#include <string>
#include <vector>
#include <functional>
#include <optional>
#include <map>
#include <mutex>
#include <thread>
#include <atomic>

namespace r2r::transport {

class TransportManager : public ITransportLayer {
public:
    using PrimHandler = std::function<r2r::core::ExecutionResult(const std::string&, const std::string&, const std::string&, const std::vector<r2r::Blob>&)>;
    using BidHandler = std::function<r2r::collab::BidResult(const r2r::collab::TaskRequest&, const std::string&)>;
    using ManifestProvider = std::function<std::string()>;
    using StreamHandler = std::function<void(const std::string& topic, const std::vector<uint8_t>& data)>;
    using PlanHandler = std::function<bool(const std::string&, const std::string&, const std::vector<r2r::proto::DistributedTaskUnit>&, const nlohmann::json&)>;
    using SessionStartHandler = std::function<bool(const std::string&, const std::string&)>;
    using TaskResultHandler = std::function<r2r::core::ExecutionResult(const nlohmann::json&, const std::string&)>;
    using SignalHandler = std::function<void(const std::string&, bool, const std::string&)>;
    using LogHandler = std::function<void(const nlohmann::json&)>;
    using BlobRequestHandler = std::function<std::vector<r2r::Blob>(const std::string&, const std::string&)>;
    // File Transfer (transfer command): the receiving side returns the result JSON by moving the remote path + force + reconfigured blob;
    // Column Directory: Returns the entry JSON to a remote path (for CLI remote tab completion). Both are triggered when this node is called.
    using RecvFileHandler = std::function<nlohmann::json(const std::string& path, bool force, const r2r::Blob& blob)>;
    using ListDirHandler = std::function<nlohmann::json(const std::string& path)>;
    // pull: This node is inserted out of _blob as a path-reading file, returning to JSON (success/message).
    using SendFileHandler = std::function<nlohmann::json(const std::string& path, r2r::Blob& out_blob)>;

    // [Modify] Update constructor to accept bidding_window_ms
    TransportManager(const TransportConfig& config, int bidding_window_ms, int grpc_port_ignored, std::shared_ptr<r2r::core::R2RContext> context);
    ~TransportManager();

    void start() override;
    void stop() override;

    void set_rpc_handlers(PrimHandler ph, BidHandler bh, ManifestProvider mh);
    void set_memory_handler(std::function<nlohmann::json(const nlohmann::json&)> handler) { memory_handler_=std::move(handler); }
    void set_plan_handler(PlanHandler plh);
    void set_session_start_handler(SessionStartHandler handler);
    void set_task_result_handler(TaskResultHandler handler);
    void set_primitive_package_handler(std::function<r2r::core::ExecutionResult(const nlohmann::json&)> handler);
    void set_resource_snapshot_handler(std::function<nlohmann::json(const nlohmann::json&)> handler);
    bool start_session(const std::string& target_uuid, const std::string& session_id);
    void set_stream_handler(StreamHandler sh);
    // Single owner, session-scoped control snapshot subscriptions (not image data).
    void publish_stream(const std::string& topic,const std::vector<uint8_t>& data) { zenoh_layer_->publish_stream(topic,data); }
    void subscribe_control_snapshot(const std::string& topic, std::function<void(std::string_view)> handler);
    ZenohTransport::StreamSample capture_stream(const std::string& topic,int timeout_ms,size_t max_bytes) {
        return zenoh_layer_->capture_stream(topic,timeout_ms,max_bytes);
    }
    bool capture_blob(const std::string& key, int timeout_ms, std::string& data) { return zenoh_layer_->capture_blob(key, timeout_ms, data); }
    std::shared_ptr<void> tap_stream(const std::string& topic, std::function<void(std::string_view)> callback) {
        return zenoh_layer_->tap_stream(topic, std::move(callback));
    }
    void unsubscribe_control_snapshot(const std::string& topic);
    void subscribe_task_control(const std::string& topic, std::function<void(const std::string&, std::string_view)> handler);
    void publish_task_control(const std::string& topic, const nlohmann::json& data);

    void set_signal_handler(SignalHandler sh);
    void set_log_handler(LogHandler lh);
    void set_blob_request_handler(BlobRequestHandler handler);
    void set_recv_file_handler(RecvFileHandler h);
    void set_list_dir_handler(ListDirHandler h);
    void set_send_file_handler(SendFileHandler h);

    // (b) Portable seal: push a blob as a file to a remote uuid (leave the __recv_file__ RPC + blob fraction);
    // Column remote directory (go __list_dir__ RPC). Returns the result of a remote return JSON (failed success=false).
    nlohmann::json send_file_to(const std::string& target_uuid, const std::string& remote_path,
                                bool force, const r2r::Blob& blob);
    nlohmann::json list_remote_dir(const std::string& target_uuid, const std::string& remote_path);
    // pull: A file pulling remote_path from a remote end (go __send_file__ RPC, the document is retrieved by returning blob back in the chain of return).
    // returns {success, message}; out_blob fills back the file bytes when successful.
    nlohmann::json fetch_file_from(const std::string& target_uuid, const std::string& remote_path,
                                   r2r::Blob& out_blob);

    // --- flow file transfer (no caps, no memory): A thin envelope is forwarded to ZenohTransport ---
    // Progress is returned to false = caller for suspension.
    using FileProgressCallback = ZenohTransport::FileProgressCallback;
    // Remote Path Resolutionr (@/ + anti-crossing), injected by daemon for use by open/list_tree on the side.
    using PathResolver = ZenohTransport::PathResolver;
    void set_path_resolver(PathResolver r);

    nlohmann::json stream_file_to(const std::string& target_uuid, const std::string& remote_path,
                                  bool force, const std::string& local_path,
                                  const FileProgressCallback& progress);
    nlohmann::json fetch_file_streaming(const std::string& target_uuid,
                                        const std::string& remote_path,
                                        const std::string& local_path, bool force,
                                        const FileProgressCallback& progress);
    nlohmann::json list_remote_tree(const std::string& target_uuid,
                                    const std::string& remote_path);

    void set_silent_threshold(double threshold) { silent_threshold_ = threshold; }

    // ITransportLayer Overrides
    void broadcast_state(const ResourceStatus& res, const Pose3D& pose, const Vector3& vel) override;

    std::optional<r2r::collab::BidResult> request_bid(const std::string& target_uuid, const r2r::collab::TaskRequest& req) override;

    std::optional<std::string> get_remote_manifest(const std::string& target_uuid) override;

    r2r::core::ExecutionResult call_remote_primitive(const std::string& target_uuid,
                                                     const std::string& prim,
                                                     const std::string& params,
                                                     const std::string& requester_uid,
                                                     const std::vector<r2r::Blob>& input_blobs = {}) override;

    bool dispatch_plan(const std::string& target_uuid,
                       const std::string& session_id,
                       const std::string& scheduler_uid,
                       const std::vector<r2r::proto::DistributedTaskUnit>& units,
                       const nlohmann::json& step_map = nlohmann::json::object()) override;

    // - CA Key System (Custodian side) - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    // CA Key: send __key_request__ (signed with HMAC), CA back to the encirclement key,
    // Local KeyManager unsealed holding. Successfully returned the received key_id, failed to return the 0.
    uint32_t request_key_from_ca(const std::string& ca_uuid);
    // Validate whether the target node holds the current valid cluster key: __key_verify__ challenge, or not.
    // The target calculates the HMAC response with its session key and is recalculated locally with the kid key.
    // returns {ok, key_id, error}.
    struct KeyVerifyResult {
        bool ok = false;
        uint32_t key_id = 0;
        std::string error;
    };
    KeyVerifyResult verify_node_key(const std::string& target_uuid);

    void broadcast_signal(const std::string& signal_uuid, bool success) override;

    /**
     * @brief cluster time sync results for individual peer
     */
    struct TimeSyncPeerResult {
        std::string uuid;
        bool success = false;
        std::string error;         // Reasons for failure (relevant at success=false)
        int64_t rtt_us = 0;        // Delays in detection and return
        int64_t correction_us = 0; // Sending Corrected Incremental
        int64_t before_diff_us = 0;// Time difference before correction to this node
    };

    /**
     * @brief [ LAN-Sync ] Aligns all peer in the cluster against this node clock
     *
     * Do not contact any external time sources. This applies to the most common deployment pattern: robotic clusters are in a local area network (LAN).
     * Without an offline, the task just needs nodes** timetamps consistent** - STSA bid, distribution barrier,
     * The time series of signals depends on relative consistency, not absolute accuracy.
     *
     * The only difference with sync_cluster_time_online is the baseline source: this is the current clock at this node.
     * This is where NTP is calibrated first. The distribution mechanism is identical.
     *
     * This node remains in its own state: it is already a benchmark, does not need correction and will not be marked as NTP authority
     * (It did not ask any external time sources and claimed that authority would mislead subsequent soft calibration).
     *
     * @param results results per peer (including cause of failure)
     * @return successfully issued peer numbers
     */
    size_t sync_cluster_time_local(std::vector<TimeSyncPeerResult>* results);

    /**
     * @brief [ Online Synchronize ] This node first calibrates NTP and then corrects it to all peer.
     *
     * Why does the sponsor calculate the correct amount instead of letting each peer ask NTP itself?
     * ------------------------------------------------------
     * Most of the nodes in the robot cluster don't have a net; and N's every node gets a little bit different from N.
     * The results (the respective networks vibrating differently) are not consistent within the clusters. So here's a jump:
     * The sponsor is the only external time entry.
     *
     * @param server NTP server
     * @param timeout_ms NTP Request Timeout
     * @param results results per peer (including cause of failure)
     * @return This node the NTP synchronized offsets (ms); local NTP failed with nullopt.
     *         At this point, ** won't send any corrections to ** -- it's better not to move than to have no basis.
     *         Time is being pushed to the whole cluster (that would magnify "one node" to "all nodes."
     *         It also undermines the relative agreement that was built on soft heartbeats.
     */
    std::optional<int64_t> sync_cluster_time_online(const std::string& server,
                                                    int timeout_ms,
                                                    std::vector<TimeSyncPeerResult>* results);

    size_t connect_stream(const std::string& topic) override;
    void close_stream(size_t conn_id) override;
    void send_stream_data(size_t conn_id, const std::string& topic, const std::vector<uint8_t>& data) override;

    std::vector<PeerInfo> get_peers() const override;
    nlohmann::json network_status() const { return zenoh_layer_->network_status(); }
    bool probe_peer(const std::string& target_uuid) {
        return zenoh_layer_ ? zenoh_layer_->probe_peer(target_uuid) : false;
    }
    void probe_stale_peers(int64_t stale_ms) {
        if (zenoh_layer_) zenoh_layer_->probe_stale_peers(stale_ms);
    }

    /**
     * @brief requests blob data for a specific step to a remote node
     *
     * Planting scenario for cross-node tasks: blob, which relies on the step output of another node for the steps implemented at this node.
     *
     * @param target_uuid Target Node UUID (holder of blob)
     * @param session_id Job Session ID
     * @param step_id StepID
     * @returnblob list; returning empty vectors when request failed or data is not available at a remote end
     */
    std::vector<r2r::Blob> request_step_blobs(const std::string& target_uuid,
                                              const std::string& session_id,
                                              const std::string& step_id);

    std::vector<r2r::Blob> request_step_blobs_with_retry(const std::string& target_uuid,
                                                          const std::string& session_id,
                                                          const std::string& step_id,
                                                          int max_retries = 3);

private:
    std::function<nlohmann::json(const nlohmann::json&)> memory_handler_;
    /**
     * @brief sends to all peer the correction based on this node clock.
     *
     * Local area network synchronized with online: the difference between the two is only where the baseline comes from (local clocks/)
     * The NTP calibration first) is identical to the process. Pull out to avoid two drifts -
     * There should be only one place where detection, RTT estimates, incremental calculations are prone to error.
     */
    size_t fanout_corrections(std::vector<TimeSyncPeerResult>* results);

    /**
     * @brief Base64 decoded auxiliary function
     */
    std::vector<uint8_t> base64_decode(const std::string& encoded_string);

    /**
     * @brief Calculating SHA256 Sum
     * @return hexadecimal string (64 characters)
     */
    std::string compute_sha256(const uint8_t* data, size_t len);

    /**
     * @brief validates the sum of blob
     */
    bool verify_blob_checksum(const r2r::Blob& blob);

    // Blob Cache Structure
    struct CachedBlob {
        std::vector<r2r::Blob> blobs;
        uint64_t timestamp_us;
        size_t access_count;
    };

    std::map<std::string, CachedBlob> blob_cache_;
    std::mutex blob_cache_mutex_;
    size_t max_cache_size_ = 100 * 1024 * 1024; // 100MB
    uint64_t cache_ttl_us_ = 60 * 1000 * 1000; // 60 sec

    /**
     * @brief fetch blob from cache
     */
    std::optional<std::vector<r2r::Blob>> get_cached_blobs(const std::string& key);

    /**
     * @brief places blob in cache
     */
    void put_cached_blobs(const std::string& key, const std::vector<r2r::Blob>& blobs);

    /**
     * @brief Cleans up expired and oversize caches
     */
    void evict_blob_cache();

    /**
     * @brief clears the cache of specified sessions
     */
    void clear_session_cache(const std::string& session_id);

    std::shared_ptr<r2r::core::R2RContext> context_;
    std::string local_uid_;

    PrimHandler prim_handler_;
    BidHandler bid_handler_;
    ManifestProvider manifest_provider_;
    PlanHandler plan_handler_;
    // Held across handler invocation: scheduler destruction waits for in-flight
    // start RPCs before clearing the callback that captures its raw `this`.
    std::mutex session_start_mutex_;
    SessionStartHandler session_start_handler_;
    std::mutex task_result_mutex_;
    TaskResultHandler task_result_handler_;
    std::mutex primitive_package_mutex_;
    std::function<r2r::core::ExecutionResult(const nlohmann::json&)> primitive_package_handler_;
    std::mutex resource_snapshot_mutex_;
    std::function<nlohmann::json(const nlohmann::json&)> resource_snapshot_handler_;
    StreamHandler stream_handler_;
    SignalHandler signal_handler_;
    LogHandler log_handler_;
    BlobRequestHandler blob_request_handler_;
    RecvFileHandler recv_file_handler_;
    ListDirHandler list_dir_handler_;
    SendFileHandler send_file_handler_;

    std::unique_ptr<ZenohTransport> zenoh_layer_;
    double silent_threshold_ = 0.0001;

    std::mutex stream_mutex_;
    size_t next_stream_id_ = 1;
    std::map<size_t, std::string> active_streams_;

    // - CA Key system: node side key path -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
    // Why does a single thread instead of a key in a heartbeat?
    // And the heartbeat back running on the Zenoh internal thread, embedded in a barrier to the get will die locks (with recorded blob back to pull traps).
    // So the heart rate is only recorded as "the found CA uuid + and its kid" and this thread is given the required key on the normal thread.
    void key_sync_loop();
    std::thread key_sync_thread_;
    std::atomic<bool> key_sync_running_{false};
};

} // namespace r2r::transport
