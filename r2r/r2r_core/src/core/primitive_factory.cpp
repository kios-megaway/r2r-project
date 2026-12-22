#include "r2r/core/primitive_factory.hpp"
#include "r2r/core/python_process_pool.hpp"
#include <spdlog/spdlog.h>
#include <filesystem>
#include <algorithm>

namespace fs = std::filesystem;

namespace r2r::core {

void PrimitiveFactory::register_primitive(const std::string& id, std::function<std::shared_ptr<IPrimitive>()> creator) {
    creators_[id] = creator;
    spdlog::debug("[Factory] Registered C++ primitive: {}", id);
}

void PrimitiveFactory::register_primitive(std::shared_ptr<IPrimitive> primitive) {
    if (primitive) {
        creators_[primitive->name()] = [primitive]() { return primitive; };
        spdlog::debug("[Factory] Registered C++ primitive instance: {}", primitive->name());
    }
}

std::shared_ptr<IPrimitive> PrimitiveFactory::create(const std::string& primitive_id) {
    // 1. C++ registry Priority
    auto it = creators_.find(primitive_id);
    if (it != creators_.end()) {
        return it->second();
    }

    // 2. Python dynamic load
    // Replace '.' in ID with '_' to meet Python module naming specifications
    // For example, : "R2R.Compute.PyTest" -> "R2R_Compute_PyTest.py".
    std::string module_name = primitive_id;
    std::replace(module_name.begin(), module_name.end(), '.', '_');

    fs::path dir(python_dir_);
    // Two forms (same as the Primitive Catalog scan):
    //   1 Single document: <dir>/R2R_A_B.py
    //   2 Packet Directory: <dir>/R2R_A_B/_init__.py
    // importlib interprets the two in the same way that either presence is considered to be found here.
    fs::path file_form = dir / (module_name + ".py");
    fs::path pkg_form  = dir / module_name / "__init__.py";

    std::error_code ec;
    if (fs::exists(file_form, ec)) {
        // Python always works in the worker process: returns to nullptr and allows TaskScheduler
        // Route to the process pool (no Python module within the daemon process).
        spdlog::info("[Factory] Found Python script: {} (Module: {}) — 将在 worker 进程执行",
                     file_form.string(), module_name);
        return nullptr;
    }
    if (fs::exists(pkg_form, ec)) {
        spdlog::info("[Factory] Found Python package: {} (Module: {}) — 将在 worker 进程执行",
                     (dir / module_name).string(), module_name);
        return nullptr;
    }

    spdlog::warn("[Factory] Primitive '{}' not found (Checked C++ registry, {} 和 {})",
                 primitive_id, file_form.string(), pkg_form.string());
    return nullptr;
}

std::vector<std::string> PrimitiveFactory::list_registered() const {
    std::vector<std::string> ids;
    ids.reserve(creators_.size());
    for (const auto& [id, _] : creators_) ids.push_back(id);
    return ids;
}

std::optional<PrimitiveSpec> PrimitiveFactory::describe(const std::string& primitive_id) {
    auto it = creators_.find(primitive_id);
    if (it == creators_.end()) return std::nullopt;

    auto inst = it->second();
    if (!inst) return std::nullopt;

    auto spec = inst->spec();

    // id ** ' s unconditional ** is based on the registration key and cannot be filled back only when spec.id is empty.
    //
    // One class can register more than one ID (SafetyImpl together with R2R.Safety.Stop and
    // R2R.Recovery.Reset) and name() can only return one. spec() usually writes:
    // s.id = name(), so "no air cover" will get Recovery.Reset a copy.
    // Statement of self-claimed Safety.Stop - The key to the directory is not consistent with the content, and the model is generated from it.
    // action will point to another original.
    //
    // The registration key is the action field of the task yaml, so it's the only correct source.
    spec.id = primitive_id;
    spec.lang = "cpp";
    return spec;
}

std::shared_ptr<IPrimitive> PrimitiveFactory::create_python_adapter(const std::string& primitive_id) {
    // [ has abandoned ] multi-process mode and no longer uses PythonPrimitiveAdapter
    // Python primitives through PythonProcessPool
    spdlog::warn("[Factory] create_python_adapter() is deprecated, use PythonProcessPool instead");
    return nullptr;
}

} // namespace r2r::core
