#include "r2r/core/r2r_context.hpp"
#include "r2r/core/primitive_factory.hpp"
#include "r2r/core/native_primitive.hpp"
#include "r2r/core/plugin_loader.hpp"
#include <spdlog/spdlog.h>
#include <filesystem>
#include <sstream>
#include <random>

namespace fs = std::filesystem;

namespace r2r::core {

namespace {

// Generates a node identity for uuid (a blank start-up and config is not given to node_uuid).
std::string gen_node_uuid() {
    static std::random_device rd;
    static std::mt19937 gen(rd());
    static std::uniform_int_distribution<int> dis(0, 15);
    static const char* hex = "0123456789abcdef";
    std::string s = "node_";
    for (int i = 0; i < 12; ++i) s += hex[dis(gen)];
    return s;
}

// The C++/Python plugin directory (loading .so + with Python directory). Init and reload.
void load_plugins_from_cfg(const ContextConfig& cfg) {
    std::vector<std::string> plugins = cfg.explicit_plugins;
    if (!cfg.cpp_primitive_dir.empty() && fs::exists(cfg.cpp_primitive_dir)) {
        for (const auto& e : fs::directory_iterator(cfg.cpp_primitive_dir))
            if (e.path().extension() == ".so") plugins.push_back(e.path().string());
    }
    PluginLoader::load_plugins(plugins);
    if (!cfg.python_primitive_dir.empty())
        PrimitiveFactory::instance().set_python_primitive_dir(cfg.python_primitive_dir);
}

// Register in registry (C++ instantiate; Python lives by document in original).
// The first caller before reload should be registry.clar().
void register_capabilities(PrimitiveRegistry& registry, const Manifest& manifest,
                           const std::string& python_dir) {
    int loaded = 0;
    for (const auto& cap : manifest.capabilities) {
        const std::string& prim_id = cap.id;
        if (native_packages().count(prim_id)) { ++loaded; continue; }
        auto inst = PrimitiveFactory::instance().create(prim_id);
        auto impl_str = [&] {
            std::stringstream ss;
            for (size_t i = 0; i < cap.implementations.size(); ++i) {
                ss << cap.implementations[i].name << "(" << cap.implementations[i].profiles.size() << " profiles)";
                if (i + 1 < cap.implementations.size()) ss << ", ";
            }
            return ss.str();
        };
        if (inst) {
            registry.register_primitive(prim_id, inst);
            ++loaded;
            spdlog::info("Capability activated: {} -> [{}]", prim_id, impl_str());
        } else {
            // The original Python language is implemented in the worker process, is not instantiated within the daemon and is judged by the existence of a document.
            // Two forms (consistent with PrimitiveCatalog/ PrimitiveFactory):
            //   1 Single document: <dir>/R2R_A_B.py2 package catalogue: <dir>/R2R_A_B/_init__.py
            std::string module = prim_id;
            std::replace(module.begin(), module.end(), '.', '_');
            std::error_code ec;
            bool found = !python_dir.empty() &&
                (fs::exists(python_dir + "/" + module + ".py", ec) ||
                 fs::exists(python_dir + "/" + module + "/__init__.py", ec));
            if (found) {
                ++loaded;
                spdlog::info("Capability activated (Python): {} -> [{}]", prim_id, impl_str());
            } else {
                spdlog::warn("Capability declared but not found: {}", prim_id);
            }
        }
    }
    spdlog::info("Registered {} capabilities", loaded);
}

}  // namespace

R2RContext::R2RContext(const ContextConfig& config)
    : config_(config) {
}

// From config built Manifest. Manifest empty. uuid crucified to penned_uid
// (In non-empty time); otherwise use manifest to bring uuid; respace to create. Drop an anomaly means that the resolution failed.
std::unique_ptr<Manifest> R2RContext::build_manifest(const ContextConfig& cfg,
                                                     const std::string& pinned_uuid) {
    auto m = std::make_unique<Manifest>();
    // manifest_path does not have a = empty state (user does not have engineering / capability), which is the legal starting point.
    // No error reported, no manifest left. Only the file exists but the format is bad is the real error (by ManifestParser).
    if (!cfg.manifest_path.empty()) {
        if (fs::exists(cfg.manifest_path)) {
            *m = ManifestParser::load(cfg.manifest_path);
        } else {
            spdlog::info("[Context] 未找到 manifest（空态，无能力）：{}", cfg.manifest_path);
        }
    }
    if (!pinned_uuid.empty()) {
        // Node identity is the < Project uuid>@< machine suffixed >. Compared with the manifest prefix removed
        // Naked uuid is the same prefix as : = normal ( identity is the "the manifest uuid + machine suffix" ), does not warn.
        // Only the prefixes (reload to a different project uuid) remind of the "reloading of the old identity."
        std::string pinned_prefix = pinned_uuid.substr(0, pinned_uuid.find('@'));
        if (!m->uuid.empty() && m->uuid != pinned_prefix)
            spdlog::warn("[Context] manifest uuid '{}' 与当前节点身份前缀 '{}' 不同，沿用节点身份（reload 不改身份）",
                         m->uuid, pinned_prefix);
        m->uuid = pinned_uuid;
    } else if (m->uuid.empty()) {
        m->uuid = gen_node_uuid();
    }
    return m;
}

const Manifest* R2RContext::install_manifest(std::unique_ptr<Manifest> m) {
    std::lock_guard<std::mutex> lock(manifest_reload_mutex_);
    const Manifest* raw = m.get();
    manifest_versions_.push_back(std::move(m));   // The old version is not deleted, the old reader's & is not dying.
    manifest_ptr_.store(raw, std::memory_order_release);
    return raw;
}

bool R2RContext::init() {
    spdlog::info("Initializing R2R Context...");
    load_plugins_from_cfg(config_);
    try {
        // Node identity: config.node_uuid gives priority (permanent /), otherwise produced by manifest uuid.
        // For the first time, it was determined, after which the reload was all nailed to it.
        node_uuid_ = config_.node_uuid;
        auto m = build_manifest(config_, node_uuid_);
        node_uuid_ = m->uuid;                    // Backfill (provided or generated by manifest)
        install_manifest(std::move(m));
        spdlog::info("Manifest loaded: UUID={}{}", node_uuid_,
                     config_.manifest_path.empty() ? " (空态：无工程)" : "");

        // Core components (process level, identity-related) - Only once in init, reload never rebuilds.
        crdt_graph_ = std::make_unique<r2r::semantic::CrdtGraph>(node_uuid_);
        guardian_ = std::make_unique<Guardian>(config_.safety_config);
        // Thread pool size: synchronized execution of each step in a thread, blocking return to the primitive; permanent step
        // Never return poignantly occupying a thread. So you must have the upper limit of the Worker pool or send a permanent step
        // Queued hungry because the threads are not enough (even if the worker is free). 0 = back to old default 4.
        {
            int tp = config_.thread_pool_size > 0 ? config_.thread_pool_size : 4;
            thread_pool_ = std::make_unique<ThreadPool>(static_cast<size_t>(tp));
            spdlog::info("Thread pool size: {}", tp);
        }
        auth_manager_ = std::make_unique<AuthManager>(config_.cluster_secret, config_.token_ttl);
        key_manager_ = std::make_unique<KeyManager>(config_.role == "ca", config_.cluster_secret);
        // CA starts with the issuance of the first session key , without a key. node does not issue ,, etc.
        if (config_.role == "ca") {
            key_manager_->issue_new_key();
        }
        time_manager_ = std::make_unique<TimeManager>();
        signal_router_ = std::make_unique<SignalRouter>(*this);
        spdlog::info("Core components initialized.");

        register_capabilities(registry_, manifest(), config_.python_primitive_dir);
        return true;
    } catch (const std::exception& e) {
        spdlog::critical("Context initialization failed: {}", e.what());
        return false;
    }
}

bool R2RContext::reload_manifest(const ContextConfig& new_cfg) {
    try {
        load_plugins_from_cfg(new_cfg);          // New project .so/ python directory
        // Nailed identity: Follow node_uuid_ and never change identity because of the new manifest.
        auto m = build_manifest(new_cfg, node_uuid_);
        install_manifest(std::move(m));          // Atoms for pins. Old editions are still on hold.
        // Re-registration capacity: if the previous project has been cleared, it will be registered as new manifest.
        registry_.clear();
        register_capabilities(registry_, manifest(), new_cfg.python_primitive_dir);
        // Updates the project-related fields in config (for subsequent reference; identity field remains unchanged).
        config_.manifest_path = new_cfg.manifest_path;
        config_.python_primitive_dir = new_cfg.python_primitive_dir;
        config_.cpp_primitive_dir = new_cfg.cpp_primitive_dir;
        config_.explicit_plugins = new_cfg.explicit_plugins;
        spdlog::info("[Context] manifest reloaded: {} caps, UUID={} (身份不变)",
                     manifest().capabilities.size(), node_uuid_);
        return true;
    } catch (const std::exception& e) {
        spdlog::error("[Context] reload_manifest 失败（保留原 manifest）: {}", e.what());
        return false;
    }
}

void R2RContext::update_resource_status(const ResourceStatus& status) {
    std::lock_guard<std::mutex> lock(resource_mutex_);
    resource_status_ = status;
    if (guardian_) {
        guardian_->feed_watchdog();
        guardian_->check_vital_signs(status);
    }
}

ResourceStatus R2RContext::get_resource_status() const {
    std::lock_guard<std::mutex> lock(resource_mutex_);
    return resource_status_;
}

bool R2RContext::try_occupy(const std::string& requester_uid) {
    std::lock_guard<std::mutex> lock(occupy_mutex_);
    if (!occupied_) {
        occupied_ = true;
        occupier_uid_ = requester_uid;
        spdlog::info("[Lock] Device occupied by: {}", requester_uid);
        return true;
    }
    if (occupier_uid_ == requester_uid) return true;
    spdlog::warn("[Lock] Occupy failed. Requester: {}, Owner: {}", requester_uid, occupier_uid_);
    return false;
}

void R2RContext::release_occupy(const std::string& requester_uid) {
    std::lock_guard<std::mutex> lock(occupy_mutex_);
    if (occupied_ && occupier_uid_ == requester_uid) {
        occupied_ = false;
        occupier_uid_ = "";
        spdlog::info("[Lock] Device released by: {}", requester_uid);
    }
}

bool R2RContext::is_available_for(const std::string& requester_uid) const {
    std::lock_guard<std::mutex> lock(occupy_mutex_);
    if (!occupied_) return true;
    return occupier_uid_ == requester_uid;
}

std::string R2RContext::get_occupier() const {
    std::lock_guard<std::mutex> lock(occupy_mutex_);
    return occupier_uid_;
}

} // namespace r2r::core
