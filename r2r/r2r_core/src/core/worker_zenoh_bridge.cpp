#include "r2r/core/worker_zenoh_bridge.hpp"
#include "r2r/core/crypto.hpp"
#include "r2r/core/capture_wire.hpp"

#include <spdlog/spdlog.h>

#include <chrono>
#include <charconv>
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>

#include <sys/stat.h>
#include <openssl/rand.h>
#include <unistd.h>

namespace r2r::core {

namespace z = zenoh;

namespace {

// endpoints array sequence to the expected JSON array string for Zenoh
std::string endpoints_to_json(const nlohmann::json& node) {
    if (!node.is_array()) return "[]";
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& ep : node) {
        if (ep.is_string()) arr.push_back(ep.get<std::string>());
    }
    return arr.dump();
}

size_t env_size(const char* name, size_t dflt, size_t unit) {
    const char* e = std::getenv(name);
    if (!e || !*e) return dflt * unit;
    long v = std::strtol(e, nullptr, 10);
    return v > 0 ? static_cast<size_t>(v) * unit : dflt * unit;
}

// Response bytes: 'K' + data / 'E' + wrong text. Without it, neither "blob does not exist" nor "overside" can wait for time.
constexpr char kBlobOk = 'K';
constexpr char kBlobErr = 'E';
constexpr std::string_view kReadyProbeKey = "r2r_stream_probe_v1";
constexpr std::string_view kReadyProbeValue = "1";

std::string ready_topic(const std::string& topic) { return topic + "/__r2r_ready_ack"; }

}  // namespace

WorkerZenohBridge::StreamOptions::StreamOptions() {
    auto limit = [](const char* key, size_t fallback) {
        const char* value = std::getenv(key);
        if (!value || !*value) return fallback;
        size_t n = 0;
        auto end = value + std::char_traits<char>::length(value);
        auto result = std::from_chars(value, end, n);
        if (result.ec != std::errc{} || result.ptr != end || !n) return fallback;
        return n;
    };
    queue_max_messages = limit("R2R_STREAM_QUEUE_MESSAGES", queue_max_messages);
    queue_max_bytes = limit("R2R_STREAM_QUEUE_BYTES", queue_max_bytes);
    const char* policy = std::getenv("R2R_STREAM_QUEUE_POLICY");
    if (policy && std::string(policy) == "drop_newest") overflow_policy = OverflowPolicy::DropNewest;
    if (policy && std::string(policy) == "latest") overflow_policy = OverflowPolicy::Latest;
    const char* timeout = std::getenv("R2R_STREAM_READY_TIMEOUT_MS");
    if (timeout && *timeout) {
        int parsed = 0;
        auto end = timeout + std::char_traits<char>::length(timeout);
        auto result = std::from_chars(timeout, end, parsed);
        if (result.ec == std::errc{} && result.ptr == end && parsed > 0 && parsed <= 60000)
            ready_timeout_ms = parsed;
    }
}

WorkerZenohBridge::InputStream::~InputStream() {
    subscriber.reset();
    if (shm && shm->is_open()) close_shm(*shm, topic);
}

void WorkerZenohBridge::stop_output(OutputStream& out) {
    out.stopping.store(true, std::memory_order_release);
    if (out.shm) out.shm->request_stop();
    std::lock_guard<std::mutex> lock(out.publish_mutex);
    out.closed = true;
    if (out.capture) {
        { std::lock_guard<std::mutex> lock(out.capture->mutex); out.capture->stopping = true; out.capture->queue.clear(); out.capture->queue_bytes = 0; }
        out.capture->changed.notify_all();
    }
    if (out.capture_sender.joinable()) out.capture_sender.join();
    out.capture_subscriber.reset();
    out.publisher.reset();
    out.ready_subscriber.reset();
    if (out.shm && out.shm->is_open()) close_shm(*out.shm, out.topic);
}

void WorkerZenohBridge::stop_input(InputStream& in) {
    {
        std::lock_guard<std::mutex> lock(in.state->mutex);
        in.state->closed = true;
        in.state->buffer.clear();
        in.state->stats.messages = in.state->stats.bytes = 0;
    }
    in.state->cv.notify_all();
    if (in.shm) {
        in.shm->request_stop();
        std::lock_guard<std::mutex> read_lock(in.read_mutex);
        close_shm(*in.shm, in.topic);
    }
    // No buffer lock while waiting for an in-flight callback to finish.
    in.subscriber.reset();
    in.ready_publisher.reset();
}

WorkerZenohBridge::Transport WorkerZenohBridge::parse_transport(const std::string& name) {
    if (name == "shm" || name == "SHM" || name == "shared_memory") return Transport::SHM;
    return Transport::ZENOH;
}

WorkerZenohBridge::~WorkerZenohBridge() { close(); }

std::unique_ptr<ShmRingBuffer> WorkerZenohBridge::attach_shm(const std::string& topic,
                                                            ShmRingBuffer::Role role,
                                                            size_t capacity,
                                                            std::string* error_out) {
    // The paragraph name is derived from topic certainty: each side calculates the same name without any consultation.
    std::string seg = ShmRingBuffer::make_name(topic);
    auto ring = std::make_unique<ShmRingBuffer>();
    std::string err;
    if (!ring->open(seg, capacity, role, &err)) {
        if (error_out) *error_out = err;
        return nullptr;
    }
    return ring;
}

bool WorkerZenohBridge::open(const std::string& config_json, std::string* error_out) {
    std::lock_guard<std::mutex> lock(session_mutex_);

    if (session_) return true;  // Wait.

    z::Config config;

    try {
        nlohmann::json cfg = config_json.empty() ? nlohmann::json::object()
                                                 : nlohmann::json::parse(config_json);

        std::string mode = cfg.value("mode", "peer");
        if (mode != "peer" && mode != "client") mode = "peer";
        config.insert_json("mode", ("\"" + mode + "\"").c_str());
        // A 64 KiB message spans more than one batch. Keep bounded headroom for
        // bursts without changing the publisher's drop/block policy.
        config.insert_json("transport/link/tx/queue/size/data", "16");
        const auto queue_path = nlohmann::json::json_pointer("/transport/link/tx/queue");
        if (cfg.contains(queue_path)) {
            const auto& queue = cfg.at(queue_path);
            bool valid = queue.is_object();
            if (valid && queue.contains("size")) {
                const auto& sizes = queue.at("size");
                valid = sizes.is_object();
                if (valid) for (const auto& size : sizes) {
                    if (!size.is_number_integer() || size < 1 || size > 16) {
                        valid = false;
                        break;
                    }
                }
            }
            if (!valid || !config.insert_json("transport/link/tx/queue", queue.dump().c_str())) {
                if (error_out) *error_out = "Invalid Zenoh transmit queue configuration";
                return false;
            }
        }

        // connect/endpoints: Worker is actively connected to Daemon, which is the normal path.
        if (cfg.contains("connect") && cfg["connect"].contains("endpoints")) {
            std::string eps = endpoints_to_json(cfg["connect"]["endpoints"]);
            if (eps != "[]") config.insert_json("connect/endpoints", eps.c_str());
        }

        // The process pool passes discovery settings for explicit daemon
        // connections. Previously only mode/endpoints were forwarded, silently
        // losing these settings and imposing a 700ms cold-worker discovery wait.
        if (cfg.contains("scouting")) {
            if (!config.insert_json("scouting", cfg["scouting"].dump().c_str())) {
                if (error_out) *error_out = "Invalid Zenoh scouting configuration";
                return false;
            }
        }

        // listen/endpoints: Usually it should be empty. Daemon has occupied 7447.
        // Multiple Workers go to bind again and the same port leads to session opening failure.
        if (cfg.contains("listen") && cfg["listen"].contains("endpoints")) {
            std::string eps = endpoints_to_json(cfg["listen"]["endpoints"]);
            if (eps != "[]") config.insert_json("listen/endpoints", eps.c_str());
        }
    } catch (const std::exception& e) {
        std::string msg = std::string("Invalid Zenoh config JSON: ") + e.what();
        if (error_out) *error_out = msg;
        spdlog::error("[WorkerZenoh] {}", msg);
        return false;
    }

    try {
        auto session_var = z::open(std::move(config));
        if (auto err = std::get_if<z::ErrorMessage>(&session_var)) {
            std::string msg = std::string(err->as_string_view());
            if (error_out) *error_out = msg;
            spdlog::error("[WorkerZenoh] Failed to open session: {}", msg);
            return false;
        }
        session_ = std::make_unique<z::Session>(std::get<z::Session>(std::move(session_var)));
        spdlog::info("[WorkerZenoh] Session opened");
        return true;
    } catch (const std::exception& e) {
        std::string msg = std::string("Exception opening session: ") + e.what();
        if (error_out) *error_out = msg;
        spdlog::error("[WorkerZenoh] {}", msg);
        return false;
    }
}

bool WorkerZenohBridge::is_open() const {
    std::lock_guard<std::mutex> lock(session_mutex_);
    return session_ != nullptr;
}

void WorkerZenohBridge::release_streams() {
    size_t n_out = 0, n_in = 0;
    {
        std::lock_guard<std::mutex> lock(output_mutex_);
        n_out = outputs_.size();
        for (auto& [id, out] : outputs_) {
            stop_output(*out);
        }
        outputs_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        n_in = inputs_.size();
        for (auto& [id, in] : inputs_) {
            stop_input(*in);
        }
        inputs_.clear();
    }
    if (n_out || n_in) {
        spdlog::debug("[WorkerZenoh] 已释放本步骤的流: {} 输出 / {} 输入", n_out, n_in);
    }
}

void WorkerZenohBridge::release_signals() {
    // Subscriber destruction may wait for callbacks; never hold their queue lock.
    std::lock_guard<std::mutex> session_lock(session_mutex_);
    decltype(signal_subscribers_) previous;
    {
        std::lock_guard<std::mutex> lock(signal_mutex_);
        previous.swap(signal_subscribers_);
    }
    previous.clear();
    {
        std::lock_guard<std::mutex> lock(signal_mutex_);
        signal_queue_.clear();
        dropped_signal_count_ = 0;
    }
    std::lock_guard<std::mutex> shm_lock(shm_signal_mutex_);
    for (auto& entry : shm_signal_queues_) ShmSignalQueue::release(entry.second);
    shm_signal_queues_.clear();
    current_session_id_.clear();
}

void WorkerZenohBridge::close() {
    // Release publisher/subscriber first, then close the session: Zenoh requires entities not longer than their sessions
    release_rpc();
    release_streams();
    release_signals();
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        blob_queryable_.reset();  // Entity released before session
        if (session_) {
            session_.reset();
            spdlog::info("[WorkerZenoh] Session closed");
        }
    }
}

bool WorkerZenohBridge::reuse_or_evict_output(const std::string& stream_id,
                                             const std::string& topic) {
    auto it = outputs_.find(stream_id);
    if (it == outputs_.end()) return false;

    // topic is the real thing.
    if (it->second->topic == topic) return true;

    // This is an old entry from the previous step. If you follow it, this step will take the data.
    // Write a stream that is no longer read, and not one on the end of the new topic.
    spdlog::info("[WorkerZenoh] 淘汰陈旧输出流 '{}': topic '{}' -> '{}'", stream_id,
                 it->second->topic, topic);
    stop_output(*it->second);
    outputs_.erase(it);
    return false;
}

bool WorkerZenohBridge::reuse_or_evict_input(const std::string& stream_id,
                                            const std::string& topic) {
    auto it = inputs_.find(stream_id);
    if (it == inputs_.end()) return false;

    if (it->second->topic == topic) return true;

    spdlog::info("[WorkerZenoh] 淘汰陈旧输入流 '{}': topic '{}' -> '{}'", stream_id,
                 it->second->topic, topic);
    stop_input(*it->second);
    inputs_.erase(it);
    return false;
}

void WorkerZenohBridge::close_shm(ShmRingBuffer& ring, const std::string& stream_id) {
    // The timing of unlink depends on whether the end has been hung up.
    //
    // Attached: Name taken is secure, the map of the end is intact, and the rest of the frame in the ring can be read out.
    // Never hung up: without a name to the end, no segment can be found, and a new empty section will be created for previously written data
    //   All silently lost. Keep your name at this time and give it to the sweep_stale underside -- it press PID
    //   Judge, both ends are missing, so there is no permanent leak.
    bool peer_seen = ring.peer_attached();
    auto s = ring.stats();
    ring.close(peer_seen);

    if (peer_seen) {
        spdlog::debug("[WorkerZenoh] SHM 段已释放并 unlink: 流 '{}' (写 {} 读 {} 丢 {})", stream_id,
                      s.messages_written, s.messages_read, s.dropped);
    } else {
        spdlog::info(
            "[WorkerZenoh] SHM 段 '{}' 的对端尚未挂接，保留段名待其读取（流 '{}'，已写 {} 条）",
            ring.name(), stream_id, s.messages_written);
    }
}

bool WorkerZenohBridge::declare_publisher(const std::string& stream_id, const std::string& topic,
                                          std::string* error_out) {
    return declare_publisher(stream_id, topic, StreamOptions{}, error_out);
}

bool WorkerZenohBridge::declare_subscriber(const std::string& stream_id, const std::string& topic,
                                           std::string* error_out) {
    return declare_subscriber(stream_id, topic, StreamOptions{}, error_out);
}

bool WorkerZenohBridge::declare_publisher(const std::string& stream_id, const std::string& topic,
                                          const StreamOptions& opts, std::string* error_out) {
    // SHM flows don't need Zenoh sessions -- that's the meaning of the out-of-band path. So deal with SHM.
    // Only if you really want to go to Zenoh (which includes a return after SHM has failed to hang) will you check the session.
    if (opts.transport == Transport::SHM) {
        {
            std::lock_guard<std::mutex> lock(output_mutex_);
            // topic is the same; topic has changed the description of the last step and eliminated it in situ.
            if (reuse_or_evict_output(stream_id, topic)) return true;
        }

        std::string shm_err;
        auto ring = attach_shm(topic, ShmRingBuffer::Role::PRODUCER, opts.shm_capacity, &shm_err);
        if (ring) {
            std::lock_guard<std::mutex> lock(output_mutex_);
            if (reuse_or_evict_output(stream_id, topic)) return true;  // The other in the competition has declared

            auto out = std::make_shared<OutputStream>();
            out->topic = topic;
            out->transport = Transport::SHM;
            out->shm_write_timeout_ms = opts.shm_write_timeout_ms;
            out->shm = std::move(ring);
            outputs_.emplace(stream_id, std::move(out));

            spdlog::info("[WorkerZenoh] SHM 生产端就绪: 流 '{}' -> 段 '{}' (topic '{}')", stream_id,
                         ShmRingBuffer::make_name(topic), topic);
            return true;
        }

        // The type of tunnel is compiled and not necessarily operational (/dev/shm full, inadequate,
        // Two-end binary versions are not consistent. It's better to go back to Zenoh -- slower than the flow.
        // A protocol mismatch cannot safely fall back on one side only: the
        // other Worker may already write to its SHM mapping. Fail visibly.
        if (shm_err.find("版本不符") != std::string::npos ||
            shm_err.find("header 大小不符") != std::string::npos) {
            if (error_out) *error_out = shm_err;
            return false;
        }
        spdlog::warn("[WorkerZenoh] 流 '{}' 的 SHM 挂接失败，回落 Zenoh: {}", stream_id, shm_err);
    }

    std::lock_guard<std::mutex> session_lock(session_mutex_);
    if (!session_) {
        if (error_out) *error_out = "Zenoh session not open";
        return false;
    }

    std::lock_guard<std::mutex> lock(output_mutex_);
    if (reuse_or_evict_output(stream_id, topic)) return true;  // It's the same as topic.

    try {
        z::PublisherOptions publisher_options;
        publisher_options.set_congestion_control(opts.congestion_control == CongestionControl::Block
            ? Z_CONGESTION_CONTROL_BLOCK : Z_CONGESTION_CONTROL_DROP);
        const bool debug_stream = topic.size() >= 12 && topic.compare(topic.size() - 12, 12, "/__r2r_debug") == 0;
        if (debug_stream) publisher_options.set_congestion_control(Z_CONGESTION_CONTROL_DROP);
        auto pub_var = session_->declare_publisher(topic, publisher_options);
        if (auto err = std::get_if<z::ErrorMessage>(&pub_var)) {
            std::string msg = std::string(err->as_string_view());
            if (error_out) *error_out = msg;
            spdlog::error("[WorkerZenoh] declare_publisher('{}') failed: {}", topic, msg);
            return false;
        }

        auto out = std::make_shared<OutputStream>();
        out->topic = topic;
        out->transport = Transport::ZENOH;
        out->congestion_control = debug_stream ? CongestionControl::Drop : opts.congestion_control;
        out->expected_consumers.insert(opts.expected_consumers.begin(), opts.expected_consumers.end());
        out->ready_timeout_ms = opts.ready_timeout_ms;
        if (!out->expected_consumers.empty()) {
            auto state = out->ready;
            auto expected = out->expected_consumers;
            auto ack = session_->declare_subscriber(ready_topic(topic), [state, expected](const z::Sample& sample) {
                std::string id(sample.get_payload().as_string_view());
                if (!expected.count(id)) return; // untrusted control topic: bound the ACK set
                std::lock_guard<std::mutex> lock(state->mutex);
                state->acknowledged.insert(std::move(id));
                state->cv.notify_all();
            });
            if (auto err = std::get_if<z::ErrorMessage>(&ack)) {
                if (error_out) *error_out = std::string(err->as_string_view());
                return false;
            }
            out->ready_subscriber = std::make_unique<z::Subscriber>(std::get<z::Subscriber>(std::move(ack)));
        }
        out->publisher = std::make_unique<z::Publisher>(std::get<z::Publisher>(std::move(pub_var)));
        outputs_.emplace(stream_id, std::move(out));

        spdlog::info("[WorkerZenoh] Publisher declared: stream '{}' -> topic '{}'", stream_id, topic);
        return true;
    } catch (const std::exception& e) {
        if (error_out) *error_out = e.what();
        spdlog::error("[WorkerZenoh] declare_publisher('{}') exception: {}", topic, e.what());
        return false;
    }
}

// _(worker side) _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _
namespace {
std::optional<std::string> hex_to_bytes(const std::string& hex) {
    if (hex.size() % 2 != 0) return std::nullopt;
    std::string out; out.reserve(hex.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return out;
}
}  // namespace

void WorkerZenohBridge::reload_keys_if_changed() {
    std::lock_guard<std::mutex> lock(keys_mutex_);
    // The first time : reads R2R_KEY_FILE environment (daemon encoded, ; does not export = without encrypted ).
    if (!key_file_checked_) {
        key_file_checked_ = true;
        if (const char* env = std::getenv("R2R_KEY_FILE"); env && *env) key_file_path_ = env;
    }
    if (key_file_path_.empty()) return;  // Synchronising folder

    struct stat st;
    if (::stat(key_file_path_.c_str(), &st) != 0) return;  // The file hasn't generated a : status quo.
    int64_t mtime = static_cast<int64_t>(st.st_mtime) * 1000000000LL + st.st_mtim.tv_nsec;
    if (mtime == key_file_mtime_ && !session_keys_.empty()) return;  // It hasn't changed.

    std::ifstream f(key_file_path_);
    if (!f) return;
    std::map<uint32_t, std::string> loaded;
    uint32_t cur = 0;
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("current=", 0) == 0) {
            cur = static_cast<uint32_t>(std::strtoul(line.c_str() + 8, nullptr, 10));
        } else {
            auto sp = line.find(' ');
            if (sp == std::string::npos) continue;
            uint32_t kid = static_cast<uint32_t>(std::strtoul(line.substr(0, sp).c_str(), nullptr, 10));
            auto key = hex_to_bytes(line.substr(sp + 1));
            if (key && key->size() == crypto::kKeyLen) loaded[kid] = std::move(*key);
        }
    }
    if (!loaded.empty()) {
        session_keys_ = std::move(loaded);
        current_kid_ = cur;
        key_file_mtime_ = mtime;
    }
}

std::optional<std::string> WorkerZenohBridge::encrypted_payload(std::string_view plain) {
    reload_keys_if_changed();
    std::lock_guard<std::mutex> lock(keys_mutex_);
    if (key_file_path_.empty() || current_kid_ == 0) return std::nullopt;
    auto it = session_keys_.find(current_kid_);
    if (it == session_keys_.end()) return std::nullopt;
    return crypto::pack_frame(current_kid_, it->second, std::string(plain));
}

std::string WorkerZenohBridge::encrypt_payload(const std::string& plain) {
    auto encrypted = encrypted_payload(plain);
    return encrypted ? std::move(*encrypted) : plain;
}

bool WorkerZenohBridge::decrypt_payload(const std::string& wire, std::string& out) {
    return decrypt_payload(std::string_view(wire),out);
}
bool WorkerZenohBridge::decrypt_payload(std::string_view view, std::string& out) {
    if (!crypto::is_encrypted_frame(view)) { out.assign(view.data(),view.size()); return true; }
    const std::string wire(view);
    reload_keys_if_changed();
    std::lock_guard<std::mutex> lock(keys_mutex_);
    auto kid = crypto::peek_frame_kid(wire);
    if (!kid) return false;
    auto it = session_keys_.find(*kid);
    if (it == session_keys_.end()) return false;  // No corresponding key: discard
    auto pt = crypto::unpack_frame(it->second, wire);
    if (!pt) return false;
    out = std::move(*pt);
    return true;
}

bool WorkerZenohBridge::declare_debug_mirror(const std::string& id, const std::string& topic, std::string* error) {
    if (!declare_publisher(id, topic, error)) return false;
    std::lock_guard<std::mutex> session_lock(session_mutex_);
    std::lock_guard<std::mutex> lock(output_mutex_);
    auto out = outputs_.at(id);
    if (out->capture_subscriber) return true;
    out->capture = std::make_shared<OutputStream::CaptureState>();
    auto state = out->capture;
    try {
        out->capture_subscriber = std::make_unique<z::Subscriber>(z::expect(session_->declare_subscriber(topic + "/__capture",
            [this, state](const z::Sample& sample) {
                try {
                    auto wire = sample.get_payload().as_string_view(); if (wire.size() > 8192) return;
                    std::string plain; if (!decrypt_payload(wire, plain)) return;
                    const auto config = nlohmann::json::parse(plain);
                    auto id = config.at("capture_id").get<std::string>(); if (id.size() > 128) return;
                    auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                    std::lock_guard<std::mutex> lock(state->mutex);
                    for (auto it = state->leases.begin(); it != state->leases.end();) {
                        if (it->second.expires_ns < now) it = state->leases.erase(it); else ++it;
                    }
                    if (!config.value("enabled", false)) { state->leases.erase(id); return; }
                    auto ttl = config.value("ttl_ms", int64_t(3000));
                    auto bytes = config.value("max_bytes", size_t(65536)); auto interval = config.value("interval_ns", int64_t(33333333));
                    if (ttl < 1 || ttl > 10000 || !bytes || bytes > 1048576 || interval < 0 || (state->leases.size() >= 8 && !state->leases.count(id))) return;
                    state->leases[id] = {now + ttl * 1000000, interval, bytes};
                } catch (...) {}
            })));
        out->capture_sender = std::thread([this, ptr = out.get(), state] {
            while (true) {
                std::string packet;
                { std::unique_lock<std::mutex> lock(state->mutex);
                  state->changed.wait(lock, [&] { return state->stopping || !state->queue.empty(); });
                  if (state->stopping) break;
                  packet = std::move(state->queue.front()); state->queue.pop_front(); state->queue_bytes -= packet.size(); }
                try {
                    auto wire = encrypted_payload(packet);
                    ptr->publisher->put(wire ? z::BytesView(wire->data(), wire->size()) : z::BytesView(packet.data(), packet.size()));
                } catch (...) {}
            }
        });
        return true;
    } catch (const std::exception& e) { out->capture_subscriber.reset(); if (error) *error = e.what(); return false; }
}
bool WorkerZenohBridge::debug_capture_active(const std::string& id) {
    std::lock_guard<std::mutex> lock(output_mutex_); auto it = outputs_.find(id); if (it == outputs_.end()) return false;
    auto state = it->second->capture; if (!state) return false;
    std::unique_lock<std::mutex> capture_lock(state->mutex, std::try_to_lock); if (!capture_lock.owns_lock()) return false;
    auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now < state->next_ns) return false;
    for (const auto& entry : state->leases) if (entry.second.expires_ns > now) return true;
    return false;
}
bool WorkerZenohBridge::publish_debug(const std::string& id, const char* data, size_t len) {
    std::shared_ptr<OutputStream::CaptureState> state;
    { std::unique_lock<std::mutex> lock(output_mutex_, std::try_to_lock); if (!lock.owns_lock()) return false;
      auto it = outputs_.find(id); if (it == outputs_.end()) return false; state = it->second->capture; }
    if (!state) return false;
    size_t bytes = 0; int64_t interval = INT64_MAX;
    auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    std::unique_lock<std::mutex> lock(state->mutex, std::try_to_lock); if (!lock.owns_lock() || state->stopping) return false;
    if (now < state->next_ns) return false;
    for (auto& entry : state->leases) if (entry.second.expires_ns > now) {
        bytes = std::max(bytes, entry.second.max_bytes); interval = std::min(interval, entry.second.interval_ns);
    }
    if (!bytes) return false;
    state->next_ns = now + interval; const auto sequence = ++state->sequence;
    size_t count = std::min(bytes, len);
    if (state->queue.size() >= 8 || state->queue_bytes + count + 32 > 2 * 1024 * 1024) return false;
    std::string packet("R2RC\1\0\0\0", 8);
    capture_append_u64(packet, len); capture_append_u64(packet, sequence);
    capture_append_u64(packet, std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    packet.append(data, count); state->queue_bytes += packet.size(); state->queue.push_back(std::move(packet));
    state->changed.notify_one(); return true;
}

bool WorkerZenohBridge::publish(const std::string& stream_id, const char* data, size_t len,
                                std::string* error_out) {
    std::shared_ptr<OutputStream> out;
    {
        std::lock_guard<std::mutex> lock(output_mutex_);
        auto it = outputs_.find(stream_id);
        if (it == outputs_.end()) {
            if (error_out) *error_out = "Output stream not declared: " + stream_id;
            return false;
        }
        out = it->second;
    }
    return publish_output(stream_id, out, data, len, error_out);
}

bool WorkerZenohBridge::advertise_topic(const std::string& stream_id, const std::string& topic,
                                        const std::string& congestion_control, std::string* error_out) {
    if (congestion_control != "drop" && congestion_control != "block") {
        if (error_out) *error_out = "congestion_control must be drop or block";
        return false;
    }
    StreamOptions options;
    options.congestion_control = congestion_control == "block" ? CongestionControl::Block : CongestionControl::Drop;
    if (!declare_publisher(stream_id, topic, options, error_out)) return false;
    // Another publisher can win the first declaration. Do not silently report
    // the requested policy if the active publisher uses a different one.
    std::lock_guard<std::mutex> lock(output_mutex_);
    const auto found = outputs_.find(stream_id);
    if (found == outputs_.end() || found->second->topic != topic ||
        found->second->congestion_control != options.congestion_control) {
        if (error_out) *error_out = "Publisher already declared with a different congestion_control; advertise before publishing";
        return false;
    }
    return true;
}

bool WorkerZenohBridge::publish_topic(const std::string& stream_id, const std::string& topic,
                                     const char* data, size_t len, std::string* error_out) {
    std::shared_ptr<OutputStream> out;
    {
        std::lock_guard<std::mutex> lock(output_mutex_);
        const auto found = outputs_.find(stream_id);
        if (found != outputs_.end() && found->second->topic == topic) out = found->second;
    }
    if (!out) {
        if (!declare_publisher(stream_id, topic, error_out)) return false;
        std::lock_guard<std::mutex> lock(output_mutex_);
        const auto found = outputs_.find(stream_id);
        if (found == outputs_.end() || found->second->topic != topic) {
            if (error_out) *error_out = "Topic output changed during declaration: " + stream_id;
            return false;
        }
        out = found->second;
    }
    return publish_output(stream_id, out, data, len, error_out);
}

bool WorkerZenohBridge::publish_output(const std::string& stream_id,
                                      const std::shared_ptr<OutputStream>& out,
                                      const char* data, size_t len, std::string* error_out) {
    // A full SHM ring must not hold the map lock and block unrelated ports.
    std::lock_guard<std::mutex> stream_lock(out->publish_mutex);
    if (out->closed || out->stopping.load(std::memory_order_acquire)) {
        if (error_out) *error_out = "Output stream closed: " + stream_id;
        return false;
    }
    if (out->transport == Transport::SHM) {
        std::string shm_err;
        if (!out->shm->write(data, len, out->shm_write_timeout_ms, &shm_err)) {
            // Discard frame with Zenoh when looped, put() drop:
            // If you block the consumer here, the slow consumer will turn back into the primitive, and you'll have a permanent presence.
            // Step beat crashes. Drop frames count in dropped, check get_stats().
            out->dropped++;
            if (error_out) *error_out = shm_err;
            spdlog::debug("[WorkerZenoh] SHM 写入失败，流 '{}' 丢帧: {}", stream_id, shm_err);
            return false;
        }
        out->message_count++;
        out->byte_count += len;
        spdlog::debug("[WorkerZenoh] 经 SHM 写入 {} 字节到流 '{}'", len, stream_id);
        return true;
    }

    if (!out->first_frame_ready && !out->expected_consumers.empty()) {
        if (out->ready_timeout_ms <= 0) {
            if (error_out) *error_out = "Invalid stream readiness timeout";
            return false;
        }
        // A probe travels through the *data* subscription. A matching status or
        // scheduler START ACK alone cannot prove the first payload will arrive.
        // Attachment distinguishes a zero-length user payload from a probe.
        const std::map<std::string_view, std::string_view> marker{{kReadyProbeKey, kReadyProbeValue}};
        z::PublisherPutOptions probe_options;
        probe_options.set_attachment(z::AttachmentView(marker));
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(out->ready_timeout_ms);
        auto all_ready = [&] {
            for (const auto& id : out->expected_consumers)
                if (!out->ready->acknowledged.count(id)) return false;
            return true;
        };
        while (!out->stopping.load(std::memory_order_acquire)) {
            if (!out->publisher->put(z::BytesView("", 0), probe_options)) {
                if (error_out) *error_out = "Stream readiness probe publish failed: " + stream_id;
                return false;
            }
            std::unique_lock<std::mutex> lock(out->ready->mutex);
            if (out->ready->cv.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(20)), all_ready)) {
                out->first_frame_ready = true;
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) break;
        }
        if (!out->first_frame_ready) {
            if (error_out) *error_out = "Stream subscriber readiness timeout: " + stream_id +
                " (" + std::to_string(out->ready->acknowledged.size()) + "/" +
                std::to_string(out->expected_consumers.size()) + " acknowledged)";
            return false;  // Never send the first application frame to an absent subscriber.
        }
    }

    try {
        // Zenoh traffic is encrypted. SHM branch is already on top of return, not here -- side by side.
        // Do not go to the network, no encryption is required. The original text is returned when the encrypt_payload is encrypted without the / key.
        auto wire = encrypted_payload(std::string_view(data, len));
        // Visible band length construction, Payload can contain '0 ' and cannot rely on the C string syntax
        if (!out->publisher->put(wire ? z::BytesView(wire->data(), wire->size()) : z::BytesView(data, len))) {
            std::string msg = "Zenoh put() failed for stream " + stream_id;
            if (error_out) *error_out = msg;
            spdlog::warn("[WorkerZenoh] {}", msg);
            return false;
        }
        out->message_count++;
        out->byte_count += len;
        spdlog::debug("[WorkerZenoh] Published {} bytes to stream '{}'", len, stream_id);
        return true;
    } catch (const std::exception& e) {
        if (error_out) *error_out = e.what();
        spdlog::error("[WorkerZenoh] publish('{}') exception: {}", stream_id, e.what());
        return false;
    }
}

bool WorkerZenohBridge::declare_subscriber(const std::string& stream_id, const std::string& topic,
                                           const StreamOptions& opts, std::string* error_out) {
    // declare_publisher: SHM flows do not require Zenoh sessions, so deal with SHM first
    if (opts.transport == Transport::SHM) {
        {
            std::lock_guard<std::mutex> lock(input_mutex_);
            // topic is the same; topic has changed the description of the last step and eliminated it in situ.
            if (reuse_or_evict_input(stream_id, topic)) return true;
        }

        std::string shm_err;
        auto ring = attach_shm(topic, ShmRingBuffer::Role::CONSUMER, opts.shm_capacity, &shm_err);
        if (ring) {
            std::lock_guard<std::mutex> lock(input_mutex_);
            if (reuse_or_evict_input(stream_id, topic)) return true;  // The other in the competition has declared

            auto in = std::make_shared<InputStream>();
            in->topic = topic;
            in->transport = Transport::SHM;
            in->shm = std::move(ring);
            inputs_.emplace(stream_id, std::move(in));

            spdlog::info("[WorkerZenoh] SHM 消费端就绪: 流 '{}' -> 段 '{}' (topic '{}')", stream_id,
                         ShmRingBuffer::make_name(topic), topic);
            return true;
        }

        // A protocol mismatch cannot safely fall back on one side only: the
        // other Worker may already write to its SHM mapping. Fail visibly.
        if (shm_err.find("版本不符") != std::string::npos ||
            shm_err.find("header 大小不符") != std::string::npos) {
            if (error_out) *error_out = shm_err;
            return false;
        }
        spdlog::warn("[WorkerZenoh] 流 '{}' 的 SHM 挂接失败，回落 Zenoh: {}", stream_id, shm_err);
    }

    // SHM needs no queue, but its Zenoh fallback does.
    if (!opts.queue_max_messages || !opts.queue_max_bytes) {
        if (error_out) *error_out = "Input queue limits must be positive";
        return false;
    }
    std::lock_guard<std::mutex> session_lock(session_mutex_);
    if (!session_) {
        if (error_out) *error_out = "Zenoh session not open";
        return false;
    }

    std::lock_guard<std::mutex> lock(input_mutex_);
    if (reuse_or_evict_input(stream_id, topic)) return true;  // It's the same as topic.

    auto in = std::make_shared<InputStream>();
    in->topic = topic;
    in->transport = Transport::ZENOH;
    auto state = in->state;
    state->options = opts;

    try {
        if (!opts.consumer_id.empty()) {
            auto ack = session_->declare_publisher(ready_topic(topic));
            if (auto err = std::get_if<z::ErrorMessage>(&ack)) {
                if (error_out) *error_out = std::string(err->as_string_view());
                return false;
            }
            in->ready_publisher = std::make_unique<z::Publisher>(std::get<z::Publisher>(std::move(ack)));
        }
        z::Publisher* ready_pub = in->ready_publisher.get();
        std::string consumer_id = opts.consumer_id;
        // Resume the Zenoh thread, only operate the C++ buffer zone without touching Python, so GIL is not required
        auto sub_var = session_->declare_subscriber(topic, [state, this, ready_pub, consumer_id](const z::Sample& sample) {
            try {
                if (sample.get_attachment().get(z::BytesView(kReadyProbeKey)).as_string_view() ==
                    kReadyProbeValue) {
                    if (ready_pub) ready_pub->put(z::BytesView(consumer_id));
                    return;
                }
                std::string_view payload = sample.get_payload().as_string_view();
                std::string plain;
                // Plaintext retains Zenoh's buffer until the queued frame is read.
                // Reject oversized wire frames before allocating a decrypt buffer.
                const bool encrypted = crypto::is_encrypted_frame(payload);
                if (encrypted && payload.size() - crypto::kFrameHeaderLen <= state->options.queue_max_bytes) {
                    if (!decrypt_payload(payload, plain)) return;
                    payload = plain;
                }
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->closed) return;
                    auto& stats = state->stats;
                    ++state->message_count;
                    state->byte_count += payload.size();
                    auto drop = [&](size_t bytes) { ++stats.dropped; stats.dropped_bytes += bytes; };
                    if (payload.size() > state->options.queue_max_bytes) {
                        drop(payload.size());
                        ++stats.oversized;
                        return;
                    }
                    auto full = [&] {
                        return state->buffer.size() >= state->options.queue_max_messages ||
                               payload.size() > state->options.queue_max_bytes - stats.bytes;
                    };
                    if (full() && state->options.overflow_policy == OverflowPolicy::DropNewest) {
                        drop(payload.size());
                        return;
                    }
                    // Allocate before evicting: allocation failure preserves queued frames.
                    ReceivedData data;
                    // Copy small slices so they do not pin a whole receive batch.
                    if (encrypted || payload.size() < 64 * 1024)
                        data.owned.assign(payload.begin(), payload.end());
                    else data.retained.emplace(zc_sample_payload_rcinc(&sample));
                    InputBuffer::Frame frame{std::move(data), std::chrono::steady_clock::now()};
                    while (!state->buffer.empty() &&
                           (full() || state->options.overflow_policy == OverflowPolicy::Latest)) {
                        size_t bytes = state->buffer.front().data.size();
                        stats.bytes -= bytes;
                        drop(bytes);
                        state->buffer.pop_front();
                    }
                    state->buffer.push_back(std::move(frame));
                    stats.messages = state->buffer.size();
                    stats.bytes += payload.size();
                    stats.high_water_messages = std::max(stats.high_water_messages, stats.messages);
                    stats.high_water_bytes = std::max(stats.high_water_bytes, stats.bytes);
                }
                state->cv.notify_one();
            } catch (const std::exception& e) {
                spdlog::error("[WorkerZenoh] Input callback failed: {}", e.what());
            }
        });

        if (auto err = std::get_if<z::ErrorMessage>(&sub_var)) {
            std::string msg = std::string(err->as_string_view());
            if (error_out) *error_out = msg;
            spdlog::error("[WorkerZenoh] declare_subscriber('{}') failed: {}", topic, msg);
            return false;
        }

        in->subscriber = std::make_unique<z::Subscriber>(std::get<z::Subscriber>(std::move(sub_var)));
        inputs_.emplace(stream_id, std::move(in));

        spdlog::info("[WorkerZenoh] Subscriber declared: stream '{}' -> topic '{}'", stream_id, topic);
        return true;
    } catch (const std::exception& e) {
        if (error_out) *error_out = e.what();
        spdlog::error("[WorkerZenoh] declare_subscriber('{}') exception: {}", topic, e.what());
        return false;
    }
}

bool WorkerZenohBridge::read(const std::string& stream_id, int timeout_ms, std::vector<char>& out) {
    ReceivedData data;
    if (!read_owned(stream_id, timeout_ms, data)) return false;
    if (data.retained) {
        auto bytes = data.view();
        out.assign(bytes.begin(), bytes.end());
    } else out = std::move(data.owned);
    return true;
}

bool WorkerZenohBridge::read_owned(const std::string& stream_id, int timeout_ms, ReceivedData& out) {
    out = ReceivedData{};
    std::shared_ptr<InputStream> in_ptr;
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        auto it = inputs_.find(stream_id);
        if (it == inputs_.end()) {
            spdlog::warn("[WorkerZenoh] Input stream not declared: {}", stream_id);
            return false;
        }
        in_ptr = it->second;
    }

    if (in_ptr->transport == Transport::SHM) {
        std::lock_guard<std::mutex> read_lock(in_ptr->read_mutex);
        // Read directly from the rings without the above-mentioned deque -- the rings themselves are buffers.
        // Another copy is equivalent to an additional copy and an unempted stacking point.
        //
        // read called here outside of input_mutex_: ShmRingBuffer will be blocked until the time has elapsed.
        // If the lock waits, other declare/pending_count on the same Worker will be hung.
        // Consumers are the only readers of the ring (SPSC), so there is no need for additional retortion.
        if (!in_ptr->shm->read(out.owned, timeout_ms)) {
            spdlog::debug("[WorkerZenoh] SHM read('{}') 未取到数据 (超时 {}ms)", stream_id,
                          timeout_ms);
            return false;
        }
        {
            std::lock_guard<std::mutex> buf_lock(in_ptr->state->mutex);
            in_ptr->state->message_count++;
            in_ptr->state->byte_count += out.size();
        }
        spdlog::debug("[WorkerZenoh] 经 SHM 读到 {} 字节，流 '{}'", out.size(), stream_id);
        return true;
    }

    // Waiting for questions with condition variables rather than taking turns: data return as soon as they arrive, and don't waste time on CPU
    std::unique_lock<std::mutex> buf_lock(in_ptr->state->mutex);
    if (in_ptr->state->buffer.empty()) {
        if (timeout_ms <= 0) return false;
        in_ptr->state->cv.wait_for(buf_lock, std::chrono::milliseconds(timeout_ms),
                            [in_ptr] { return in_ptr->state->closed || !in_ptr->state->buffer.empty(); });
    }

    if (in_ptr->state->buffer.empty()) {
        spdlog::debug("[WorkerZenoh] read('{}') timed out after {}ms", stream_id, timeout_ms);
        return false;
    }

    out = std::move(in_ptr->state->buffer.front().data);
    in_ptr->state->stats.bytes -= out.size();
    in_ptr->state->buffer.pop_front();
    in_ptr->state->stats.messages = in_ptr->state->buffer.size();
    spdlog::debug("[WorkerZenoh] Read {} bytes from stream '{}'", out.size(), stream_id);
    return true;
}

size_t WorkerZenohBridge::pending_count(const std::string& stream_id) const {
    std::lock_guard<std::mutex> lock(input_mutex_);
    auto it = inputs_.find(stream_id);
    if (it == inputs_.end()) return 0;
    // The SHM flow is in the ring, the deque is always empty, and reading it will always report 0.
    if (it->second->transport == Transport::SHM) return it->second->shm->pending_count();
    std::lock_guard<std::mutex> buf_lock(it->second->state->mutex);
    return it->second->state->buffer.size();
}

bool WorkerZenohBridge::undeclare(const std::string& stream_id) {
    // Output and input are two separate map (the only port name is in the direction), which are checked one by one.
    // Undo if found and then secure by Shared_ptr the life cycle of the journey read/public.
    {
        std::lock_guard<std::mutex> lock(output_mutex_);
        auto it = outputs_.find(stream_id);
        if (it != outputs_.end()) {
            stop_output(*it->second);
            outputs_.erase(it);
            spdlog::debug("[WorkerZenoh] 已撤销输出流 '{}'", stream_id);
            return true;
        }
    }
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        auto it = inputs_.find(stream_id);
        if (it != inputs_.end()) {
            stop_input(*it->second);
            inputs_.erase(it);
            spdlog::debug("[WorkerZenoh] 已撤销输入流 '{}'", stream_id);
            return true;
        }
    }
    return false;
}

size_t WorkerZenohBridge::max_message_size(const std::string& stream_id) const {
    std::lock_guard<std::mutex> lock(output_mutex_);
    auto it = outputs_.find(stream_id);
    if (it == outputs_.end() || it->second->transport != Transport::SHM || !it->second->shm) return 0;
    size_t cap = it->second->shm->capacity();
    return cap > 4 ? cap - 4 : 0;  // [u32 len] header, see ShmRingBuffer::write
}

WorkerZenohBridge::Transport WorkerZenohBridge::transport_of(const std::string& stream_id) const {
    {
        std::lock_guard<std::mutex> lock(output_mutex_);
        auto it = outputs_.find(stream_id);
        if (it != outputs_.end()) return it->second->transport;
    }
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        auto it = inputs_.find(stream_id);
        if (it != inputs_.end()) return it->second->transport;
    }
    return Transport::ZENOH;
}

WorkerZenohBridge::Stats WorkerZenohBridge::get_stats() const {
    Stats stats;
    {
        std::lock_guard<std::mutex> lock(output_mutex_);
        stats.publishers = outputs_.size();
        for (const auto& [id, out] : outputs_) {
            stats.messages_published += out->message_count;
            stats.bytes_published += out->byte_count;
            if (out->transport == Transport::SHM) {
                stats.shm_publishers++;
                stats.shm_dropped += out->dropped;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        stats.subscribers = inputs_.size();
        for (const auto& [id, in] : inputs_) {
            if (in->transport == Transport::SHM) stats.shm_subscribers++;
            std::lock_guard<std::mutex> buf_lock(in->state->mutex);
            stats.messages_received += in->state->message_count;
            stats.bytes_received += in->state->byte_count;
            stats.queued_messages += in->state->stats.messages;
            stats.queued_bytes += in->state->stats.bytes;
            stats.queue_dropped += in->state->stats.dropped;
        }
    }
    return stats;
}

std::map<std::string, WorkerZenohBridge::InputQueueStats> WorkerZenohBridge::input_queue_stats() const {
    std::map<std::string, InputQueueStats> result;
    std::lock_guard<std::mutex> lock(input_mutex_);
    for (const auto& [id, in] : inputs_) {
        if (in->transport != Transport::ZENOH) continue;
        std::lock_guard<std::mutex> buffer_lock(in->state->mutex);
        auto stats = in->state->stats;
        if (!in->state->buffer.empty())
            stats.oldest_age_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - in->state->buffer.front().received).count();
        result.emplace(id, stats);
    }
    return result;
}

// =============================================================================
// Signal transtask is complete.
// =============================================================================

bool WorkerZenohBridge::subscribe_signal(const std::string& signal_topic, std::string* error_out) {
    std::lock_guard<std::mutex> session_lock(session_mutex_);
    if (!session_) {
        std::string msg = "Zenoh session not open";
        if (error_out) *error_out = msg;
        return false;
    }

    std::lock_guard<std::mutex> lock(signal_mutex_);

    // → etc.: If already subscribed, return successfully
    if (signal_subscribers_.find(signal_topic) != signal_subscribers_.end()) {
        return true;
    }

    try {
        auto sub_var = session_->declare_subscriber(signal_topic, [this](const zenoh::Sample& sample) {
            try {
                // Use the right Zenoh API to get payload
                std::string_view sv = sample.get_payload().as_string_view();
                std::string data(sv.data(), sv.size());

                // Get topic from sample actually received (not a subscriber wildcard topic)
                std::string actual_topic = std::string(sample.get_keyexpr().as_string_view());

                // Extract signal name from topic
                // Format: r2r/signal/{session_id}/ {step_id}/ {signal_name}
                std::string signal_name;
                size_t last_slash = actual_topic.rfind('/');
                if (last_slash != std::string::npos) {
                    signal_name = actual_topic.substr(last_slash + 1);
                } else {
                    signal_name = actual_topic;
                }

                // Get Timetamps
                uint64_t timestamp_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::system_clock::now().time_since_epoch()
                ).count();

                // Queue
                {
                    std::lock_guard<std::mutex> queue_lock(signal_mutex_);
                    // A process-wide subscription sees all sessions, even when
                    // this worker is idle. Do not let unrelated traffic grow
                    // an unbounded resident queue (oldest signals expire).
                    constexpr size_t kMaxPendingSignals = 4096;
                    if (signal_queue_.size() >= kMaxPendingSignals) {
                        signal_queue_.pop_front();
                        ++dropped_signal_count_;
                        if (dropped_signal_count_ == 1 || dropped_signal_count_ % 1024 == 0)
                            spdlog::warn("[WorkerZenoh] Signal queue full; dropped {} oldest signals",
                                         dropped_signal_count_);
                    }
                    signal_queue_.push_back({actual_topic, signal_name, data, timestamp_us});
                }
                signal_cv_.notify_one();

                spdlog::debug("[WorkerZenoh] ✓ Received signal on topic '{}', signal_name='{}': {} bytes",
                            actual_topic, signal_name, data.size());
            } catch (const std::exception& e) {
                spdlog::error("[WorkerZenoh] Signal callback error: {}", e.what());
            }
        });

        // Check for successful creation of subscriber
        if (auto* sub = std::get_if<zenoh::Subscriber>(&sub_var)) {
            signal_subscribers_[signal_topic] = std::make_unique<zenoh::Subscriber>(std::move(*sub));
            spdlog::info("[WorkerZenoh] Subscribed to signal topic: {}", signal_topic);
            return true;
        } else if (auto* err = std::get_if<zenoh::ErrorMessage>(&sub_var)) {
            std::string msg = std::string("Failed to create subscriber: ") + std::string(err->as_string_view());
            if (error_out) *error_out = msg;
            spdlog::error("[WorkerZenoh] {}", msg);
            return false;
        } else {
            std::string msg = "Failed to create subscriber (unknown error)";
            if (error_out) *error_out = msg;
            spdlog::error("[WorkerZenoh] {}", msg);
            return false;
        }

    } catch (const std::exception& e) {
        std::string msg = std::string("Failed to subscribe signal: ") + e.what();
        if (error_out) *error_out = msg;
        spdlog::error("[WorkerZenoh] {}", msg);
        return false;
    }
}

bool WorkerZenohBridge::wait_signal(const std::string& signal_name, int timeout_ms,
                                    std::string* out_data) {
    spdlog::info("[WorkerZenoh] wait_signal: waiting for '{}'", signal_name);

    auto start_time = std::chrono::steady_clock::now();
    auto deadline = (timeout_ms < 0)
        ? std::chrono::steady_clock::time_point::max()
        : start_time + std::chrono::milliseconds(timeout_ms);

    const auto dot = signal_name.find('.');
    const auto wanted_name = dot == std::string::npos ? signal_name : signal_name.substr(dot + 1);
    const auto prefix = current_session_id_.empty() ? std::string("r2r/signal/") : "r2r/signal/" + current_session_id_ + "/";
    const auto wanted_topic = dot == std::string::npos ? std::string() : prefix + signal_name.substr(0, dot) + "/" + wanted_name;

    std::unique_lock<std::mutex> lock(signal_mutex_);
    spdlog::debug("[WorkerZenoh] wait_signal: checking Zenoh queue, size={}", signal_queue_.size());

    // Waiting for a match to reach the queue
    while (true) {
        // Find a matching signal
        for (auto it = signal_queue_.begin(); it != signal_queue_.end(); ++it) {
            spdlog::debug("[WorkerZenoh] wait_signal: comparing '{}' with queue item '{}'",
                         signal_name, it->signal_name);
            if (it->signal_name == wanted_name && it->topic.compare(0, prefix.size(), prefix) == 0 &&
                (wanted_topic.empty() || it->topic == wanted_topic)) {
                // Finds a match, removes and returns
                if (out_data) {
                    try {
                        const auto wire = nlohmann::json::parse(it->data);
                        *out_data = wire.is_object() && wire.value("schema_version", "") == "r2r.signal.v2"
                            ? wire.at("data").dump() : it->data;
                    } catch (...) { *out_data = it->data; }
                }
                signal_queue_.erase(it);
                spdlog::info("[WorkerZenoh] wait_signal: ✓ found '{}' in Zenoh queue", signal_name);
                return true;
            }
        }

        // Check timeout
        if (std::chrono::steady_clock::now() >= deadline) {
            spdlog::info("[WorkerZenoh] wait_signal: timeout waiting for '{}'", signal_name);
            return false;  // Timeout
        }

        // There's no match in the queue. Wait for the new signal to arrive.
        if (timeout_ms < 0) {
            // Infinite waiting.
            spdlog::debug("[WorkerZenoh] wait_signal: no match, waiting indefinitely...");
            signal_cv_.wait(lock);
        } else {
            // Timeout limit
            spdlog::debug("[WorkerZenoh] wait_signal: no match, waiting with timeout...");
            signal_cv_.wait_until(lock, deadline);
        }
    }
}

// -------------------------------------------------------------------------
// Shared Memory Signal Queue Management
// -------------------------------------------------------------------------

ShmSignalQueue* WorkerZenohBridge::get_or_create_shm_signal_queue(const std::string& session_id, bool create) {
    std::lock_guard<std::mutex> lock(shm_signal_mutex_);

    // Check if it exists.
    auto it = shm_signal_queues_.find(session_id);
    if (it != shm_signal_queues_.end()) {
        return it->second;
    }

    // Create or open a shared memory Queue
    ShmSignalQueue* queue = ShmSignalQueue::open(session_id, ShmSignalQueue::DEFAULT_CAPACITY, create);
    if (queue) {
        shm_signal_queues_[session_id] = queue;
        spdlog::info("[WorkerZenoh] {} shared memory signal queue for session '{}'",
                     create ? "Created" : "Opened", session_id);
    } else {
        spdlog::warn("[WorkerZenoh] Failed to {} shared memory signal queue for session '{}'",
                     create ? "create" : "open", session_id);
    }

    return queue;
}

void WorkerZenohBridge::set_signal_session(const std::string& session_id) {
    current_session_id_ = session_id;
    spdlog::debug("[WorkerZenoh] Set signal session to '{}'", session_id);
}

}  // namespace r2r::core

// ---------------------------------------------------------------------------
// @r2r.blob out-of-band path
// ---------------------------------------------------------------------------

namespace r2r::core {

std::string WorkerZenohBridge::serve_blob(const std::string& data, std::string* error_out) {
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        if (!session_) {
            if (error_out) *error_out = "Zenoh session not open";
            return "";
        }
        if (!blob_queryable_) {
            const char* node = std::getenv("R2R_NODE_UUID");
            // keyexpr does not allow chunk (see zenoh keyexpr empty chunk transboundary restoration), nodal name is omitted to the table.
            blob_prefix_ = "r2r/wblob/" + std::string(node && *node ? node : "local") + "/" +
                           std::to_string(::getpid());
            try {
                auto q = session_->declare_queryable(
                    blob_prefix_ + "/*", [this](const z::Query& query) { on_blob_query(query); });
                if (auto err = std::get_if<z::ErrorMessage>(&q)) {
                    if (error_out) *error_out = std::string(err->as_string_view());
                    return "";
                }
                blob_queryable_ = std::make_unique<z::Queryable>(std::get<z::Queryable>(std::move(q)));
                spdlog::info("[WorkerZenoh] blob 旁路已就绪: {}/*", blob_prefix_);
            } catch (const std::exception& e) {
                if (error_out) *error_out = e.what();
                return "";
            }
        }
    }

    const size_t cap = env_size("R2R_BLOB_CACHE_MB", 512, 1u << 20);
    const auto ttl = std::chrono::seconds(env_size("R2R_BLOB_TTL_S", 120, 1));
    if (data.size() > cap) {
        if (error_out)
            *error_out = "blob " + std::to_string(data.size()) + " 字节超过缓存上限 " + std::to_string(cap);
        return "";
    }

    std::lock_guard<std::mutex> lock(blob_mutex_);
    auto now = std::chrono::steady_clock::now();
    while (!served_blobs_.empty()) {
        auto& oldest = served_blobs_.begin()->second;
        if (now - oldest.created <= ttl && served_bytes_ + data.size() <= cap) break;
        served_bytes_ -= oldest.data.size();
        served_blobs_.erase(served_blobs_.begin());
    }
    uint64_t id = ++blob_seq_;
    served_bytes_ += data.size();
    served_blobs_.emplace(id, ServedBlob{data, now});
    return blob_prefix_ + "/" + std::to_string(id);
}

bool WorkerZenohBridge::lookup_served_blob(const std::string& key, std::string& out) const {
    auto slash = key.rfind('/');
    if (slash == std::string::npos) return false;
    uint64_t id = std::strtoull(key.c_str() + slash + 1, nullptr, 10);
    std::lock_guard<std::mutex> lock(blob_mutex_);
    auto it = served_blobs_.find(id);
    if (it == served_blobs_.end()) return false;
    out = it->second.data;
    return true;
}

void WorkerZenohBridge::on_blob_query(const z::Query& query) {
    // Zenoh return thread; query is valid only in return, so synchronized response
    std::string key(query.get_keyexpr().as_string_view());
    std::string data, reply;
    if (lookup_served_blob(key, data)) {
        reply.reserve(data.size() + 1);
        reply.push_back(kBlobOk);
        reply += data;
    } else {
        reply = std::string(1, kBlobErr) + "blob 不存在或已过期（TTL/缓存上限淘汰）: " + key;
    }
    // Cross-node load encryption, same session key as flow
    std::string wire = encrypt_payload(reply);
    query.reply(query.get_keyexpr(), z::BytesView(wire.data(), wire.size()));
}

bool WorkerZenohBridge::fetch_blob(const std::string& key, int timeout_ms, std::string& out,
                                   std::string* error_out, size_t max_bytes) {
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        if (!blob_prefix_.empty() && key.compare(0, blob_prefix_.size() + 1, blob_prefix_ + "/") == 0) {
            if (lookup_served_blob(key, out)) {
                if (!max_bytes || out.size() <= max_bytes) return true;
                out.clear();
                if (error_out) *error_out = "blob exceeds receive budget";
                return false;
            }
            if (error_out) *error_out = "blob 不存在或已过期: " + key;
            return false;
        }
    }

    std::string wire;
    bool got = false;
    try {
        z::GetOptions options;
        options.set_consolidation(z::ConsolidationMode::Z_CONSOLIDATION_MODE_NONE);
        options.set_timeout_ms(static_cast<uint64_t>(timeout_ms > 0 ? timeout_ms : 1));
        options.set_target(z::QueryTarget::Z_QUERY_TARGET_BEST_MATCHING);
        auto [send_cb, recv_cb] = z::reply_fifo_new(2);
        {
            std::lock_guard<std::mutex> lock(session_mutex_);
            if (!session_) {
                if (error_out) *error_out = "Zenoh session not open";
                return false;
            }
            session_->get(key, "", std::move(send_cb), options);
        }
        z::Reply reply(nullptr);
        while (true) {
            recv_cb(reply);  // Block to answer or get timeout end
            if (!reply.check()) break;
            if (got || !reply.is_ok()) continue;
            auto result = reply.get();
            if (!std::holds_alternative<z::Sample>(result)) continue;
            auto sample = std::get<z::Sample>(std::move(result));
            auto sv = sample.get_payload().as_string_view();
            if (max_bytes && sv.size() > max_bytes && sv.size() - max_bytes > 1024) {
                if (error_out) *error_out = "blob reply exceeds receive budget";
                return false;
            }
            wire.assign(sv.data(), sv.size());
            got = true;
            break;
        }
    } catch (const std::exception& e) {
        if (error_out) *error_out = std::string("blob 拉取异常: ") + e.what();
        return false;
    }
    if (!got) {
        if (error_out) *error_out = "blob 拉取超时（" + std::to_string(timeout_ms) + "ms，生产端 Worker 可能已退出）: " + key;
        return false;
    }
    std::string plain;
    if (!decrypt_payload(wire, plain) || plain.empty()) {
        if (error_out) *error_out = "blob 应答无法解密: " + key;
        return false;
    }
    if (plain[0] != kBlobOk) {
        if (error_out) *error_out = plain.substr(1);
        return false;
    }
    if (max_bytes && plain.size() - 1 > max_bytes) {
        if (error_out) *error_out = "blob exceeds receive budget";
        return false;
    }
    out.assign(plain, 1, std::string::npos);
    return true;
}

size_t WorkerZenohBridge::served_blob_count() const {
    std::lock_guard<std::mutex> lock(blob_mutex_);
    return served_blobs_.size();
}

size_t WorkerZenohBridge::served_blob_bytes() const {
    std::lock_guard<std::mutex> lock(blob_mutex_);
    return served_bytes_;
}


namespace {
constexpr size_t kRpcMaxBytes = 4 * 1024 * 1024;
bool valid_rpc_key(const std::string& key) {
    return key.rfind("r2r/ros2/", 0) == 0 && key.size() <= 512 && key.back() != '/' &&
        key.find("//") == std::string::npos && key.find_first_of("*?#$ \t\r\n") == std::string::npos;
}
}

std::shared_ptr<AuthManager> WorkerZenohBridge::rpc_auth(const std::string& path) {
    if (path.empty()) return {};
    std::lock_guard<std::mutex> lock(rpc_mutex_);
    auto found = rpc_auth_.find(path);
    if (found != rpc_auth_.end()) return found->second;
    struct stat info{};
    if (stat(path.c_str(), &info) || !S_ISREG(info.st_mode) || info.st_size < 1 || info.st_size > 65536)
        throw std::runtime_error("invalid RPC secret file");
    std::ifstream file(path, std::ios::binary);
    std::string secret((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (!file.eof() && file.fail()) throw std::runtime_error("cannot read RPC secret file");
    while (!secret.empty() && (secret.back() == '\n' || secret.back() == '\r')) secret.pop_back();
    if (secret.empty()) throw std::runtime_error("empty RPC secret");
    auto auth = std::make_shared<AuthManager>(secret, 300);
    rpc_auth_[path] = auth;
    return auth;
}

void WorkerZenohBridge::expire_rpc(RpcEndpoint& endpoint) {
    const auto now = std::chrono::steady_clock::now();
    for (auto it = endpoint.pending.begin(); it != endpoint.pending.end();) {
        if (now >= it->second->expires) {
            endpoint.bytes -= it->second->payload_size;
            it = endpoint.pending.erase(it);
        } else ++it;
    }
    endpoint.ready.erase(std::remove_if(endpoint.ready.begin(), endpoint.ready.end(),
        [&](uint64_t id) { return !endpoint.pending.count(id); }), endpoint.ready.end());
}

bool WorkerZenohBridge::declare_rpc(const std::string& key,const std::string& secret_file,size_t max_pending,std::string* error_out) {
    return declare_rpc(key,secret_file,max_pending,error_out,false);
}
bool WorkerZenohBridge::declare_rpc(const std::string& key, const std::string& secret_file,
                                    size_t max_pending, std::string* error_out,bool local) {
    try {
        if (!valid_rpc_key(key) || max_pending < 1 || max_pending > 1024)
            throw std::runtime_error("invalid RPC endpoint or capacity");
        auto state = std::make_shared<RpcEndpoint>();
        state->limit = max_pending;
        state->auth = rpc_auth(secret_file);
        if(local){state->local=std::make_unique<LocalRpcServer>();if(!state->local->available())state->local.reset();}
        std::lock_guard<std::mutex> endpoints_lock(rpc_mutex_);
        if (rpc_endpoints_.count(key)) throw std::runtime_error("RPC endpoint already declared");
        std::lock_guard<std::mutex> session_lock(session_mutex_);
        if (!session_) throw std::runtime_error("Zenoh session not open");
        auto resource = session_->declare_queryable(key, [this, state, key](const zenoh::Query& query) {
            const auto parameters = query.get_parameters().as_string_view();
            if (parameters.size() != 38 || parameters.substr(0, 6) != "nonce=" ||
                parameters.substr(6).find_first_not_of("0123456789abcdef") != std::string_view::npos) return;
            const auto payload = query.get_value().get_payload().as_string_view();
            if (payload.size() > kRpcMaxBytes + 2048) return;
            std::string plain;
            if (!decrypt_payload(payload, plain)) return;
            const std::string selector = key + "?" + std::string(parameters);
            if (state->auth) {
                std::string decoded, sender;
                if (!state->auth->open_rpc(selector, plain, decoded, sender)) return;
                plain = std::move(decoded);
            }
            if (plain.size() > kRpcMaxBytes) return;
            auto pending = std::make_shared<PendingRpc>(query);
            pending->payload_size=plain.size();
            pending->payload = std::move(plain);
            pending->selector = selector;
            pending->expires = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            std::lock_guard<std::mutex> lock(state->mutex);
            expire_rpc(*state);
            if (state->closed || state->pending.size() >= state->limit ||
                state->bytes + pending->payload.size() > 16 * kRpcMaxBytes) return;
            const auto id = ++state->sequence;
            state->bytes += pending->payload.size();
            state->pending.emplace(id, std::move(pending));
            state->ready.push_back(id);
            state->changed.notify_one();if(state->local)state->local->wake();
        });
        if (!std::holds_alternative<zenoh::Queryable>(resource)) throw std::runtime_error("RPC declaration failed");
        state->queryable = std::make_unique<zenoh::Queryable>(std::get<zenoh::Queryable>(std::move(resource)));
        rpc_endpoints_[key] = std::move(state);
        return true;
    } catch (const std::exception& error) {
        if (error_out) *error_out = error.what();
        return false;
    }
}

nlohmann::json WorkerZenohBridge::local_rpc_address(const std::string& key) {
    std::lock_guard<std::mutex> lock(rpc_mutex_);auto found=rpc_endpoints_.find(key);
    if(found==rpc_endpoints_.end() || !found->second->local)return nullptr;
    auto address=found->second->local->address();address["key"]=key;return address;
}
bool WorkerZenohBridge::receive_rpc(const std::string& key, int timeout_ms, RpcMessage& message) {
    std::shared_ptr<RpcEndpoint> state;
    { std::lock_guard<std::mutex> lock(rpc_mutex_);
      auto found = rpc_endpoints_.find(key);if(found == rpc_endpoints_.end()) return false;state = found->second; }
    std::unique_lock<std::mutex> reader(state->reader_mutex);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(std::clamp(timeout_ms,0,60000));
    do {
        {std::unique_lock<std::mutex> lock(state->mutex);expire_rpc(*state);
         if(!state->local)state->changed.wait_until(lock,deadline,[&]{return state->closed || !state->ready.empty();});
         if(state->closed)return false;
         if(!state->ready.empty()) {
             message.id=state->ready.front();state->ready.pop_front();message.payload=std::move(state->pending.at(message.id)->payload);return true;
         }}
        if(!state->local)return false;
        LocalRpcMessage local;
        const auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
        if(state->local->receive(int(std::max<int64_t>(0,remaining)),local)) {
            std::string plain;
            if(crypto::is_encrypted_frame(local.payload)) {
                if(!decrypt_payload(std::string_view(local.payload),plain))continue;
            } else plain=std::move(local.payload);
            const auto selector=key+"?nonce="+local.nonce;
            if(state->auth) {std::string decoded,sender;if(!state->auth->open_rpc(selector,plain,decoded,sender))continue;plain=std::move(decoded);}
            if(plain.size()>kRpcMaxBytes)continue;
            auto pending=std::make_shared<PendingRpc>(std::move(local.connection));pending->payload_size=plain.size();pending->selector=selector;
            pending->expires=std::chrono::steady_clock::now()+std::chrono::seconds(60);
            std::lock_guard<std::mutex> lock(state->mutex);expire_rpc(*state);
            if(state->closed)return false;
            if(state->pending.size()>=state->limit || state->bytes+plain.size()>16*kRpcMaxBytes)continue;
            message.id=++state->sequence;message.payload=std::move(plain);state->bytes+=pending->payload_size;
            state->pending.emplace(message.id,std::move(pending));return true;
        }
    }while(std::chrono::steady_clock::now()<deadline);
    return false;
}

bool WorkerZenohBridge::reply_rpc(const std::string& key, uint64_t id, const std::string& payload) {
    if (payload.size() > kRpcMaxBytes) throw std::runtime_error("RPC response exceeds 4 MiB");
    std::shared_ptr<RpcEndpoint> state;
    { std::lock_guard<std::mutex> lock(rpc_mutex_);
      auto found = rpc_endpoints_.find(key);
      if (found == rpc_endpoints_.end()) return false;
      state = found->second; }
    std::shared_ptr<PendingRpc> pending;
    { std::lock_guard<std::mutex> lock(state->mutex);
      auto found = state->pending.find(id);
      if (found == state->pending.end()) return false;
      pending = std::move(found->second);
      state->bytes -= pending->payload_size; state->pending.erase(found); }
    std::string authenticated;
    std::string_view plain=payload;
    if(state->auth){authenticated=state->auth->seal_rpc(pending->selector+"/reply","ros2_bridge",payload);plain=authenticated;}
    auto encrypted=encrypted_payload(plain);
    const std::string_view wire=encrypted?std::string_view(*encrypted):plain;
    if(pending->local)return pending->local->reply(wire);
    const auto query = z_query_loan(&pending->query);
    return z_query_reply(&query, zenoh::KeyExprView(key), reinterpret_cast<const uint8_t*>(wire.data()), wire.size(), nullptr) == 0;
}

bool WorkerZenohBridge::query_rpc_local(const std::string& key,const std::string& payload,int timeout_ms,std::string& reply,
                                       const nlohmann::json& address,const std::string& secret_file,std::string* error_out) {
    bool sent=false;
    try {
        if(!valid_rpc_key(key) || payload.size()>kRpcMaxBytes || timeout_ms<1 || timeout_ms>60000)throw std::runtime_error("invalid RPC query or timeout");
        if(!address.is_object() || address.value("key",std::string())!=key)return query_rpc(key,payload,timeout_ms,reply,secret_file,error_out);
        auto auth=rpc_auth(secret_file);unsigned char random[16];
        if(RAND_bytes(random,sizeof(random))!=1)throw std::runtime_error("RPC nonce generation failed");
        std::string nonce;nonce.reserve(32);for(auto byte:random){nonce+="0123456789abcdef"[byte>>4];nonce+="0123456789abcdef"[byte&15];}
        const auto selector=key+"?nonce="+nonce;
        std::string authenticated;std::string_view plain=payload;
        if(auth){authenticated=auth->seal_rpc(selector,"ros2_client",payload);plain=authenticated;}
        auto encrypted=encrypted_payload(plain);const auto wire=encrypted?std::string_view(*encrypted):plain;
        {std::lock_guard<std::mutex> lock(session_mutex_);if(!session_)throw std::runtime_error("Zenoh session not open");}
        std::shared_ptr<LocalRpcClient> client;
        {std::lock_guard<std::mutex> lock(rpc_mutex_);if(!local_rpc_client_)local_rpc_client_=std::make_shared<LocalRpcClient>();client=local_rpc_client_;}
        std::string response,error;
        const auto local_started=std::chrono::steady_clock::now();
        const bool delivered=client->exchange(address,nonce,wire,timeout_ms,response,sent,error);
        if(sent)++local_rpc_calls_;
        if(!delivered) {
            if(!sent) {
                const auto spent=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-local_started).count();
                if(spent>=timeout_ms)throw std::runtime_error("local RPC connection timed out before request transmission");
                ++local_rpc_fallbacks_;return query_rpc(key,payload,timeout_ms-int(spent),reply,secret_file,error_out);
            }
            throw std::runtime_error(error.empty()?"local RPC failed; outcome may be unknown":error);
        }
        std::string decoded;
        if(crypto::is_encrypted_frame(response)) {
            if(!decrypt_payload(std::string_view(response),decoded))throw std::runtime_error("local RPC reply decryption failed; outcome may be unknown");
        } else decoded=std::move(response);
        if(auth){std::string verified,sender;if(!auth->open_rpc(selector+"/reply",decoded,verified,sender))throw std::runtime_error("local RPC reply authentication failed; outcome may be unknown");decoded=std::move(verified);}
        if(decoded.size()>kRpcMaxBytes)throw std::runtime_error("RPC response exceeds limit");
        reply=std::move(decoded);return true;
    }catch(const std::exception& error){if(error_out)*error_out=error.what();return false;}
}

bool WorkerZenohBridge::query_rpc(const std::string& key, const std::string& payload, int timeout_ms,
                                  std::string& reply, const std::string& secret_file, std::string* error_out) {
    try {
        if (!valid_rpc_key(key) || payload.size() > kRpcMaxBytes || timeout_ms < 1 || timeout_ms > 60000)
            throw std::runtime_error("invalid RPC query or timeout");
        ++zenoh_rpc_calls_;
        auto auth = rpc_auth(secret_file);
        unsigned char random[16];
        if (RAND_bytes(random, sizeof(random)) != 1) throw std::runtime_error("RPC nonce generation failed");
        std::string params = "nonce=";
        for (auto c : random) { params += "0123456789abcdef"[c >> 4]; params += "0123456789abcdef"[c & 15]; }
        const auto selector = key + "?" + params;
        std::string authenticated;
        std::string_view plain_payload=payload;
        if(auth){authenticated=auth->seal_rpc(selector,"ros2_client",payload);plain_payload=authenticated;}
        auto encrypted=encrypted_payload(plain_payload);
        const std::string_view wire=encrypted?std::string_view(*encrypted):plain_payload;
        zenoh::GetOptions options;
        options.set_timeout_ms(timeout_ms).set_consolidation(zenoh::ConsolidationMode::Z_CONSOLIDATION_MODE_NONE);
        options.set_target(zenoh::QueryTarget::Z_QUERY_TARGET_ALL);
        options.set_value(zenoh::Value(zenoh::BytesView(wire.data(), wire.size())));
        auto [send, receive] = zenoh::reply_fifo_new(4);
        { std::lock_guard<std::mutex> lock(session_mutex_);
          if (!session_) throw std::runtime_error("Zenoh session not open");
          session_->get(key, params.c_str(), std::move(send), options); }
        zenoh::Reply value(nullptr);
        bool got = false;
        while (true) {
            receive(value);
            if (!value.check()) break;
            if (!value.is_ok()) continue;
            auto result = value.get();
            if (!std::holds_alternative<zenoh::Sample>(result)) continue;
            auto sample = std::get<zenoh::Sample>(std::move(result));
            const auto bytes = sample.get_payload().as_string_view();
            if (bytes.size() > kRpcMaxBytes + 2048) throw std::runtime_error("RPC response exceeds limit");
            std::string plain;
            if (!decrypt_payload(bytes, plain)) continue;
            if (auth) {
                std::string decoded, sender;
                if (!auth->open_rpc(selector + "/reply", plain, decoded, sender)) continue;
                plain = std::move(decoded);
            }
            if (got) throw std::runtime_error("multiple ROS bridge servers use the same endpoint");
            reply = std::move(plain); got = true;
        }
        if (!got) throw std::runtime_error("ROS bridge unavailable or RPC timed out; outcome may be unknown");
        return true;
    } catch (const std::exception& error) {
        if (error_out) *error_out = error.what();
        return false;
    }
}

void WorkerZenohBridge::undeclare_rpc(const std::string& key) {
    std::shared_ptr<RpcEndpoint> state;
    { std::lock_guard<std::mutex> lock(rpc_mutex_);
      auto found = rpc_endpoints_.find(key);
      if (found == rpc_endpoints_.end()) return;
      state = std::move(found->second); rpc_endpoints_.erase(found); }
    { std::lock_guard<std::mutex> lock(state->mutex);
      state->closed = true; state->pending.clear(); state->ready.clear(); state->bytes = 0; }
    state->changed.notify_all();if(state->local)state->local->wake();
    state->queryable.reset();
}

void WorkerZenohBridge::release_rpc() {
    std::vector<std::string> keys;
    {std::lock_guard<std::mutex> lock(rpc_mutex_);local_rpc_client_.reset();}
    { std::lock_guard<std::mutex> lock(rpc_mutex_);
      for (const auto& item : rpc_endpoints_) keys.push_back(item.first); }
    for (const auto& key : keys) undeclare_rpc(key);
}

}  // namespace r2r::core
