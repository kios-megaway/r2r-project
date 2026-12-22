#include "r2r/core/native_primitive.hpp"
#include "r2r/collab/task_goal.hpp"
#include "r2r/core/primitive_catalog.hpp"

#include "r2r/core/primitive_factory.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>

namespace fs = std::filesystem;

namespace r2r::core {

std::string PrimitiveCatalog::module_to_id(const std::string& module_name) {
    // The author's suffix (after the last "_") does not take part in '_' →.', otherwise __acme will become .acme.
    const auto at = module_name.find('@');
    if (at != std::string::npos) return module_to_id(module_name.substr(0, at)) + module_name.substr(at);
    const auto sep = module_name.rfind("__");
    const bool has_author = sep != std::string::npos && sep > 0 && sep + 2 < module_name.size();
    std::string id = has_author ? module_name.substr(0, sep) : module_name;
    std::replace(id.begin(), id.end(), '_', '.');
    if (has_author) id += module_name.substr(sep);
    return id;
}

void PrimitiveCatalog::build(const std::vector<EnvironmentScan>& dirs) {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();

    // --- C++ side: spec is directly available in the main process, so it's all taken to --- at once
    auto& factory = PrimitiveFactory::instance();
    const size_t cpp_count = factory.list_registered().size();
    for (const auto& id : factory.list_registered()) {
        CatalogEntry e;
        auto spec = factory.describe(id);
        e.spec = spec ? *spec : PrimitiveSpec::stub(id, "cpp");
        // C++ does not have a "extractor failure" in its primitive: spec() is a false call within the process.
        // So it's always marked resolved, so it doesn't get lazy.
        e.resolved = true;
        // C++ Original unnamed environment (runs directly within the daemon process without taking Python worker drums).
        entries_[id] = std::move(e);
    }

    for (const auto& item : native_packages()) {
        if (entries_.count(item.first)) throw std::runtime_error("duplicate native/legacy primitive id: " + item.first);
        CatalogEntry entry;
        entry.reference=item.first; entry.spec=item.second.spec; entry.environment=item.second.environment(); entry.resolved=true;
        entries_.emplace(item.first,std::move(entry));
    }

    // A list of the files in each Python environment directory, and no modules are imported.
    // The default directory (name="") should be at the top of the list so that it can be maintained first and foremost in the event of a conflict of names across environments.
    for (const auto& scan : dirs) {
        if (scan.dir.empty()) continue;

        std::error_code ec;
        if (!fs::exists(scan.dir, ec) || !fs::is_directory(scan.dir, ec)) {
            // The name environment directory may not yet be available, only warn is not blocked.
            spdlog::warn("[Catalog] 环境 '{}' 的原语目录不存在: {}",
                         scan.name.empty() ? "(default)" : scan.name, scan.dir);
            continue;
        }

        for (const auto& de : fs::directory_iterator(scan.dir, ec)) {
            if (ec) break;

            const auto& p = de.path();

            // Files and packages may carry an @version suffix; declarations keep the stable ID.
            std::string stem;
            std::string script_path;

            if (de.is_regular_file()) {
                if (p.extension() != ".py") continue;
                stem = p.stem().string();
                script_path = p.string();
            } else if (de.is_directory()) {
                // Packet directory: __init__.py (exposure UserPrimitive) must be included, otherwise it is not the primitive package.
                std::error_code iec;
                fs::path init_py = p / "__init__.py";
                if (!fs::exists(init_py, iec) || !fs::is_regular_file(init_py, iec)) continue;
                stem = p.filename().string();
                script_path = init_py.string();
            } else {
                continue;
            }

            // R2R_ prefixes only: .backup, __init__, etc.
            // And the original loader is itself located by R2R.A.B → R2R_A_B.
            // The / catalogue, which does not correspond to this name, can never be called in the primitive.
            if (stem.rfind("R2R_", 0) != 0) continue;

            std::string id = module_to_id(stem);
            if (const auto at=id.find('@'); at!=std::string::npos)
                (void)primitive_reference(primitive_base_id(id),id.substr(at+1));

            // A reference has one backend and one owning environment.
            auto existing = entries_.find(id);
            if (existing != entries_.end()) {
                if(existing->second.environment.rfind(kNativeEnvironment,0)==0)
                    throw std::runtime_error("duplicate C++/Python primitive id: " + id);
                const bool prev_is_python = !existing->second.script_path.empty();
                if (prev_is_python) {
                    spdlog::error(
                        "[Catalog] 跨环境同名原语 '{}' 冲突：已在环境 '{}'（{}），"
                        "忽略环境 '{}' 的 {}。同一版本引用只能属于一个环境目录。",
                        id, existing->second.environment.empty() ? "(default)"
                                                                 : existing->second.environment,
                        existing->second.script_path,
                        scan.name.empty() ? "(default)" : scan.name, script_path);
                }
                continue;
            }

            CatalogEntry e;
            e.reference = id;
            e.spec = PrimitiveSpec::stub(primitive_base_id(id), "python");
            if (const auto at=id.find('@'); at!=std::string::npos) e.spec.version=id.substr(at+1);
            e.script_path = script_path;
            e.environment = scan.name;  // Run-time positioning environment extrapolated by directory
            e.resolved = false;
            entries_[id] = std::move(e);
        }
    }

    // Runtime-owned goal ingress: never requires an application manifest/file entry.
    CatalogEntry internal;
    internal.spec = PrimitiveSpec::from_json(r2r::collab::task_service_spec());
    internal.script_path = "<runtime:r2r.task_service>";
    internal.resolved = true;
    entries_[internal.spec.id] = std::move(internal);

    spdlog::info("[Catalog] 已构建：{} 个原语（C++ {} + Python {}），扫描 {} 个环境目录",
                 entries_.size(), cpp_count + native_packages().size(), entries_.size() - cpp_count - native_packages().size(), dirs.size());
}

void PrimitiveCatalog::add_installed(const CatalogEntry& entry) {
    require_valid_primitive_spec(entry.spec.to_json());
    std::lock_guard<std::mutex> lock(mutex_);
    const auto key=entry.reference.empty()?entry.spec.id:entry.reference;
    if(entries_.count(key))throw std::runtime_error("primitive is already installed: "+key);
    entries_.emplace(key,entry);
}

std::string PrimitiveCatalog::environment_of(const std::string& primitive_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(primitive_id);
    if (it == entries_.end() && primitive_id.find('@') != std::string::npos) it=entries_.find(primitive_base_id(primitive_id));
    return it == entries_.end() ? std::string{} : it->second.environment;
}

bool PrimitiveCatalog::is_python(const std::string& primitive_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(primitive_id);
    if (it == entries_.end() && primitive_id.find('@') != std::string::npos) it=entries_.find(primitive_base_id(primitive_id));
    // The Python entry fills the script_path; the C++ entry is empty for the build.
    return it != entries_.end() && !it->second.script_path.empty();
}

void PrimitiveCatalog::resolve_locked(CatalogEntry& e) {
    if (e.resolved) return;
    e.resolved = true;  // We'll take the place of success or failure, and avoid paying the import all the time.

    if (!resolver_) {
        e.resolve_error = "未配置 Python spec 提取器（进程池未初始化？）";
        return;
    }

    std::string err;
    // Call e.environment, get the describe route to the worker barrel in the primitive environment.
    auto j = resolver_(e.reference.empty() ? e.spec.id : e.reference, e.environment, &err);
    if (!j) {
        e.resolve_error = err;
        spdlog::debug("[Catalog] {} 无声明: {}", e.spec.id, err);
        return;
    }

    if (j->is_null()) return;
    auto errors = validate_primitive_spec(*j);
    if (j->is_object() && j->value("id", nlohmann::json()) != e.spec.id)
        errors.push_back("id: declaration differs from catalog id " + e.spec.id);
    if (!errors.empty()) {
        e.resolve_error = "Primitive spec validation failed";
        for (const auto& error : errors) e.resolve_error += "\n  " + error;
        return;
    }
    auto parsed = PrimitiveSpec::from_json(*j);
    if (!e.reference.empty() && e.reference.find('@') != std::string::npos &&
        primitive_reference(parsed.id, parsed.version) != e.reference) {
        e.resolve_error = "version: declaration differs from installed reference " + e.reference;
        return;
    }
    // Identity has been checked above; execution language follows the backend.
    parsed.id = e.spec.id;
    parsed.lang = "python";
    parsed.spec_declared = true;

    // This post is part of our special coverage of spec.environment, which is an authoritative statement of the primitive.
    // e.environment is the run-time location environment extrapolated by the directory in which the file is located. Both are not empty and inconsistent
    // Indicates that the primitive has been placed in the wrong directory (or the statement has been miswritten), and that the tag resolve_error is not scheduled to prevent the task from being performed
    // spec does not write (empty) and releases (incompatible with the primitive).
    if (!parsed.environment.empty() && parsed.environment != e.environment) {
        e.resolve_error = "spec.environment='" + parsed.environment +
                          "' 与所在目录环境='" + (e.environment.empty() ? "(default)" : e.environment) +
                          "' 冲突，拒绝加载";
        spdlog::error("[Catalog] {} {}", e.spec.id, e.resolve_error);
        // Reservations to stub spec (not to include contradictory declarations), resolved is in place.
        return;
    }

    e.spec = std::move(parsed);
}

void PrimitiveCatalog::load_offline_contracts(const nlohmann::json& declarations) {
    if (!declarations.is_array()) throw std::invalid_argument("contracts.primitives must be an array");
    std::map<std::string, CatalogEntry> replacement;
    for (const auto& declaration : declarations) {
        const auto errors = validate_primitive_spec(declaration);
        if (!errors.empty()) throw std::invalid_argument("invalid offline contract: " + errors.front());
        if (!declaration.value("spec_declared", true)) throw std::invalid_argument("offline contract must be complete");
        CatalogEntry entry;
        entry.spec = PrimitiveSpec::from_json(declaration);
        entry.spec.spec_declared = true;
        entry.environment = entry.spec.environment;
        entry.resolved = true;
        const auto id = entry.spec.id;
        const auto reference=primitive_reference(id,entry.spec.version);
        if (replacement.count(reference) || (replacement.count(id) && replacement.at(id).spec.version==entry.spec.version))
            throw std::invalid_argument("duplicate offline contract: " + reference);
        entry.reference=replacement.count(id)?reference:id;
        const auto key=entry.reference;
        replacement.emplace(key,std::move(entry));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    entries_ = std::move(replacement);
    resolver_ = {};
}

std::vector<CatalogEntry> PrimitiveCatalog::list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<CatalogEntry> out;
    out.reserve(entries_.size());
    for (const auto& [_, e] : entries_) out.push_back(e);
    return out;
}

std::optional<PrimitiveSpec> PrimitiveCatalog::describe(const std::string& primitive_id) {
    return describe(primitive_id, nullptr);
}

std::optional<PrimitiveSpec> PrimitiveCatalog::describe(const std::string& primitive_id,
                                                        std::string* resolution_error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (resolution_error) resolution_error->clear();
    auto it = entries_.find(primitive_id);
    const bool versioned = primitive_id.find('@') != std::string::npos;
    const bool fallback = it == entries_.end() && versioned;
    if (fallback) it = entries_.find(primitive_base_id(primitive_id));
    if (it == entries_.end()) return std::nullopt;
    resolve_locked(it->second);
    const auto& entry = it->second;
    if (resolution_error && resolver_) *resolution_error = entry.resolve_error;
    if (versioned && !entry.resolve_error.empty()) return std::nullopt;
    if (fallback && (!entry.spec.spec_declared ||
        primitive_reference(entry.spec.id, entry.spec.version) != primitive_id)) return std::nullopt;
    return entry.spec;
}

bool PrimitiveCatalog::contains(const std::string& primitive_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.count(primitive_id) > 0;
}

size_t PrimitiveCatalog::warm_all() {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t declared = 0;
    for (auto& [_, e] : entries_) {
        resolve_locked(e);
        if (e.spec.spec_declared) ++declared;
    }
    return declared;
}

nlohmann::json PrimitiveCatalog::coverage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t total = entries_.size(), declared = 0, cpp_n = 0, py_n = 0, unresolved = 0;
    for (const auto& [_, e] : entries_) {
        if (e.spec.spec_declared) ++declared;
        if (!e.resolved) ++unresolved;
        if (e.spec.lang == "cpp") ++cpp_n; else ++py_n;
    }
    nlohmann::json j;
    j["total"] = total;
    j["declared"] = declared;
    j["cpp"] = cpp_n;
    j["python"] = py_n;
    // Number of entries that have not been extracted. declared makes sense only to the extent that they have been extracted -
    // Without this number, "only 5 of 37 has been declared" will be misinterpreted as having a low coverage.
    // And it's probably just that it hasn't been asked yet.
    j["unresolved"] = unresolved;
    return j;
}

}  // namespace r2r::core
