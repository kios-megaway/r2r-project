#pragma once

#include "r2r/core/primitives.hpp"
#include <pybind11/embed.h>
#include <string>
#include <future>

namespace py = pybind11;

namespace r2r::core {

class PythonPrimitiveAdapter : public IPrimitive {
public:
    // [ fixes the signature of ] to update the construction function and add the script_dir parameter
    // The error was reported because there were only two parameters accepted here, while the factory class passed three.
    PythonPrimitiveAdapter(const std::string& script_dir,
                           const std::string& module_name,
                           const std::string& class_name);

    std::string name() const override;
    double estimate_cost() const override;

    ExecutionResult execute_internal(const PrimitiveContext& ctx) override;

private:
    std::string module_name_;
    std::string class_name_;
    py::object py_instance_;
};

} // namespace r2r::core
