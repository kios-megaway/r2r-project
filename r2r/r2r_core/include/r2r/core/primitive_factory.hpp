#pragma once

#include "r2r/core/primitives.hpp"
#include <string>
#include <memory>
#include <map>
#include <optional>
#include <vector>
#include <functional>

namespace r2r::core {

class PrimitiveFactory {
public:
    static PrimitiveFactory& instance() {
        static PrimitiveFactory instance;
        return instance;
    }

    PrimitiveFactory(const PrimitiveFactory&) = delete;
    PrimitiveFactory& operator=(const PrimitiveFactory&) = delete;

    void set_python_primitive_dir(const std::string& path) { python_dir_ = path; }

    void register_primitive(const std::string& id, std::function<std::shared_ptr<IPrimitive>()> creator);
    void register_primitive(std::shared_ptr<IPrimitive> primitive);

    std::shared_ptr<IPrimitive> create(const std::string& primitive_id);

    /**
     * Return registered native primitive IDs for capability discovery.
     */
    std::vector<std::string> list_registered() const;

    /**
     * @brief takes a self-presentation of a C++ language
     *
     * Need to instantiate (spec() is a member function). C++ is very light in its primitive (only one).
     * Make_shared) so there's no cache here.
     */
    std::optional<PrimitiveSpec> describe(const std::string& primitive_id);

    /** @brief Python script directory for capability catalogue scanning */
    const std::string& python_primitive_dir() const { return python_dir_; }

    // Multi-process mode: dynamic creation
    std::shared_ptr<IPrimitive> create_python_adapter(const std::string& primitive_id);

private:
    PrimitiveFactory() = default;

    std::map<std::string, std::function<std::shared_ptr<IPrimitive>()>> creators_;
    std::string python_dir_ = "../r2r/primitives/python";
};

// 1. Basic Connecting Macro: responsible for generating identifiers from parameters
#define _R2R_CONCAT_IMPL(x, y) x##y

// 2. Spreading macros: responsible for spreading parameters first, then transmitting them to connect macros
#define _R2R_CONCAT(x, y) _R2R_CONCAT_IMPL(x, y)

// 3. end-use macro
// Use _R2R_CONCAT(Name_, __LINE__) to ensure that only structural names are generated
#define REGISTER_PRIMITIVE(TYPE, ID) \
    namespace { \
        struct _R2R_CONCAT(RegisterPrimitive_, __LINE__) { \
            _R2R_CONCAT(RegisterPrimitive_, __LINE__)() { \
                r2r::core::PrimitiveFactory::instance().register_primitive(ID, []() { \
                    return std::make_shared<TYPE>(); \
                }); \
            } \
        }; \
        static _R2R_CONCAT(RegisterPrimitive_, __LINE__) \
               _R2R_CONCAT(global_register_primitive_, __LINE__); \
    }

} // namespace r2r::core
