/**
 * @file primitive_catalog.hpp
 * Combined native and Python capability catalog.
 *
 * Native declarations come from PrimitiveFactory::spec(). Python discovery lists
 * files first; describe() imports through a Worker and caches metadata on demand.
 * Use describe() or warm_all() when full declarations are required.
 */

#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "r2r/core/primitive_spec.hpp"

namespace r2r::core {

/**
 * @brief an entry in the directory
 */
struct CatalogEntry {
    PrimitiveSpec spec;
    std::string reference;
    /// script path for Python primitive; C++ primitive is empty
    std::string script_path;
    /**
     * Environment inferred from the primitive file's directory.
     *
     * primitives/python selects the default environment; venvs/<env>/primitives selects
     * <env>. This routes discovery and execution, while spec.environment declares the
     * primitive's required environment. Resolution verifies that the two agree.
     */
    std::string environment;
    /**
     * Whether extraction of the real spec has already been attempted.
     *
     * This differs from spec_declared: an undeclared legacy primitive can still be
     * resolved. Keeping both flags prevents repeated imports of such modules.
     */
    bool resolved = false;
    /// The reason for the extraction failure (module import error, etc.) is for list to report for ease of search.
    std::string resolve_error;
};

/**
 * Primitive directory and environment to scan.
 *
 * An empty name selects the default environment. daemon_main converts configured
 * environments into this lightweight list without coupling the catalog to config.
 */
struct EnvironmentScan {
    std::string name;  // Environmental name (""= default)
    std::string dir;   // Primitive directory of the environment
};

/**
 * @brief capability catalog
 *
 * Thread security: daemon's command is multi-wire (each connected to a thread) and it's not the same.
 * And lazy loads write caches, so all interviews are under mutex.
 */
class PrimitiveCatalog {
public:
    /**
     * Injected Python spec extractor.
     *
     * Injection keeps catalog tests independent of the Worker pool and its startup
     * order. JSON null means no declaration; nullopt plus error means extraction failed.
     */
    // resolve_locked enters the environment extrapolation of the describe route to the corresponding Worker.
    using PythonSpecResolver =
        std::function<std::optional<nlohmann::json>(const std::string& primitive_id,
                                                    const std::string& environment,
                                                    std::string* error)>;

    PrimitiveCatalog() = default;

    /**
     * Enumerate native and versioned Python primitives without importing Python.
     *
     * Source directories supply each entry's environment. Duplicate references across
     * environments report a conflict and retain the first entry; the default directory
     * is scanned first.
     */
    void build(const std::vector<EnvironmentScan>& dirs);

    /**
     * @brief Backward compatible packaging: a single directory = only sweeps the default environment (name="")
     */
    void build(const std::string& python_dir) { build(std::vector<EnvironmentScan>{{"", python_dir}}); }

    // Replace discovery with validated declarations for offline tooling; never imports code.
    void load_offline_contracts(const nlohmann::json& declarations);

    void set_python_resolver(PythonSpecResolver r) { resolver_ = std::move(r); }

    void add_installed(const CatalogEntry& entry);

    /**
     * Return the environment inferred during directory scanning in O(1).
     *
     * This lookup performs no describe/import. Unknown IDs and default-directory
     * entries return an empty string. spec.environment is validated separately.
     */
    std::string environment_of(const std::string& primitive_id) const;

    /**
     * Return whether a catalog entry is Python, without resolving its spec.
     *
     * A populated script_path marks a Python entry. This covers named-environment
     * directories as well as the default directory.
     */
    bool is_python(const std::string& primitive_id) const;

    /**
     * All @brief entries. Python entries are stub when they are not resolve. See the file header.
     */
    std::vector<CatalogEntry> list() const;

    /**
     * @brief takes a spec in a single primitive and drops the load if necessary
     * @return nullopt indicates that the ID does not exist in the directory
     */
    std::optional<PrimitiveSpec> describe(const std::string& primitive_id);
    std::optional<PrimitiveSpec> describe(const std::string& primitive_id,
                                          std::string* resolution_error);

    /** @brief Existence of the primitive in the directory */
    bool contains(const std::string& primitive_id) const;

    /**
     * Extract all Python declarations for complete exports or manual inspection.
     *
     * This imports every module through Workers and is outside the hot path.
     * Return the number of successfully extracted declarations.
     */
    size_t warm_all();

    /** @brief Statistics: Total / Declared */
    nlohmann::json coverage() const;

    /// Module name ID: R2R_Res_Camera R2R.Res.Camera.
    /// At the end, the author of `__, `, is the author's suffix and retains: R2R_Vision_Detect__acme → R2R.Vision.Detect__acme.
    /// The reverse direction (ID module name) is '.'→'_', Worker / factory is directly used, not through here.
    static std::string module_to_id(const std::string& module_name);

private:

    /// The caller must be locked
    void resolve_locked(CatalogEntry& e);

    mutable std::mutex mutex_;
    std::map<std::string, CatalogEntry> entries_;
    PythonSpecResolver resolver_;
};

}  // namespace r2r::core
