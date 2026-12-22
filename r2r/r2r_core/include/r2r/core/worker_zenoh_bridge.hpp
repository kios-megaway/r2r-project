#pragma once
#include "r2r/core/auth_manager.hpp"
#include "r2r/core/local_rpc_transport.hpp"

#include <chrono>
#include <atomic>
#include <optional>
#include <string_view>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <thread>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <zenoh.hxx>

#include "r2r/core/shm_ring_buffer.hpp"
#include "r2r/core/shm_signal_queue.hpp"

namespace r2r::core {

/**
 * Worker-owned bridge for Zenoh and same-node shared-memory streams.
 *
 * Create the singleton after fork so Zenoh state stays local to the Worker.
 * The class is independent of pybind11. Callbacks only update C++ buffers and
 * need no GIL; bindings release the GIL before blocking reads.
 *
 * Declarations select transport once. Later publish/read calls dispatch through
 * the established handle. stream_id corresponds to a task input or output port;
 * the bridge resolves it to a Zenoh topic or SHM segment. The Python module name
 * r2r_worker_zenoh is retained for compatibility.
 */
class WorkerZenohBridge {
public:
    /**
     * Stream transport selected at declaration time.
     *
     * ZENOH uses the Worker session; SHM uses a ring buffer on the same node.
     * Unknown values in legacy Python callers retain the Zenoh default.
     */
    enum class Transport { ZENOH, SHM };

    /** Parsing the transfer name of the configuration to an item; returning to ZENOH if unidentifiable */
    static Transport parse_transport(const std::string& name);

    /**
     * Optional parameters for declaring a flow
     *
     * Using structure rather than continuing position parameters: each of the two transtasks has its own knob.
     * And declare_* already has a error_out tail, and it's impossible to read it if you pile it down.
     */
    enum class OverflowPolicy { DropOldest, DropNewest, Latest };
    enum class CongestionControl { Drop, Block };

    struct StreamOptions {
        StreamOptions();
        Transport transport = Transport::ZENOH;
        CongestionControl congestion_control = CongestionControl::Drop;

        /// SHM round buffer data field bytes; 0 means ShmRingBuffer::kDefaultCapacity
        size_t shm_capacity = 0;

        /**
         * SHM Waiting limit when full
         *
         * Default value is deliberately small: Zenoh's put() is discarded rather than blocked during congestion, SHM side
         * If it waits indefinitely, slow consumers turn back to the subject of the primitive and drag down the rhythm of the permanent step.
         * Here's the time frame to drop and account for dropped, which matches the behaviour of the Zenoh.
         */
        int shm_write_timeout_ms = 100;

        // Zenoh receives double hard ceilings; closure restrictions through 0 are not allowed.
        // Default can be adjusted by R2R_STREAM_QUEUE_{MESSAGES,BYTES,POLICY}.
        size_t queue_max_messages = 256;
        size_t queue_max_bytes = 64 * 1024 * 1024;
        OverflowPolicy overflow_policy = OverflowPolicy::DropOldest;
        // Managed Zenoh streams: probe the actual data subscription before the
        // first application frame. Empty lists/ID preserve standalone pub/sub.
        std::vector<std::string> expected_consumers;
        std::string consumer_id;
        int ready_timeout_ms = 5000;
    };

    WorkerZenohBridge() = default;
    ~WorkerZenohBridge();

    WorkerZenohBridge(const WorkerZenohBridge&) = delete;
    WorkerZenohBridge& operator=(const WorkerZenohBridge&) = delete;

    /**
     * Open Zenoh Session
     *
     * Config_json 's normative structure (consistent with daemon_main.cpp output):
     * {
     *   "mode": "peer",
     *   "connect": { "endpoints": ["tcp/192.168.1.10:7447"] },
     *   "listen":  { "endpoints": [] }
     * }
     *
     * listen.endpoints should normally be an empty array: Daemon has occupied 7447.
     * Worker goes to bind again and the same port leads to failure to open the session.
     *
     * @param config_json Zenoh Configuration
     * @param error_out Reason for failure (optional)
     * @return success; double call back to true when it is open
     */
    bool open(const std::string& config_json, std::string* error_out = nullptr);

    bool is_open() const;

    /** Close session, release all publisher/subscriber */
    void close();

    /**
     * Release all step-owned streams before reusing this Worker.
     *
     * The Worker session stays alive. Individual unsubscribe operations use undeclare()
     * instead; this method closes every endpoint for the completed step.
     */
    void release_streams();
    /// Release per-step signal subscribers, pending signals and mapped queue handles.
    void release_signals();

    /**
     * Declaration Output Stream
     *
     * The same stream_id repeated declaration is considered a success (and so on), ** and does not change the defined mode of transtask ** -
     * The transtask is patterned at the time of the first declaration, and subsequent calls do not quietly replace an already used SHM stream with a Zenoh.
     *
     * opts.transport binds shared memory sessions when SHM is active (parts are extrapolated by topic, each end is separate)
     * Calculating the same name without consultation. The ** will fall back to Zenoh** and write down a warn:
     * The type of tunnel is compiled, and the environment (/dev/shm full, inadequate) is not necessarily the same.
     * It's better to slow down at this point than to cut the flow.
     */
    bool declare_publisher(const std::string& stream_id, const std::string& topic,
                           const StreamOptions& opts, std::string* error_out = nullptr);

    /**
     * Default to walk the Zenoh short form
     *
     * Use here to reload instead of `const StreamOptions& opts = {}` default parameters: embedded
     * The default member initializer is to wait until the outer class has been defined, so use → when default
     * GCC reports "could not convert brace-enclosed initializer list".
     */
    bool declare_publisher(const std::string& stream_id, const std::string& topic,
                           std::string* error_out = nullptr);

    /** Publish data to the specified output stream; assigning them to the specified transfer mode of the stream */
    bool publish(const std::string& stream_id, const char* data, size_t len,
                 std::string* error_out = nullptr);

    // Free topics declare lazily and reuse the current stream under its map lock.
    // Explicit declaration is immutable until the stream is undeclared.
    bool advertise_topic(const std::string& stream_id, const std::string& topic,
                         const std::string& congestion_control, std::string* error_out = nullptr);
    bool publish_topic(const std::string& stream_id, const std::string& topic,
                       const char* data, size_t len, std::string* error_out = nullptr);

    bool declare_debug_mirror(const std::string& stream_id, const std::string& topic, std::string* error_out = nullptr);
    bool debug_capture_active(const std::string& stream_id);
    bool publish_debug(const std::string& stream_id, const char* data, size_t len);

    /**
     * Declaration Input Stream
     *
     * pub/sub should be called as early as possible: Zenoh default not to keep history, before subscription is created
     * The message will be discarded. Worker pre-states all input streams before executing the primitive.
     * to narrow the competitive window.
     *
     * The race itself doesn't exist when you go SHM -- the ring buffer has history, the consumers are late.
     * You can read the frame that you wrote earlier. The SHM hangup failed and also returned to the Zenoh.
     */
    bool declare_subscriber(const std::string& stream_id, const std::string& topic,
                            const StreamOptions& opts, std::string* error_out = nullptr);

    struct RpcMessage { uint64_t id = 0; std::string payload; };
    bool declare_rpc(const std::string& key, const std::string& secret_file = "",
                     size_t max_pending = 64, std::string* error_out = nullptr);
    bool declare_rpc(const std::string& key,const std::string& secret_file,size_t max_pending,std::string* error_out,bool local);
    nlohmann::json local_rpc_address(const std::string& key);
    bool query_rpc_local(const std::string& key,const std::string& payload,int timeout_ms,std::string& reply,
                         const nlohmann::json& address,const std::string& secret_file,std::string* error_out);
    bool receive_rpc(const std::string& key, int timeout_ms, RpcMessage& message);
    bool reply_rpc(const std::string& key, uint64_t id, const std::string& payload);
    bool query_rpc(const std::string& key, const std::string& payload, int timeout_ms,
                   std::string& reply, const std::string& secret_file = "",
                   std::string* error_out = nullptr);
    nlohmann::json rpc_transport_stats() const {
        return {{"local_calls",local_rpc_calls_.load()},{"zenoh_calls",zenoh_rpc_calls_.load()},{"local_fallbacks",local_rpc_fallbacks_.load()}};
    }
    void undeclare_rpc(const std::string& key);

    /** Default to take the Zenoh short form (reload rationale with declare_publisher) */
    bool declare_subscriber(const std::string& stream_id, const std::string& topic,
                            std::string* error_out = nullptr);

    /**
     * Read a data from input stream (FIFO)
     *
     * @param timeout_ms timed out in milliseconds; data return to false due
     * @param out Readed Data
     * @return Read Data
     */
    struct ReceivedData {
        std::vector<char> owned;
        std::optional<zenoh::Payload> retained;
        std::string_view view() const {
            return retained ? retained->get_payload().as_string_view()
                            : std::string_view(owned.data(), owned.size());
        }
        size_t size() const { return view().size(); }
    };
    bool read_owned(const std::string& stream_id, int timeout_ms, ReceivedData& out);
    bool read(const std::string& stream_id, int timeout_ms, std::vector<char>& out);

    /** Enter the number of lines of current buffers */
    size_t pending_count(const std::string& stream_id) const;

    /**
     * Stage blob bytes and return a key for out-of-band fetch.
     *
     * The producer keeps bytes until a consumer fetches them or the cache expires.
     * Errors are returned through error_out.
     */
    std::string serve_blob(const std::string& data, std::string* error_out = nullptr);

    /** Press key. This process takes direct caches of its own serve. max_bytes is for 0 for no extra period. */
    bool fetch_blob(const std::string& key, int timeout_ms, std::string& out,
                    std::string* error_out = nullptr, size_t max_bytes = 0);

    /** Current cache number of blob bars / bytes (test and check) */
    size_t served_blob_count() const;
    size_t served_blob_bytes() const;

    /**
     * Output stream single frame upper limit (bytes). SHM flow = ring capacity - loghead; Zenoh flow / does not declare return to 0 (open limit).
     * The frame above will never be written on SHM, and the caller should report the error directly on that basis and not as an occasional loss.
     */
    size_t max_message_size(const std::string& stream_id) const;

    /** Query the actual transfer method used by a stream (undeclared flow returns ZENOH) */
    Transport transport_of(const std::string& stream_id) const;

    /**
     * Remove one publisher or subscriber while a primitive is running.
     *
     * Erase the entry and close its endpoint; SHM cleanup follows close_shm().
     * Return false for an unknown stream_id. Step completion uses release_streams().
     */
    bool undeclare(const std::string& stream_id);

    // -------------------------------------------------------------------------
    // Signal transtask API
    // -------------------------------------------------------------------------

    /**
     * Subscribe to r2r/signal/{session_id}/{step_id}/{signal_name}.
     *
     * Received signals enter an internal queue consumed by wait_signal().
     * Return success and optionally fill error_out.
     */
    bool subscribe_signal(const std::string& signal_topic, std::string* error_out = nullptr);

    /**
     * Wait for a named signal using SHM when available, then Zenoh.
     *
     * timeout_ms=-1 waits indefinitely. Fill out_data with JSON and return true when
     * a signal arrives; return false on timeout.
     */
    bool wait_signal(const std::string& signal_name, int timeout_ms, std::string* out_data);

    /**
     * Create or attach a session's shared-memory signal queue.
     *
     * create=false opens only an existing queue. Return nullptr on failure.
     */
    ShmSignalQueue* get_or_create_shm_signal_queue(const std::string& session_id, bool create = true);

    /**
     * Sets the current session_id (to determine which shared memory queue to use)
     *
     * @param session_id Session ID
     */
    void set_signal_session(const std::string& session_id);

    struct InputQueueStats {
        size_t messages = 0, bytes = 0, dropped = 0, dropped_bytes = 0, oversized = 0;
        size_t high_water_messages = 0, high_water_bytes = 0;
        double oldest_age_ms = 0;
    };
    std::map<std::string, InputQueueStats> input_queue_stats() const;

    struct Stats {
        size_t publishers = 0;
        size_t subscribers = 0;
        size_t messages_published = 0;
        size_t messages_received = 0;
        size_t bytes_published = 0;
        size_t bytes_received = 0;
        // The number of SHM streams, as well as the number of frames that were discarded because the rings were filled.
        // The latter is the direct evidence of slow consumers and looks at the frame when it is checked.
        size_t shm_publishers = 0;
        size_t shm_subscribers = 0;
        size_t shm_dropped = 0;
        size_t queued_messages = 0, queued_bytes = 0, queue_dropped = 0;
    };
    Stats get_stats() const;

private:
    struct OutputStream {
        struct ReadyState {
            std::mutex mutex;
            std::condition_variable cv;
            std::set<std::string> acknowledged;
        };
        std::string topic;
        Transport transport = Transport::ZENOH;

        // Both press transport for one and the other for empty.
        std::unique_ptr<zenoh::Publisher> publisher;
        CongestionControl congestion_control = CongestionControl::Drop;
        struct CaptureLease { int64_t expires_ns = 0, interval_ns = 0; size_t max_bytes = 0; };
        struct CaptureState {
            std::mutex mutex; std::condition_variable changed;
            std::map<std::string, CaptureLease> leases;
            std::deque<std::string> queue;
            size_t queue_bytes = 0;
            int64_t next_ns = 0; uint64_t sequence = 0;
            bool stopping = false;
        };
        std::shared_ptr<CaptureState> capture;
        std::unique_ptr<zenoh::Subscriber> capture_subscriber;
        std::thread capture_sender;
        std::unique_ptr<zenoh::Subscriber> ready_subscriber;
        std::shared_ptr<ReadyState> ready = std::make_shared<ReadyState>();
        std::set<std::string> expected_consumers;
        int ready_timeout_ms = 5000;
        bool first_frame_ready = false;
        std::unique_ptr<ShmRingBuffer> shm;
        int shm_write_timeout_ms = 100;

        std::atomic<size_t> message_count{0}, byte_count{0}, dropped{0};
        std::mutex publish_mutex;
        std::atomic<bool> stopping{false};
        bool closed = false;
    };

    static void stop_output(OutputStream& out);
    bool publish_output(const std::string& stream_id, const std::shared_ptr<OutputStream>& out,
                        const char* data, size_t len, std::string* error_out);

    struct InputBuffer {
        struct Frame {
            ReceivedData data;
            std::chrono::steady_clock::time_point received;
        };
        std::deque<Frame> buffer;
        mutable std::mutex mutex;
        std::condition_variable cv;
        bool closed = false;
        StreamOptions options;
        InputQueueStats stats;
        size_t message_count = 0, byte_count = 0;
    };
    struct InputStream {
        std::string topic;
        Transport transport = Transport::ZENOH;
        // Callback owns only state, never the stream/subscriber that owns it.
        std::shared_ptr<InputBuffer> state = std::make_shared<InputBuffer>();
        std::unique_ptr<zenoh::Subscriber> subscriber;
        std::unique_ptr<zenoh::Publisher> ready_publisher;
        std::unique_ptr<ShmRingBuffer> shm;
        std::mutex read_mutex;  // serializes SHM reads and unmapping during retirement
        ~InputStream();
    };
    static void stop_input(InputStream& in);

    /**
     * Create SHM segment
     *
     * Failed to return nullptr (the caller then drops Zenoh). Section name is derived from topic.
     */
    std::unique_ptr<ShmRingBuffer> attach_shm(const std::string& topic,
                                              ShmRingBuffer::Role role, size_t capacity,
                                              std::string* error_out);

    /**
     * Release a SHM stream and unlink only after peer attachment.
     *
     * Removing its name before the peer attaches would make that peer open an empty
     * replacement and lose already-buffered data.
     */
    static void close_shm(ShmRingBuffer& ring, const std::string& stream_id);

    /**
     * Reuse an endpoint only when its topic still matches.
     *
     * Workers serve successive steps whose port names can repeat, especially "0".
     * A matching name with a changed topic is stale: release it, following SHM unlink
     * rules, before redeclaration. The caller holds the direction-specific lock.
     * Return true when the existing endpoint is reusable.
     */
    bool reuse_or_evict_output(const std::string& stream_id, const std::string& topic);
    bool reuse_or_evict_input(const std::string& stream_id, const std::string& topic);

    mutable std::mutex session_mutex_;
    std::unique_ptr<zenoh::Session> session_;

    // @r2r.blob bypass cache (key serial number inserted in order, std::map head or oldest)
    struct ServedBlob {
        std::string data;
        std::chrono::steady_clock::time_point created;
    };
    void on_blob_query(const zenoh::Query& query);
    bool lookup_served_blob(const std::string& key, std::string& out) const;
    mutable std::mutex blob_mutex_;
    std::map<uint64_t, ServedBlob> served_blobs_;
    size_t served_bytes_ = 0;
    uint64_t blob_seq_ = 0;
    std::string blob_prefix_;                       // r2r/wblob/<node>/<pid>, initialized under session_mutex_
    std::unique_ptr<zenoh::Queryable> blob_queryable_;

    mutable std::mutex output_mutex_;
    std::unordered_map<std::string, std::shared_ptr<OutputStream>> outputs_;

    // read holds shared ownership; the withdrawal is cancelled, the subscriber is released, and the map is finally released.
    mutable std::mutex input_mutex_;
    std::unordered_map<std::string, std::shared_ptr<InputStream>> inputs_;

    // -------------------------------------------------------------------------
    // Queue and subscriber to signal transtask
    // -------------------------------------------------------------------------
    struct SignalMessage {
        std::string topic;           // Complete signal, topic
        std::string signal_name;     // Name of the signal to be extracted
        std::string data;            // JSON Data
        uint64_t timestamp_us;       // Receiving time stamp
    };
    std::deque<SignalMessage> signal_queue_;  // Zenoh signal queue
    size_t dropped_signal_count_ = 0;          // under signal_mutex_
    mutable std::mutex signal_mutex_;
    std::condition_variable signal_cv_;
    std::unordered_map<std::string, std::unique_ptr<zenoh::Subscriber>> signal_subscribers_;

    // Shared memory signal queue (for efficient signal transtask within this node)
    // Key: session_id, Value: shared memory signal queue
    std::unordered_map<std::string, ShmSignalQueue*> shm_signal_queues_;
    mutable std::mutex shm_signal_mutex_;

    // Current session_id (for determining which shared memory queue to use)
    std::string current_session_id_;

    struct PendingRpc {
        z_owned_query_t query;
        std::shared_ptr<LocalRpcConnection> local;
        size_t payload_size=0;
        std::string payload, selector;
        std::chrono::steady_clock::time_point expires;
        explicit PendingRpc(const zenoh::Query& source) : query(z_query_clone(&source)) {}
        explicit PendingRpc(std::shared_ptr<LocalRpcConnection> local):query(z_query_null()),local(std::move(local)){}
        ~PendingRpc() { if(z_query_check(&query))z_query_drop(&query); }
    };
    struct RpcEndpoint {
        std::mutex mutex,reader_mutex;
        std::unique_ptr<LocalRpcServer> local;
        std::condition_variable changed;
        std::unique_ptr<zenoh::Queryable> queryable;
        std::shared_ptr<AuthManager> auth;
        std::unordered_map<uint64_t, std::shared_ptr<PendingRpc>> pending;
        std::deque<uint64_t> ready;
        uint64_t sequence = 0;
        size_t bytes = 0, limit = 64;
        bool closed = false;
    };
    std::atomic<uint64_t> local_rpc_calls_{0},zenoh_rpc_calls_{0},local_rpc_fallbacks_{0};
    std::shared_ptr<LocalRpcClient> local_rpc_client_;
    std::mutex rpc_mutex_;
    std::unordered_map<std::string, std::shared_ptr<RpcEndpoint>> rpc_endpoints_;
    std::unordered_map<std::string, std::shared_ptr<AuthManager>> rpc_auth_;
    std::shared_ptr<AuthManager> rpc_auth(const std::string& path);
    static void expire_rpc(RpcEndpoint& endpoint);
    void release_rpc();

    // _(worker side) _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _
    // worker is an independent process from daemon fork, no KeyManager. The session key is written by daemon
    // R2R_KEY_FILE(0600), read here on mtime cache. encrypt_payload/decrypt_payload
    // It's only called on the traffic across the nodes (Zenoh, non-SHM) - SHM is a sideline, not a network, without encryption.
    // The key file does not exist for which / does not fit (R2R_KEY_FILE empty) = is not encrypted, is sent and sent as it is (normal at the time of the encryption).
    void reload_keys_if_changed();               // mtime changes and rereads key files
    std::optional<std::string> encrypted_payload(std::string_view plain);
    std::string encrypt_payload(const std::string& plain);   // No key returns as it is
    bool decrypt_payload(const std::string& wire, std::string& out);
    bool decrypt_payload(std::string_view wire, std::string& out);  // Unencrypted Frame Passage
    mutable std::mutex keys_mutex_;
    std::map<uint32_t, std::string> session_keys_;  // kid -> 32B key
    uint32_t current_kid_ = 0;
    std::string key_file_path_;      // First read from R2R_KEY_FILE; empty = unencrypted
    int64_t key_file_mtime_ = 0;
    bool key_file_checked_ = false;  // Have you read the R2R_KEY_FILE environment?
};

}  // namespace r2r::core
