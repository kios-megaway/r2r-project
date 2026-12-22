#include "r2r/core/primitive_registry.hpp"
#include <spdlog/spdlog.h>

namespace r2r::core {

void PrimitiveRegistry::register_primitive(std::shared_ptr<IPrimitive> primitive) {
    if (primitive) register_primitive(primitive->name(), primitive);
}

void PrimitiveRegistry::register_primitive(const std::string& id, std::shared_ptr<IPrimitive> primitive) {
    if (!primitive) return;
    if (id.empty()) throw std::invalid_argument("empty primitive id");
    registry_[id] = std::move(primitive);
}

std::shared_ptr<IPrimitive> PrimitiveRegistry::get_primitive(const std::string& name) const {
    auto it = registry_.find(name);
    if (it != registry_.end()) {
        return it->second;
    }
    spdlog::warn("Primitive not found: {}", name);
    return nullptr;
}

std::shared_ptr<IPrimitive> PrimitiveRegistry::get_primitive_silent(const std::string& name) const {
    auto it = registry_.find(name);
    if (it != registry_.end()) {
        return it->second;
    }
    return nullptr;
}

std::vector<std::string> PrimitiveRegistry::list_capabilities() const {
    std::vector<std::string> caps;
    for (const auto& [name, _] : registry_) {
        caps.push_back(name);
    }
    return caps;
}

} // namespace r2r::core