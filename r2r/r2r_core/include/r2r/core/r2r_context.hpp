#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <atomic>
#include <shared_mutex>

#include "r2r/types.hpp"
#include "r2r/scheduling/runtime_profiles.hpp"
#include "r2r/scheduling/capacity_ledger.hpp"
#include "r2r/core/manifest_parser.hpp"
#include "r2r/core/primitive_registry.hpp"
#include "r2r/core/signal_router.hpp"
#include "r2r/semantic/crdt_graph.hpp"
#include "r2r/safety/guardian.hpp"
#include "r2r/core/thread_pool.hpp"
#include "r2r/core/auth_manager.hpp"
#include "r2r/core/key_manager.hpp"
#include "r2r/core/time_manager.hpp"

namespace r2r::core {

struct ContextConfig {
    std::string manifest_path;
    // Crucified node identity uuid. It is used as a node identity for non-empty hours (space-activated / sustainability scenario is imported from daemon);
    // manifest.uuid and manifest are used to generate one when you are running empty. After the first determination, you do not change the number of reload.
    std::string node_uuid;
    GuardianConfig safety_config;
    std::string cluster_secret;
    int token_ttl = 3600;
    // Zenoh RPC ID verification switch, from security.require_auth, default false.
    bool require_auth = false;
    // CA Key System: role=ca|node; ca_uuid=node-directed CA; encrypt= payload encryption switch;
    // Local_auth=socket/WS local access rights. See config_loader security at paragraph.
    std::string role = "node";
    std::string ca_uuid;
    bool encrypt = false;
    bool local_auth = false;

    // Certificate
    std::string ca_cert_path;
    std::string node_cert_path;
    std::string node_key_path;

    // Add ] Extension to [
    std::vector<std::string> explicit_plugins; // Evidently specified .so file
    std::string python_primitive_dir;          // Python script directory
    std::string cpp_primitive_dir;             // C++ Plugin Directory (AutoScan)

    // Step to execute the length of the thread pool. Each step is synchronized in a thread pool path (to block the return to the primitive).
    // The primitive of the (background) step does not return
    // → Worker pool ceiling, otherwise even if there's time available Worker, the co-location step beyond the linear range would be due to
    // You can't get a threaded pool and you can't get in line for hunger (not even acquire_worker). 0 = uses an internal default.
    // Set by daemon based on worker_pool_max, see daemon_main.cpp.
    int thread_pool_size = 0;

    struct {
        bool enabled = true;
        std::string server = "pool.ntp.org";
        int interval = 60;
        int timeout = 1000;
    } ntp;
};

class R2RContext {
public:
    R2RContext(const R2RContext&) = delete;
    R2RContext& operator=(const R2RContext&) = delete;

    // [ to modify ] to construct functions only config
    explicit R2RContext(const ContextConfig& config);
    ~R2RContext() = default;

    bool init();
    bool project_ready() const { return project_state_.load() == 1; }
    bool project_starting() const { return project_state_.load() == 0; }
    int project_state() const { return project_state_.load(); } // 0 loading, 1 ready, 2 failed
    void set_project_state(int state) { project_state_.store(state); }

    // Reload manifest while running (toggle use of / 's reloading project). In-situ manifest: build new versions on piles, atoms switch
    // The pointers, the old version of the retirement list are not released (reload is rare, manifest is small; the & held by the old reader is never on hold).
    // UUID crucified - if new_cfg 's manifest uuid is different from the existing one, warn and follows the old uuid (no change in identity).
    // Do not touch crdt/time/auth/signal_router (process level, identity related).
    bool reload_manifest(const ContextConfig& new_cfg);

    const ContextConfig& config() const { return config_; }
    // Returns the const& of the current manifest. RCU-lite: Read side unlocked, and the references obtained remain valid for the duration of their use
    // The call point of the ~47 does not need to be changed. Thermal path is zero copies.
    const Manifest& manifest() const { return *manifest_ptr_.load(std::memory_order_acquire); }
    PrimitiveRegistry& registry() { return registry_; }
    r2r::semantic::CrdtGraph& graph() { return *crdt_graph_; }
    Guardian& guardian() { return *guardian_; }
    ThreadPool& thread_pool() { return *thread_pool_; }
    AuthManager& auth() { return *auth_manager_; }
    KeyManager& keys() { return *key_manager_; }

    void update_resource_status(const ResourceStatus& status);
    ResourceStatus get_resource_status() const;
    r2r::scheduling::CapacityLedger& replica_capacity() { return replica_capacity_; }
    r2r::scheduling::RuntimeProfiles& scheduling_profiles() { return scheduling_profiles_; }

    // Lock Mechanism
    bool try_occupy(const std::string& requester_uid);
    void release_occupy(const std::string& requester_uid);
    bool is_available_for(const std::string& requester_uid) const;
    bool is_occupied() const { return occupied_; }
    std::string get_occupier() const;

    // Get Time Manager
    TimeManager& time() { return *time_manager_; }

    // Get the signal router
    SignalRouter* signal_router() { return signal_router_.get(); }

    // Quick access current calibration time
    std::chrono::system_clock::time_point now() const {
        return time_manager_ ? time_manager_->now() : std::chrono::system_clock::now();
    }

private:
    std::atomic<int> project_state_{1};
    // Build a Manifest from config (manifest_path empty returns empty Manifest with fallback uuid).
    // For init() to load and reload_manifest() for the first time. Dropping indicates that the resolution failed.
    std::unique_ptr<Manifest> build_manifest(const ContextConfig& cfg,
                                             const std::string& pinned_uuid);
    // Replaces the current pointer with a new Manifest atom, and the old version is added to the retirement list (not released). Returns the new pointer.
    const Manifest* install_manifest(std::unique_ptr<Manifest> m);

    ContextConfig config_;
    // manifest RCU-lite: manifest_ptr_ always points to a version of manifest_versions_; reload when
    // The switch, the old version, is left in the versions_. manifest_reload_mutex_ is used only for reload/install.
    std::atomic<const Manifest*> manifest_ptr_{nullptr};
    std::vector<std::unique_ptr<Manifest>> manifest_versions_;
    std::mutex manifest_reload_mutex_;
    std::string node_uuid_;   // uuid (no change after first determination)
    PrimitiveRegistry registry_;

    std::unique_ptr<r2r::semantic::CrdtGraph> crdt_graph_;
    std::unique_ptr<Guardian> guardian_;
    std::unique_ptr<ThreadPool> thread_pool_;
    std::unique_ptr<AuthManager> auth_manager_;
    std::unique_ptr<KeyManager> key_manager_;

    r2r::scheduling::RuntimeProfiles scheduling_profiles_;
    r2r::scheduling::CapacityLedger replica_capacity_;
    ResourceStatus resource_status_;
    mutable std::mutex resource_mutex_;

    std::atomic<bool> occupied_{false};
    std::string occupier_uid_;
    mutable std::mutex occupy_mutex_;

    std::unique_ptr<TimeManager> time_manager_;
    std::unique_ptr<SignalRouter> signal_router_;
};

} // namespace r2r::core
