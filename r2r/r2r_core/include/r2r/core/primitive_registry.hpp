#pragma once

#include "r2r/core/primitives.hpp"
#include <unordered_map>
#include <memory>
#include <string>
#include <vector>

namespace r2r::core {

class PrimitiveRegistry {
public:
    // Example of registered primitive
    void register_primitive(std::shared_ptr<IPrimitive> primitive);
    void register_primitive(const std::string& id, std::shared_ptr<IPrimitive> primitive);

    // Find original ( returns weak-type interface )
    std::shared_ptr<IPrimitive> get_primitive(const std::string& name) const;

    // Silently search for primitives (not printing warnings) for scenarios such as metadata queries
    std::shared_ptr<IPrimitive> get_primitive_silent(const std::string& name) const;

    // Pandemic search ( returns the strong type interface )
    template <typename T>
    std::shared_ptr<T> get(const std::string& name) const {
        auto prim = get_primitive(name);
        return std::dynamic_pointer_cast<T>(prim);
    }

    // Get All Registered Capabilities Lists
    std::vector<std::string> list_capabilities() const;

    // Empty all registered primitives (examples of C++ capability for project switching to / during reloading).
    void clear() { registry_.clear(); }

private:
    std::unordered_map<std::string, std::shared_ptr<IPrimitive>> registry_;
};

} // namespace r2r::core
