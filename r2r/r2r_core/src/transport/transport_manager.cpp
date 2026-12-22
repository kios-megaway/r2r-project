#include "r2r/transport/transport_manager.hpp"
#include "r2r/transport/zenoh_transport.hpp"
#include <r2r/core/memory_store.hpp>
#include "r2r.pb.h"
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>
#include <queue>
#include <condition_variable>
#include <mutex>
#include <openssl/sha.h>
#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <iomanip>
#include <sstream>
#include <ctime>

namespace r2r::transport {

class SharedMemoryChannel {
public:
    void push(std::string_view data) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (queue_.size() > 60) queue_.pop();
            auto vec_ptr = std::make_shared<std::vector<uint8_t>>(data.begin(), data.end());
            queue_.push(vec_ptr);
        }
        cv_.notify_all();
    }

    std::vector<uint8_t> pop(int timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this]{ return !queue_.empty(); })) {
            auto data = queue_.front();
            queue_.pop();
            return *data;
        }
        return {};
    }

private:
    std::queue<std::shared_ptr<std::vector<uint8_t>>> queue_;
    std::mutex mutex_;
    std::condition_variable cv_;
};

class ZenohInputStream : public r2r::core::IInputStream {
public:
    ZenohInputStream(std::shared_ptr<SharedMemoryChannel> ch) : channel_(ch) {}
    std::vector<uint8_t> read(int timeout_ms) override {
        if(channel_) return channel_->pop(timeout_ms);
        return {};
    }
    void close() override { channel_.reset(); }
private:
    std::shared_ptr<SharedMemoryChannel> channel_;
};

class ZenohOutputStream : public r2r::core::IOutputStream {
public:
    ZenohOutputStream(ZenohTransport* z, const std::string& topic) : z_(z), topic_(topic) {}
    bool write(const std::vector<uint8_t>& data) override {
        if(z_) z_->publish_stream(topic_, data);
        return true;
    }
    void close() override { }
private:
    ZenohTransport* z_;
    std::string topic_;
};

// =============================================================================
// TransportManager Implementation
// =============================================================================

TransportManager::TransportManager(const r2r::TransportConfig& config, int bidding_window_ms, int /*unused*/, std::shared_ptr<r2r::core::R2RContext> context)
    : context_(context), local_uid_(context->manifest().uuid) {

    spdlog::info("Initializing Zenoh Transport Manager...");

    std::vector<std::string> endpoints = config.zenoh_endpoints;
    std::string mode = config.zenoh_mode;

    // [ fixes ] to get interface_ip from config and pass it to ZenohTransport
    std::string listen_ip = config.interface_ip;

    // Construct function parameters to correspond to ZenohTransport:
    // (mode, endpoints, listen_ip, local_uuid, bidding_window_ms, ctx)
    zenoh_layer_ = std::make_unique<ZenohTransport>(
        mode, endpoints, listen_ip, local_uid_, bidding_window_ms, context,
        config.zenoh_listen_port, config.zenoh_listen, config
    );

    r2r::core::PrimitiveContext::set_tunnel_factory(
        [this](const r2r::DataTunnelConfig& cfg) -> std::shared_ptr<r2r::core::IOutputStream> {
            return std::make_shared<ZenohOutputStream>(zenoh_layer_.get(), cfg.topic);
        },
        [this](const r2r::DataTunnelConfig& cfg) -> std::shared_ptr<r2r::core::IInputStream> {
            auto channel = std::make_shared<SharedMemoryChannel>();
            this->zenoh_layer_->subscribe_stream(cfg.topic,
                [channel](const std::string&, std::string_view data) {
                    channel->push(data);
                }
            );
            return std::make_shared<ZenohInputStream>(channel);
        }
    );
}

TransportManager::~TransportManager() { stop(); }

void TransportManager::start() {
    if (!zenoh_layer_) return;

    // The fourth parameter is blob (reconstructed from the temporary storage area by the transfer layer) as it is called.
    // None of the words (__bid_request_/_manifest_/_dispatch_) are in place, blob, or __bid_request_/ __dispatch_.
    // Only the branch of the user's primitive needs to be downloaded.
    zenoh_layer_->register_rpc_handler([this](const std::string& prim, const std::string& params, const std::string& caller, const std::vector<r2r::Blob>& blobs) {

        if (!context_->project_ready() &&
            (prim == "__bid_request__" || prim == "__dispatch__" || prim == "__dispatch_bound_v1__" || prim == "__dispatch_graph_v2__" ||
             prim == "__session_start__" || prim.rfind("__", 0) != 0))
            return r2r::core::ExecutionResult::error("Node not ready (project loading/failed)");
        if (prim == "__bid_request__" && bid_handler_) {
            try {
                auto j = nlohmann::json::parse(params);
                r2r::collab::TaskRequest req;

                req.task_id = j.value("tid", "");
                req.model_selector = j.value("model", "");
                req.estimated_flops = j.value("flops", 0.0);
                req.energy_cost_joule = j.value("energy", 0.0);
                req.max_latency_ms = j.value("latency", 500.0);
                req.ttl = j.value("ttl", 0);
                req.original_requester_uid = j.value("orig", caller);
                req.preferred_backend = j.value("backend", "");
                req.allow_primitive_transfer=j.value("provision",false);
                req.primitive_lock=j.value("primitive_lock",nlohmann::json());

                spdlog::debug("[Transport] Bid Request for Task: {}", req.task_id);

                if (j.contains("tags")) {
                    for (const auto& tag : j["tags"]) req.semantic_tags.push_back(tag);
                }
                if (j.contains("reqs")) {
                    for (auto& [k, v] : j["reqs"].items()) req.requirements[k] = v.get<std::string>();
                }

                auto bid = bid_handler_(req, caller);

                if (bid.score <= silent_threshold_) {
                    return r2r::core::ExecutionResult{false, "Silent Drop", 100, {}};
                }

                nlohmann::json res_j;
                res_j["score"] = bid.score;
                res_j["impl"] = bid.proposed_impl;
                res_j["profile"] = bid.proposed_profile;
                return r2r::core::ExecutionResult::ok("Bid OK", res_j);
            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("Bid Parse Error: ") + e.what());
            }
        }
        else if (prim == "__memory_v1__") {
            if(!context_->config().require_auth)
                return r2r::core::ExecutionResult{false,"remote memory requires authenticated cluster RPC",0,{{"code","UNAUTHORIZED"}}};
            try {
                if(params.size()>2*1048576)throw r2r::core::MemoryError("INVALID_ARGUMENT","memory request exceeds 2 MiB");
                if(!memory_handler_)throw r2r::core::MemoryError("MEMORY_UNAVAILABLE","memory handler unavailable");
                auto request=nlohmann::json::parse(params);
                request["node"]=local_uid_;
                return r2r::core::ExecutionResult::ok("Memory",memory_handler_(request));
            }catch(const r2r::core::MemoryError& error){return r2r::core::ExecutionResult{false,error.what(),0,{{"code",error.code}}};}
            catch(const std::exception& error){return r2r::core::ExecutionResult{false,error.what(),0,{{"code","INVALID_ARGUMENT"}}};}
        }
        else if (prim == "__manifest__" && manifest_provider_) {
            std::string yaml = manifest_provider_();
            nlohmann::json res_j; res_j["yaml"] = yaml;
            return r2r::core::ExecutionResult::ok("Manifest", res_j);
        }
        // - CA Key System (passive); - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
        // Key: CA response only. Request with {auth:{uuid,ts,sig}} (HMAC even if require_auth level)
        // It is also mandatory to verify this call - the key must prove possession of the cluster_secret. It has been verified back to the KEK envelope
        // Current session key. Leave the specified transtask secure: the real key is sealed by KEK and the sniffer cannot be unsolved by KEK.
        else if (prim == "__key_request__") {
            try {
                if (!context_->keys().is_ca()) {
                    return r2r::core::ExecutionResult::error("Not a CA node");
                }
                auto j = nlohmann::json::parse(params);
                // Force HMAC verification (key entry independent of require_auth switches)
                std::string uid = j.value("uuid", std::string(""));
                int64_t ts = j.value("ts", (int64_t)0);
                std::string sig = j.value("sig", std::string(""));
                if (uid.empty() || sig.empty() ||
                    !context_->auth().verify_signature(uid, ts, sig)) {
                    spdlog::warn("[KeyReq] rejected: bad auth from {}", uid.empty() ? caller : uid);
                    return r2r::core::ExecutionResult::error("unauthorized");
                }
                uint32_t kid = context_->keys().current_key_id();
                auto wrapped = context_->keys().wrap_key_for_delivery(kid);
                if (!wrapped) return r2r::core::ExecutionResult::error("No key issued yet");
                nlohmann::json res_j;
                res_j["key_id"] = wrapped->key_id;
                res_j["nonce"] = wrapped->nonce_hex;
                res_j["ct"] = wrapped->ct_hex;
                res_j["tag"] = wrapped->tag_hex;
                spdlog::info("[KeyReq] issued key id={} to {}", wrapped->key_id, uid);
                return r2r::core::ExecutionResult::ok("Key", res_j);
            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("KeyReq Error: ") + e.what());
            }
        }
        // Authentication: Any node sent to challenge, this node uses the current session key against challenge to calculate a HMAC response.
        // The sponsor will recalculate the same kid session key as it owns to prove that this node holds the current valid cluster key.
        else if (prim == "__key_verify__") {
            try {
                auto j = nlohmann::json::parse(params);
                std::string challenge = j.value("challenge", std::string(""));
                uint32_t kid = context_->keys().current_key_id();
                auto key = context_->keys().key_for(kid);
                if (!key) {
                    nlohmann::json res_j; res_j["has_key"] = false; res_j["key_id"] = 0;
                    return r2r::core::ExecutionResult::ok("NoKey", res_j);
                }
                // HMAC-SHA256 (session_key, callenge) is a key certificate.
                unsigned char mac[EVP_MAX_MD_SIZE];
                unsigned int mac_len = 0;
                HMAC(EVP_sha256(), key->data(), static_cast<int>(key->size()),
                     reinterpret_cast<const unsigned char*>(challenge.data()), challenge.size(),
                     mac, &mac_len);
                std::stringstream hex;
                hex << std::hex << std::setfill('0');
                for (unsigned int i = 0; i < mac_len; ++i) hex << std::setw(2) << (int)mac[i];
                nlohmann::json res_j;
                res_j["has_key"] = true;
                res_j["key_id"] = kid;
                res_j["proof"] = hex.str();
                return r2r::core::ExecutionResult::ok("KeyProof", res_j);
            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("KeyVerify Error: ") + e.what());
            }
        }
        // Passive end of cluster time synchronization: two steps to detect + applications.
        //
        // Disassembly into two RPC instead of one: a RPC cannot detect a delay in the rounding and correction at the same time.
        // TRT was not known at the time of sending, and the correction was RTT-dependent. So the first step was to detect the moment of the end with TRTT.
        // The initiating calculates the incremental amount and then calls down the second time.
        else if (prim == "__time_probe__") {
            nlohmann::json res_j;
            // Back to the moment of your own correction. Use get_time_us() instead of the system clock:
            // If the interface has been synchronized before, it will continue to be modified on the basis of the existing offset.
            // Otherwise, the previous correction is calculated over and over again.
            res_j["t"] = context_->time().get_time_us();
            res_j["ntp"] = context_->time().is_ntp_synced();
            res_j["offset"] = context_->time().get_offset_us();
            return r2r::core::ExecutionResult::ok("TimeProbe", res_j);
        }
        else if (prim == "__time_apply__") {
            try {
                auto j = nlohmann::json::parse(params);
                int64_t correction = j.value("corr", 0LL);
                std::string src = j.value("src", "unknown");
                context_->time().apply_correction(correction, src);

                nlohmann::json res_j;
                res_j["offset"] = context_->time().get_offset_us();
                res_j["t"] = context_->time().get_time_us();
                return r2r::core::ExecutionResult::ok("TimeApplied", res_j);
            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("TimeApply Parse Error: ") + e.what());
            }
        }
        else if (prim == "__session_start__") {
            try {
                auto j = nlohmann::json::parse(params);
                const auto sid = j.value("sid", "");
                const auto coordinator = j.value("sch", "");
                // Session-start always carries an RPC sender envelope, even with
                // authentication disabled; with require_auth it is HMAC-verified.
                // Check it against the plan coordinator, rather than trusting
                // only the JSON body or a spoofable broadcast signal.
                if (sid.empty() || coordinator.empty() || caller != coordinator)
                    return r2r::core::ExecutionResult::error("Session start coordinator mismatch");
                {
                    std::lock_guard<std::mutex> lock(session_start_mutex_);
                    if (!session_start_handler_ || !session_start_handler_(sid, coordinator))
                        return r2r::core::ExecutionResult::error("Session is not registered for this coordinator");
                }
                return r2r::core::ExecutionResult::ok("Session started");
            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("Session start error: ") + e.what());
            }
        }
        else if(prim=="__primitive_package_v1__") {
            if(!context_->project_ready())return r2r::core::ExecutionResult::error("Node project is not ready");
            if(context_->config().local_auth && !context_->config().require_auth)
                return r2r::core::ExecutionResult::error("Cluster authentication is required for primitive distribution");
            if(params.size()>256*1024)return r2r::core::ExecutionResult::error("Primitive package request exceeds 256 KiB");
            try {
                std::unique_lock<std::mutex> lock(primitive_package_mutex_,std::try_to_lock);
                if(!lock.owns_lock() || !primitive_package_handler_)return r2r::core::ExecutionResult::error("Primitive package service is unavailable or busy");
                return primitive_package_handler_(nlohmann::json::parse(params));
            }catch(const std::exception& error){return r2r::core::ExecutionResult::error(error.what());}
        }
        else if (prim == "__resource_snapshot_v1__") {
            if (context_->config().local_auth && !context_->config().require_auth)
                return r2r::core::ExecutionResult::error("Cluster authentication is required for remote resource snapshots on this node");
            if (params.size() > 4096) return r2r::core::ExecutionResult::error("Resource filters exceed 4 KiB");
            try {
                std::unique_lock<std::mutex> lock(resource_snapshot_mutex_, std::try_to_lock);
                if (!lock.owns_lock()) return r2r::core::ExecutionResult::error("Resource snapshot already in progress");
                if (resource_snapshot_handler_) return r2r::core::ExecutionResult::ok("Resources", resource_snapshot_handler_(nlohmann::json::parse(params)));
                return r2r::core::ExecutionResult::error("Resource snapshot handler unavailable");
            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("Resource snapshot RPC: ") + e.what());
            }
        }
        else if (prim == "__task_result_v1__") {
            try {
                auto request = nlohmann::json::parse(params);
                std::lock_guard<std::mutex> lock(task_result_mutex_);
                if (task_result_handler_) return task_result_handler_(request, caller);
                return r2r::core::ExecutionResult::error("Task result handler unavailable");
            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("Task result RPC: ") + e.what());
            }
        }
        else if ((prim == "__dispatch__" || prim == "__dispatch_bound_v1__" || prim == "__dispatch_graph_v2__") && plan_handler_) {
            try {
                auto j = nlohmann::json::parse(params);
                std::string sid = j.value("sid", "");
                std::string sch = j.value("sch", "");
                if (prim != "__dispatch__" && (sch.empty() || caller != sch))
                    return r2r::core::ExecutionResult::error("Bound plan coordinator mismatch");
                nlohmann::json step_map = j.value("step_map", nlohmann::json::object());

                std::vector<r2r::proto::DistributedTaskUnit> units;
                if (j.contains("units") && j["units"].is_array()) {
                    for (const auto& u_json : j["units"]) {
                        r2r::proto::DistributedTaskUnit unit;
                        unit.set_step_uuid(u_json.value("step_uuid", ""));
                        unit.set_primitive_name(u_json.value("prim", ""));
                        unit.set_params_json(u_json.value("params", "{}"));
                        const auto flags = nlohmann::json::parse(unit.params_json());
                        if (flags.value("__coordinated_graph_v2", false) != (prim == "__dispatch_graph_v2__") ||
                            flags.value("__result_binding_v1", false) != (prim != "__dispatch__"))
                            return r2r::core::ExecutionResult::error("Task dispatch protocol mismatch");
                        unit.set_emit_success_uuid(u_json.value("emit_succ", ""));
                        unit.set_emit_fail_uuid(u_json.value("emit_fail", ""));
                        unit.set_emit_start_uuid(u_json.value("emit_start", ""));
                        unit.set_task_session_id(sid);

                        if (u_json.contains("wait_for")) {
                            for (const auto& dep : u_json["wait_for"]) {
                                unit.add_wait_for_uuids(dep.get<std::string>());
                            }
                        }
                        // Matching with sending side: Leaking causes remote losers in race mode
                        // The stop condition cannot be obtained. Leave the key empty and match the schedule from the old version.
                        if (u_json.contains("stop_on")) {
                            for (const auto& s : u_json["stop_on"]) {
                                unit.add_stop_on_uuids(s.get<std::string>());
                            }
                        }
                        units.push_back(unit);
                    }
                }

                bool accepted = plan_handler_(sid, sch, units, step_map);
                if (accepted) return r2r::core::ExecutionResult::ok("Plan Accepted");
                else return r2r::core::ExecutionResult::error("Plan Rejected");

            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("Dispatch Parse Error: ") + e.what());
            }
        }
        else if (prim == "__request_blobs__") {
            // Process remote node request blob data
            try {
                auto j = nlohmann::json::parse(params);
                std::string session_id = j.value("session_id", "");
                std::string step_id = j.value("step_id", "");

                if (session_id.empty() || step_id.empty()) {
                    return r2r::core::ExecutionResult::error("Missing session_id or step_id");
                }

                spdlog::info("[Transport] 收到blob请求: {}/{}", session_id, step_id);

                // Callback for Blob data
                if (blob_request_handler_) {
                    std::vector<r2r::Blob> blobs = blob_request_handler_(session_id, step_id);

                    if (blobs.empty()) {
                        return r2r::core::ExecutionResult::error("No blobs found");
                    }

                    spdlog::info("[Transport] 返回 {} 个 blob", blobs.size());

                    // Return blob data via blobs field of ExecutionResult
                    nlohmann::json result;
                    result["blob_count"] = blobs.size();

                    auto exec_result = r2r::core::ExecutionResult::ok("Blobs found", result);
                    exec_result.blobs = blobs;
                    return exec_result;
                } else {
                    return r2r::core::ExecutionResult::error("Blob request handler not set");
                }

            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("Request Blobs Error: ") + e.what());
            }
        }
        else if (prim == "__signal_deliver__") {
            // Process remote signal delivery
            try {
                auto signal_msg = r2r::core::SignalMessage::from_json(nlohmann::json::parse(params));

                spdlog::debug("[Transport] Received remote signal: {}.{} -> {}.{}",
                             signal_msg.from_step, signal_msg.from_signal,
                             signal_msg.to_step, signal_msg.to_signal);

                // Can not open message
                if (context_ && context_->signal_router()) {
                    context_->signal_router()->handle_remote_signal(signal_msg);
                    return r2r::core::ExecutionResult::ok("Signal delivered");
                } else {
                    return r2r::core::ExecutionResult::error("SignalRouter not available");
                }

            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("Signal Delivery Error: ") + e.what());
            }
        }
        else if (prim == "__recv_file__" && recv_file_handler_) {
            // Received document: params={path, force}, byte of document in blobs[0] (restructured by staging).
            try {
                auto j = nlohmann::json::parse(params);
                std::string path = j.value("path", "");
                bool force = j.value("force", false);
                if (blobs.empty())
                    return r2r::core::ExecutionResult::error("__recv_file__: 无 blob 数据");
                nlohmann::json r = recv_file_handler_(path, force, blobs[0]);
                // Business success or failure (which includes the existence of a refusal) in data.success, RPC itself constant ok -
                // ExecutionResult::error's second entry is int's wrong code, without data, and it's going to be structuralized.
                // Information and trigger json→int conversion error. Call the end to read the data.success judgement.
                return r2r::core::ExecutionResult::ok(r.value("message", "recv"), r);
            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("Recv File Error: ") + e.what());
            }
        }
        else if (prim == "__list_dir__" && list_dir_handler_) {
            // Catalogue: params={path} → {entries:[...], resolved_path} (for remote tab completion).
            try {
                auto j = nlohmann::json::parse(params);
                nlohmann::json r = list_dir_handler_(j.value("path", ""));
                return r2r::core::ExecutionResult::ok("listed", r);
            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("List Dir Error: ") + e.what());
            }
        }
        else if (prim == "__send_file__" && send_file_handler_) {
            // pull: Read params.path file inserted into return to blob (returned blob return chain).
            // data.success (with __recv_file__), RPC constant ok; exec.blobs with files when successful.
            try {
                auto j = nlohmann::json::parse(params);
                r2r::Blob out;
                nlohmann::json r = send_file_handler_(j.value("path", ""), out);
                auto exec = r2r::core::ExecutionResult::ok(r.value("message", "send"), r);
                if (r.value("success", false)) exec.blobs.push_back(out);
                return exec;
            } catch (const std::exception& e) {
                return r2r::core::ExecutionResult::error(std::string("Send File Error: ") + e.what());
            }
        }
        else if (prim_handler_) {
            // It was written here that {}, the cross node blob disappeared silently in this line.
            return prim_handler_(prim, params, caller, blobs);
        }

        return r2r::core::ExecutionResult::error("Unknown Primitive or No Handler");
    });

    zenoh_layer_->set_signal_callback([this](const std::string& sid, bool ok, const std::string& src) {
        if (signal_handler_) signal_handler_(sid, ok, src);
    });

    zenoh_layer_->set_log_callback([this](const nlohmann::json& log_entry) {
        if (log_handler_) log_handler_(log_entry);
    });

    zenoh_layer_->start();

    // node side backend key thread: CA does not own the key. Run at regular , to avoid embedding in Zenoh
    // Block get( for key_sync_loop and header for ).
    if (context_ && !context_->keys().is_ca()) {
        key_sync_running_ = true;
        key_sync_thread_ = std::thread(&TransportManager::key_sync_loop, this);
    }
}

void TransportManager::key_sync_loop() {
    // Periodically scan peer: for , if kid, which is known to have found CA(role=ca), does not have a , local key.
    // Priority is given to config's ca_uuid; not matching automatically recognizing the first node of role=ca in its heartbeat.
    while (key_sync_running_) {
        try {
            std::string ca_uuid = context_->config().ca_uuid;
            uint32_t ca_kid = 0;
            for (const auto& p : get_peers()) {
                if (p.role == "ca" && (ca_uuid.empty() || p.uuid == ca_uuid)) {
                    ca_uuid = p.uuid;
                    ca_kid = p.key_id;
                    break;
                }
            }
            // CA was found and it had a key that I didn't have.
            if (!ca_uuid.empty() && ca_kid != 0 && !context_->keys().key_for(ca_kid)) {
                uint32_t got = request_key_from_ca(ca_uuid);
                if (got != 0) {
                    spdlog::info("[KeySync] fetched key id={} from CA {}", got, ca_uuid);
                }
            }
        } catch (const std::exception& e) {
            spdlog::debug("[KeySync] loop error: {}", e.what());
        }
        // 1s questions the delay cap for : rotation. ~1s, accepts the ( rotation window to retain the old key , without interruption of traffic ).
        for (int i = 0; i < 10 && key_sync_running_; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void TransportManager::stop() {
    key_sync_running_ = false;
    if (key_sync_thread_.joinable()) key_sync_thread_.join();
    if (zenoh_layer_) zenoh_layer_->stop();
}

void TransportManager::set_rpc_handlers(PrimHandler ph, BidHandler bh, ManifestProvider mh) {
    prim_handler_ = ph;
    bid_handler_ = bh;
    manifest_provider_ = mh;
}
void TransportManager::set_session_start_handler(SessionStartHandler handler) {
    std::lock_guard<std::mutex> lock(session_start_mutex_);
    session_start_handler_ = std::move(handler);
}
void TransportManager::set_primitive_package_handler(std::function<r2r::core::ExecutionResult(const nlohmann::json&)> handler) {
    std::lock_guard<std::mutex> lock(primitive_package_mutex_);primitive_package_handler_=std::move(handler);
}

void TransportManager::set_resource_snapshot_handler(std::function<nlohmann::json(const nlohmann::json&)> handler) {
    std::lock_guard<std::mutex> lock(resource_snapshot_mutex_);
    resource_snapshot_handler_ = std::move(handler);
}
void TransportManager::set_task_result_handler(TaskResultHandler handler) {
    std::lock_guard<std::mutex> lock(task_result_mutex_);
    task_result_handler_ = std::move(handler);
}

bool TransportManager::start_session(const std::string& target_uuid, const std::string& session_id) {
    return call_remote_primitive(target_uuid, "__session_start__",
                                 nlohmann::json({{"sid", session_id}, {"sch", local_uid_}}).dump(), local_uid_).success;
}

void TransportManager::set_plan_handler(PlanHandler plh) { plan_handler_ = plh; }
void TransportManager::set_stream_handler(StreamHandler sh) { stream_handler_ = sh; }
void TransportManager::set_signal_handler(SignalHandler sh) {
    signal_handler_ = sh;
    // It's set to zenoh_layer_ so that it can call the signal processor.
    if (zenoh_layer_) {
        zenoh_layer_->set_signal_callback(sh);
    }
}
void TransportManager::set_log_handler(LogHandler lh) {
    log_handler_ = lh;
    if (zenoh_layer_) {
        zenoh_layer_->set_log_callback([this](const nlohmann::json& e) {
            if (log_handler_) log_handler_(e);
        });
    }
}
void TransportManager::set_blob_request_handler(BlobRequestHandler handler) {
    blob_request_handler_ = std::move(handler);
    // Set to zenoh_layer_ to handle __blob_request__ queries
    if (zenoh_layer_) {
        zenoh_layer_->set_blob_request_handler(blob_request_handler_);
    }
}

void TransportManager::set_recv_file_handler(RecvFileHandler h) { recv_file_handler_ = std::move(h); }
void TransportManager::set_list_dir_handler(ListDirHandler h) { list_dir_handler_ = std::move(h); }
void TransportManager::set_send_file_handler(SendFileHandler h) { send_file_handler_ = std::move(h); }

// --- Flow File Transfer: A thin envelope is forwarded to ZenohTransport (real block by block IO there) ---
void TransportManager::set_path_resolver(PathResolver r) {
    if (zenoh_layer_) zenoh_layer_->set_path_resolver(std::move(r));
}
nlohmann::json TransportManager::stream_file_to(const std::string& target_uuid,
                                                const std::string& remote_path, bool force,
                                                const std::string& local_path,
                                                const FileProgressCallback& progress) {
    if (!zenoh_layer_) { nlohmann::json o; o["success"] = false; o["message"] = "No Transport"; return o; }
    return zenoh_layer_->stream_file_to(target_uuid, remote_path, force, local_path, progress);
}
nlohmann::json TransportManager::fetch_file_streaming(const std::string& target_uuid,
                                                      const std::string& remote_path,
                                                      const std::string& local_path, bool force,
                                                      const FileProgressCallback& progress) {
    if (!zenoh_layer_) { nlohmann::json o; o["success"] = false; o["message"] = "No Transport"; return o; }
    return zenoh_layer_->fetch_file_streaming(target_uuid, remote_path, local_path, force, progress);
}
nlohmann::json TransportManager::list_remote_tree(const std::string& target_uuid,
                                                  const std::string& remote_path) {
    if (!zenoh_layer_) { nlohmann::json o; o["success"] = false; o["message"] = "No Transport"; return o; }
    return zenoh_layer_->list_remote_tree(target_uuid, remote_path);
}

// Send blob as a file to the remote end (by taking __recv_file__ RPC, blob through the current ingredient swipe link).
nlohmann::json TransportManager::send_file_to(const std::string& target_uuid,
                                              const std::string& remote_path, bool force,
                                              const r2r::Blob& blob) {
    nlohmann::json params;
    params["path"] = remote_path;
    params["force"] = force;
    auto res = call_remote_primitive(target_uuid, "__recv_file__", params.dump(), local_uid_, {blob});
    // RPC failed (not linked/no handler) directly failed; RPC succeeded & & failed business is based on the recipient 's data. access
    // ("Existing refusal" is business failure but RPC is successful and cannot be covered by res.success).
    if (!res.success) {
        nlohmann::json out;
        out["success"] = false;
        out["message"] = res.message.empty() ? "远端调用失败（节点不可达？）" : res.message;
        return out;
    }
    nlohmann::json out = res.data;
    if (!out.contains("success")) out["success"] = true;
    return out;
}

nlohmann::json TransportManager::list_remote_dir(const std::string& target_uuid,
                                                 const std::string& remote_path) {
    nlohmann::json params;
    params["path"] = remote_path;
    auto res = call_remote_primitive(target_uuid, "__list_dir__", params.dump(), local_uid_);
    nlohmann::json out = res.data;
    out["success"] = res.success;
    if (!res.success && !out.contains("message")) out["message"] = res.message;
    return out;
}

// pull: Pull files from a remote end. The byte returns the blob return chain (call_remote_rpc Auto-fetch_return_blobs)
// Retrieving and restructuring) falls in rees.blobs [0]. Business success or failure is based on res.data.access (same as push).
nlohmann::json TransportManager::fetch_file_from(const std::string& target_uuid,
                                                 const std::string& remote_path,
                                                 r2r::Blob& out_blob) {
    nlohmann::json params;
    params["path"] = remote_path;
    auto res = call_remote_primitive(target_uuid, "__send_file__", params.dump(), local_uid_);
    if (!res.success) {
        nlohmann::json out;
        out["success"] = false;
        out["message"] = res.message.empty() ? "远端调用失败（节点不可达？）" : res.message;
        return out;
    }
    nlohmann::json out = res.data;
    if (!out.contains("success")) out["success"] = true;
    // The business was successful but did not bring back the blob = anomaly (distantly said success was not documented).
    if (out.value("success", false)) {
        if (res.blobs.empty()) {
            out["success"] = false;
            out["message"] = "远端未返回文件数据";
        } else {
            out_blob = res.blobs[0];
        }
    }
    return out;
}

std::vector<r2r::Blob> TransportManager::request_step_blobs(const std::string& target_uuid,
                                                             const std::string& session_id,
                                                             const std::string& step_id) {
    if (!zenoh_layer_) {
        spdlog::error("[TransportManager] Zenoh layer not initialized");
        return {};
    }

    // Check the cache first
    std::string cache_key = target_uuid + "/" + session_id + "/" + step_id;
    if (auto cached = get_cached_blobs(cache_key)) {
        spdlog::info("[TransportManager] 从缓存获取步骤 {}/{} 的 {} 个 blob",
                     session_id, step_id, cached->size());
        return *cached;
    }

    // Construct Request
    nlohmann::json request;
    request["session_id"] = session_id;
    request["step_id"] = step_id;

    // Launch RPC Request
    std::string selector = "r2r/rpc/" + target_uuid + "/__blob_request__";

    spdlog::info("[TransportManager] 向 {} 请求步骤 {}/{} 的 blob，selector={}",
                 target_uuid, session_id, step_id, selector);
    spdlog::info("[TransportManager] 请求内容: {}", request.dump());

    // Using blocking_get_payload to get the original response
    std::string reply_payload;
    bool success = zenoh_layer_->blocking_get_payload(selector, request.dump(), 5000, reply_payload);

    spdlog::info("[TransportManager] blocking_get_payload 返回: success={}, reply_size={}",
                 success, reply_payload.size());

    if (!success || reply_payload.empty()) {
        spdlog::warn("[TransportManager] 请求步骤 {}/{} 的 blob 失败或超时",
                     session_id, step_id);
        return {};
    }

    // Parsing Response
    try {
        auto reply = nlohmann::json::parse(reply_payload);

        if (!reply.value("success", false)) {
            spdlog::warn("[TransportManager] 远程节点返回失败: {}",
                         reply.value("message", "unknown error"));
            return {};
        }

        size_t blob_count = reply.value("blob_count", 0);
        if (blob_count == 0 || !reply.contains("blobs")) {
            spdlog::debug("[TransportManager] 步骤 {}/{} 没有 blob 数据",
                          session_id, step_id);
            return {};
        }

        // Inverse serialized blob list
        std::vector<r2r::Blob> blobs;
        const auto& blobs_array = reply["blobs"];

        for (const auto& blob_json : blobs_array) {
            r2r::Blob blob;
            blob.name = blob_json.value("name", "");
            blob.timestamp_us = blob_json.value("timestamp_us", 0);
            blob.checksum = blob_json.value("checksum", "");
            blob.source_port = blob_json.value("source_port", "");  // Missing field = empty, compatible with old nodes

            std::string encoding = blob_json.value("encoding", "base64");
            bool use_push = blob_json.value("use_push", false);

            if (use_push && encoding == "binary") {
                // Old broken senders advertise binary without an id. Fail closed:
                // never cache/return a successful zero-byte placeholder.
                if (!blob_json.contains("transfer")) {
                    spdlog::error("DAG blob '{}' has no fetch metadata", blob.name);
                    return {};
                }
                auto meta = BlobMeta::from_json(blob_json.at("transfer"));
                std::vector<r2r::Blob> fetched;
                if (!zenoh_layer_->fetch_return_blobs(target_uuid, {meta}, fetched) || fetched.size() != 1)
                    return {};
                blob = std::move(fetched.front());
                blob.checksum = blob_json.value("checksum", "");
            } else if (encoding == "base64" && blob_json.contains("data")) {
                blob.data = base64_decode(blob_json.at("data").get<std::string>());
            } else {
                return {};
            }
            if (blob.data.size() != blob_json.at("size").get<size_t>() ||
                !verify_blob_checksum(blob)) {
                spdlog::error("DAG blob '{}' size/checksum mismatch", blob.name);
                return {};
            }
            blob.mime_type = blob_json.value("mime_type", "");
            blob.shape = blob_json.value("shape", std::vector<int64_t>{});

            blobs.push_back(std::move(blob));
        }

        spdlog::info("[TransportManager] 成功从 {} 获取 {} 个 blob（步骤 {}/{}），校验通过",
                     target_uuid, blobs.size(), session_id, step_id);

        // Release to Cache
        put_cached_blobs(cache_key, blobs);

        return blobs;

    } catch (const std::exception& e) {
        spdlog::error("[TransportManager] 解析 blob 响应失败: {}", e.what());
        return {};
    }
}

std::vector<r2r::Blob> TransportManager::request_step_blobs_with_retry(
    const std::string& target_uuid,
    const std::string& session_id,
    const std::string& step_id,
    int max_retries) {

    for (int attempt = 1; attempt <= max_retries; ++attempt) {
        auto blobs = request_step_blobs(target_uuid, session_id, step_id);

        if (!blobs.empty()) {
            if (attempt > 1) {
                spdlog::info("[TransportManager] Blob 请求成功（重试 {} 次后）", attempt - 1);
            }
            return blobs;
        }

        if (attempt < max_retries) {
            // Index aversion: 100 ms, 200ms, 400ms...
            uint64_t backoff_ms = 100 * (1 << (attempt - 1));
            spdlog::warn("[TransportManager] Blob 请求失败，{}ms 后重试 ({}/{})",
                         backoff_ms, attempt, max_retries);
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
        }
    }

    spdlog::error("[TransportManager] Blob 请求失败，已达最大重试次数 {}", max_retries);
    return {};
}

// Base64 decoded auxiliary function
std::vector<uint8_t> TransportManager::base64_decode(const std::string& encoded_string) {
    static const std::string base64_chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz"
        "0123456789+/";

    size_t in_len = encoded_string.size();
    int i = 0;
    int in_ = 0;
    unsigned char char_array_4[4], char_array_3[3];
    std::vector<uint8_t> ret;

    while (in_len-- && (encoded_string[in_] != '=') &&
           (isalnum(encoded_string[in_]) || (encoded_string[in_] == '+') || (encoded_string[in_] == '/'))) {
        char_array_4[i++] = encoded_string[in_]; in_++;
        if (i == 4) {
            for (i = 0; i < 4; i++)
                char_array_4[i] = base64_chars.find(char_array_4[i]);

            char_array_3[0] = (char_array_4[0] << 2) + ((char_array_4[1] & 0x30) >> 4);
            char_array_3[1] = ((char_array_4[1] & 0xf) << 4) + ((char_array_4[2] & 0x3c) >> 2);
            char_array_3[2] = ((char_array_4[2] & 0x3) << 6) + char_array_4[3];

            for (i = 0; i < 3; i++)
                ret.push_back(char_array_3[i]);
            i = 0;
        }
    }

    if (i) {
        for (int j = i; j < 4; j++)
            char_array_4[j] = 0;

        for (int j = 0; j < 4; j++)
            char_array_4[j] = base64_chars.find(char_array_4[j]);

        char_array_3[0] = (char_array_4[0] << 2) + ((char_array_4[1] & 0x30) >> 4);
        char_array_3[1] = ((char_array_4[1] & 0xf) << 4) + ((char_array_4[2] & 0x3c) >> 2);

        for (int j = 0; j < i - 1; j++)
            ret.push_back(char_array_3[j]);
    }

    return ret;
}

std::string TransportManager::compute_sha256(const uint8_t* data, size_t len) {
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(data, len, hash);

    std::ostringstream oss;
    for (int i = 0; i < SHA256_DIGEST_LENGTH; i++) {
        oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
    }
    return oss.str();
}

bool TransportManager::verify_blob_checksum(const r2r::Blob& blob) {
    if (blob.checksum.empty()) {
        // If there is no checksum, the old version of the data is considered.
        return true;
    }

    std::string computed = compute_sha256(blob.data.data(), blob.data.size());
    return computed == blob.checksum;
}

std::optional<std::vector<r2r::Blob>> TransportManager::get_cached_blobs(const std::string& key) {
    std::lock_guard<std::mutex> lock(blob_cache_mutex_);

    auto it = blob_cache_.find(key);
    if (it == blob_cache_.end()) {
        return std::nullopt;
    }

    // Check for expiry
    uint64_t now = context_->time().get_time_us();
    if (now - it->second.timestamp_us > cache_ttl_us_) {
        blob_cache_.erase(it);
        return std::nullopt;
    }

    // Update access count
    it->second.access_count++;
    spdlog::debug("[TransportManager] 缓存命中: {}", key);
    return it->second.blobs;
}

void TransportManager::put_cached_blobs(const std::string& key, const std::vector<r2r::Blob>& blobs) {
    std::lock_guard<std::mutex> lock(blob_cache_mutex_);

    // Calculate Total Size
    size_t blob_size = 0;
    for (const auto& blob : blobs) {
        blob_size += blob.data.size();
    }

    // No cache if individual entries exceed cache size limits
    if (blob_size > max_cache_size_) {
        spdlog::warn("[TransportManager] Blob 过大，不缓存: {} ({:.2f} MB)",
                     key, blob_size / (1024.0 * 1024.0));
        return;
    }

    // Expel old entries to make room
    while (true) {
        size_t total_size = 0;
        for (const auto& [k, cached] : blob_cache_) {
            for (const auto& blob : cached.blobs) {
                total_size += blob.data.size();
            }
        }

        if (total_size + blob_size <= max_cache_size_) {
            break;
        }

        // The least used entry was found for deletion (LRU)
        auto lru_it = blob_cache_.begin();
        for (auto it = blob_cache_.begin(); it != blob_cache_.end(); ++it) {
            if (it->second.access_count < lru_it->second.access_count) {
                lru_it = it;
            }
        }

        if (lru_it != blob_cache_.end()) {
            spdlog::debug("[TransportManager] 驱逐缓存: {}", lru_it->first);
            blob_cache_.erase(lru_it);
        } else {
            break;
        }
    }

    // Add to Cache
    CachedBlob cached;
    cached.blobs = blobs;
    cached.timestamp_us = context_->time().get_time_us();
    cached.access_count = 0;
    blob_cache_[key] = cached;

    spdlog::debug("[TransportManager] 缓存 blob: {} ({:.2f} MB)",
                  key, blob_size / (1024.0 * 1024.0));
}

void TransportManager::evict_blob_cache() {
    std::lock_guard<std::mutex> lock(blob_cache_mutex_);

    uint64_t now = context_->time().get_time_us();
    for (auto it = blob_cache_.begin(); it != blob_cache_.end();) {
        if (now - it->second.timestamp_us > cache_ttl_us_) {
            spdlog::debug("[TransportManager] 驱逐过期缓存: {}", it->first);
            it = blob_cache_.erase(it);
        } else {
            ++it;
        }
    }
}

void TransportManager::clear_session_cache(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(blob_cache_mutex_);

    for (auto it = blob_cache_.begin(); it != blob_cache_.end();) {
        if (it->first.find("/" + session_id + "/") != std::string::npos) {
            spdlog::debug("[TransportManager] 清理会话缓存: {}", it->first);
            it = blob_cache_.erase(it);
        } else {
            ++it;
        }
    }
}

void TransportManager::broadcast_state(const ResourceStatus& res, const Pose3D& pose, const Vector3&) {
    if (zenoh_layer_) zenoh_layer_->update_local_state(res, pose);
}

r2r::core::ExecutionResult TransportManager::call_remote_primitive(const std::string& target_uuid, const std::string& prim, const std::string& params, const std::string&, const std::vector<r2r::Blob>& input_blobs) {
    // input_blobs, used to be **'s anonymous parameter **. As many calls go, blob disappears silently.
    // The cross-node blob breakup starts in this line. It's now passed through the transtask layer.
    if (zenoh_layer_) return zenoh_layer_->call_remote_rpc(target_uuid, prim, params, input_blobs);
    return r2r::core::ExecutionResult::error("No Transport");
}

std::optional<r2r::collab::BidResult> TransportManager::request_bid(const std::string& target_uuid, const r2r::collab::TaskRequest& req) {
    nlohmann::json j;
    j["tid"] = req.task_id;
    j["model"] = req.model_selector;
    j["flops"] = req.estimated_flops;
    j["energy"] = req.energy_cost_joule;
    j["latency"] = req.max_latency_ms;
    j["ttl"] = req.ttl;
    j["orig"] = req.original_requester_uid;
    j["backend"] = req.preferred_backend;
    j["provision"]=req.allow_primitive_transfer;
    if(!req.primitive_lock.is_null())j["primitive_lock"]=req.primitive_lock;

    if (!req.semantic_tags.empty()) j["tags"] = req.semantic_tags;
    if (!req.requirements.empty()) j["reqs"] = req.requirements;

    auto res = call_remote_primitive(target_uuid, "__bid_request__", j.dump(), local_uid_);

    if (res.success) {
        r2r::collab::BidResult bid;
        bid.score = res.data.value("score", 0.0);
        bid.proposed_impl = res.data.value("impl", "");
        bid.proposed_profile = res.data.value("profile", "");
        return bid;
    }
    return std::nullopt;
}

uint32_t TransportManager::request_key_from_ca(const std::string& ca_uuid) {
    // Take the HMAC signature (compulsory key entry authentication).
    int64_t ts = static_cast<int64_t>(std::time(nullptr));
    std::string sig = context_->auth().compute_signature(local_uid_, ts);
    nlohmann::json j;
    j["uuid"] = local_uid_;
    j["ts"] = ts;
    j["sig"] = sig;

    auto res = call_remote_primitive(ca_uuid, "__key_request__", j.dump(), local_uid_);
    if (!res.success) {
        spdlog::warn("[KeyReq] request to CA {} failed: {}", ca_uuid, res.message);
        return 0;
    }
    uint32_t kid = res.data.value("key_id", 0u);
    std::string nonce = res.data.value("nonce", std::string(""));
    std::string ct = res.data.value("ct", std::string(""));
    std::string tag = res.data.value("tag", std::string(""));
    if (kid == 0 || !context_->keys().install_wrapped_key(kid, nonce, ct, tag)) {
        spdlog::warn("[KeyReq] failed to install key from CA {}", ca_uuid);
        return 0;
    }
    return kid;
}

TransportManager::KeyVerifyResult TransportManager::verify_node_key(const std::string& target_uuid) {
    KeyVerifyResult out;
    // Generates random challenge.
    unsigned char nonce[16];
    if (RAND_bytes(nonce, sizeof(nonce)) != 1) { out.error = "rand failed"; return out; }
    std::stringstream chal_ss;
    chal_ss << std::hex << std::setfill('0');
    for (unsigned char c : nonce) chal_ss << std::setw(2) << (int)c;
    std::string challenge = chal_ss.str();

    nlohmann::json j; j["challenge"] = challenge;
    auto res = call_remote_primitive(target_uuid, "__key_verify__", j.dump(), local_uid_);
    if (!res.success) { out.error = res.message; return out; }
    if (!res.data.value("has_key", false)) { out.error = "target holds no key"; return out; }

    uint32_t kid = res.data.value("key_id", 0u);
    std::string proof = res.data.value("proof", std::string(""));
    auto key = context_->keys().key_for(kid);
    if (!key) { out.error = "verifier lacks key id " + std::to_string(kid); out.key_id = kid; return out; }

    // Recalculate HMAC with the same kid session key as the peer proof.
    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int mac_len = 0;
    HMAC(EVP_sha256(), key->data(), static_cast<int>(key->size()),
         reinterpret_cast<const unsigned char*>(challenge.data()), challenge.size(), mac, &mac_len);
    std::stringstream hex;
    hex << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < mac_len; ++i) hex << std::setw(2) << (int)mac[i];

    out.key_id = kid;
    out.ok = (hex.str() == proof);
    if (!out.ok) out.error = "proof mismatch";
    return out;
}

size_t TransportManager::sync_cluster_time_local(std::vector<TimeSyncPeerResult>* results) {
    // Local area network synchronization: this node has no contact with any external time sources, as the current clock is the benchmark.
    //
    // This is the most common pattern of deployment - clusters are within the LAN, without an extranet, and tasks only need nodes.
    // Time stamp ** is consistent with **. Nor does it change the state of this node itself: it is a benchmark and does not need correction;
    // Not to mention NTP authority (it did not ask any external sources, claiming that authority would mislead subsequent soft calibration).
    if (results) results->clear();
    spdlog::info("[TimeSync] 局域网同步：以本节点 {} 的时钟为基准", local_uid_);
    return fanout_corrections(results);
}

std::optional<int64_t> TransportManager::sync_cluster_time_online(
    const std::string& server, int timeout_ms, std::vector<TimeSyncPeerResult>* results) {
    if (results) results->clear();

    // Step 1: This node is hard synchronized with NTP and becomes the only external time entry into the cluster.
    //
    // If you fail, you give up as a whole, and a peer doesn't move. Reason: There's no basis for the time at this point.
    // It's not a good idea to push it to the whole cluster, and it's going to magnify "one node" to "all nodes."
    // The relative agreement between the original nodes on the basis of soft heart rate can also be undermined.
    // sync_cluster_time_local() should be replaced with a "coherent cluster, no matter what."
    auto ntp_offset_ms = context_->time().sync_ntp(server, timeout_ms);
    if (!ntp_offset_ms) {
        spdlog::error("[TimeSync] 本节点 NTP 同步失败（{}），不下发任何校正", server);
        return std::nullopt;
    }

    spdlog::info("[TimeSync] 在线同步：本节点已对 {} 校准（offset {} ms）", server,
                 *ntp_offset_ms);
    fanout_corrections(results);
    return *ntp_offset_ms;
}

size_t TransportManager::fanout_corrections(std::vector<TimeSyncPeerResult>* results) {
    size_t synced = 0;
    auto peers = get_peers();
    spdlog::info("[TimeSync] 开始向 {} 个 peer 下发校正", peers.size());

    for (const auto& p : peers) {
        TimeSyncPeerResult r;
        r.uuid = p.uuid;

        // Detection: t_send / t_recv takes the clock after this node has been corrected, so rtt is not allowed.
        // This node offset effects (both ends equal to the same clock, offset by offset).
        int64_t t_send = context_->time().get_time_us();
        auto probe = call_remote_primitive(p.uuid, "__time_probe__", "{}", local_uid_);
        int64_t t_recv = context_->time().get_time_us();

        if (!probe.success) {
            r.error = "探测失败: " + probe.message;
            spdlog::warn("[TimeSync] peer {} {}", p.uuid, r.error);
            if (results) results->push_back(r);
            continue;
        }

        r.rtt_us = t_recv - t_send;
        int64_t peer_t = probe.data.value("t", 0LL);
        if (peer_t == 0) {
            r.error = "探测应答缺少时间字段";
            if (results) results->push_back(r);
            continue;
        }

        // The estimated time at the end of the t_recv time = it answers is the time of the + one-way delay.
        // One-way estimates are based on rtt/2 -- this is the symmetrical assumption that NTP itself uses;
        // Asymmetrical links introduce deviations, but the same local area network is much smaller than the milliseconds we care about.
        int64_t peer_est_now = peer_t + r.rtt_us / 2;
        r.before_diff_us = peer_est_now - t_recv;

        // The calibration = time of this node - the estimated time of the end. The end is aligned with this node by adding it to the end.
        // Incremental, not absolute, time: Incremental is still valid when calculated (both clocks are moving at the same rate).
        // So the late arrival of apply doesn't affect the correctness at all.
        r.correction_us = -r.before_diff_us;

        nlohmann::json payload;
        payload["corr"] = r.correction_us;
        payload["src"] = local_uid_;
        auto applied = call_remote_primitive(p.uuid, "__time_apply__", payload.dump(), local_uid_);

        if (!applied.success) {
            r.error = "下发失败: " + applied.message;
            spdlog::warn("[TimeSync] peer {} {}", p.uuid, r.error);
        } else {
            r.success = true;
            ++synced;
            spdlog::info("[TimeSync] peer {} 已同步: 校正 {} us（同步前差 {} us, RTT {} us）",
                         p.uuid, r.correction_us, r.before_diff_us, r.rtt_us);
        }
        if (results) results->push_back(r);
    }

    return synced;
}

std::optional<std::string> TransportManager::get_remote_manifest(const std::string& target_uuid) {
    auto res = call_remote_primitive(target_uuid, "__manifest__", "{}", local_uid_);
    if (res.success) return res.data.value("yaml", "");
    return std::nullopt;
}

bool TransportManager::dispatch_plan(const std::string& target_uuid, const std::string& session_id, const std::string& scheduler_uid, const std::vector<r2r::proto::DistributedTaskUnit>& units, const nlohmann::json& step_map) {
    try {
        nlohmann::json payload;
        payload["sid"] = session_id;
        payload["sch"] = scheduler_uid;
        payload["step_map"] = step_map;  // Add step map information

        nlohmann::json units_arr = nlohmann::json::array();
        for (const auto& u : units) {
            nlohmann::json uj;
            uj["step_uuid"] = u.step_uuid();
            uj["prim"] = u.primitive_name();
            uj["params"] = u.params_json();
            uj["emit_succ"] = u.emit_success_uuid();
            uj["emit_fail"] = u.emit_fail_uuid();
            uj["emit_start"] = u.emit_start_uuid();

            std::vector<std::string> wait_list;
            for(int i=0; i<u.wait_for_uuids_size(); ++i) wait_list.push_back(u.wait_for_uuids(i));
            uj["wait_for"] = wait_list;

            // stop_on_uuids (proto field 9) has previously missed the condition when the race mode crosses the node
            // It's lost: winners run out, losers at the far end don't get stop signals, they don't quit.
            // This is a different route (without serialization), so the single node is not visible.
            std::vector<std::string> stop_list;
            for(int i=0; i<u.stop_on_uuids_size(); ++i) stop_list.push_back(u.stop_on_uuids(i));
            uj["stop_on"] = stop_list;

            units_arr.push_back(uj);
        }
        payload["units"] = units_arr;

        const auto flags = units.empty() ? nlohmann::json::object() : nlohmann::json::parse(units.front().params_json());
        const bool bound = flags.value("__result_binding_v1", false);
        const auto* protocol = flags.value("__coordinated_graph_v2", false) ? "__dispatch_graph_v2__" :
                               bound ? "__dispatch_bound_v1__" : "__dispatch__";
        auto res = call_remote_primitive(target_uuid, protocol, payload.dump(), local_uid_);
        if (!res.success && bound) spdlog::warn("[Transport] Bound plan rejected by {}: {}", target_uuid, res.message);
        return res.success;
    } catch (const std::exception& e) {
        spdlog::error("[Transport] Dispatch serialization error: {}", e.what());
        return false;
    }
}

void TransportManager::broadcast_signal(const std::string& signal_uuid, bool success) {
    if (zenoh_layer_) zenoh_layer_->broadcast_signal(signal_uuid, success);
}

size_t TransportManager::connect_stream(const std::string&) { return 1; }
void TransportManager::close_stream(size_t) {}
void TransportManager::send_stream_data(size_t, const std::string&, const std::vector<uint8_t>&) {}

std::vector<PeerInfo> TransportManager::get_peers() const {
    if (zenoh_layer_) return zenoh_layer_->get_peers();
    return {};
}

} // namespace r2r::transport
namespace r2r::transport {
void TransportManager::subscribe_control_snapshot(const std::string& topic, std::function<void(std::string_view)> handler) {
    zenoh_layer_->subscribe_stream(topic,[handler](const std::string&,std::string_view data){handler(data);});
}
void TransportManager::unsubscribe_control_snapshot(const std::string& topic) {
    zenoh_layer_->unsubscribe_stream(topic);
}
}

namespace r2r::transport {
void TransportManager::subscribe_task_control(const std::string& topic, std::function<void(const std::string&, std::string_view)> handler) {
    zenoh_layer_->subscribe_stream(topic, std::move(handler));
}
void TransportManager::publish_task_control(const std::string& topic, const nlohmann::json& data) {
    const auto text = data.dump();
    if (text.size() > 65536) throw std::invalid_argument("task control message exceeds 64 KiB");
    zenoh_layer_->publish_stream(topic, std::vector<uint8_t>(text.begin(), text.end()));
}
}
