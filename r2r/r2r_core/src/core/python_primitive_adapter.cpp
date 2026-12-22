#include "r2r/core/python_primitive_adapter.hpp"
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>
#include <filesystem>

#include <pybind11/pybind11.h>
#include <pybind11/embed.h>

// Introduction of C++ <-> Python interoperable definition of packing group
#include "r2r/python/py_wrappers.hpp"

namespace r2r::core {

using namespace r2r::python;

PythonPrimitiveAdapter::PythonPrimitiveAdapter(const std::string& script_dir,
                                               const std::string& module_name,
                                               const std::string& class_name)
    : module_name_(module_name), class_name_(class_name) {

    try {
        py::gil_scoped_acquire acquire;

        py::module_ sys = py::module_::import("sys");
        bool path_exists = false;

        // Check if script_dir is in sys.path
        for (auto p : sys.attr("path")) {
            if (p.cast<std::string>() == script_dir) {
                path_exists = true;
                break;
            }
        }

        if (!path_exists) {
            sys.attr("path").attr("append")(script_dir.c_str());
            spdlog::debug("[Python] Added script dir to sys.path: {}", script_dir);
        }

        // Dynamic Load Modules and Classes
        py::module_ module = py::module_::import(module_name.c_str());
        py::object cls = module.attr(class_name.c_str());

        // Example object
        py_instance_ = cls();

        spdlog::info("[Python] Successfully loaded primitive: {}.{}", module_name, class_name);

    } catch (const std::exception& e) {
        spdlog::error("[Python] Failed to load {}.{}: {}", module_name, class_name, e.what());
        throw;
    }
}

std::string PythonPrimitiveAdapter::name() const {
    try {
        py::gil_scoped_acquire acquire;
        if (py::hasattr(py_instance_, "name")) {
            return py_instance_.attr("name")().cast<std::string>();
        }
        return "Python.Unknown";
    } catch (...) {
        return "Python.Error";
    }
}

double PythonPrimitiveAdapter::estimate_cost() const {
    try {
        py::gil_scoped_acquire acquire;
        if (py::hasattr(py_instance_, "estimate_cost")) {
            return py_instance_.attr("estimate_cost")().cast<double>();
        }
        return 1.0;
    } catch (...) {
        return 1.0;
    }
}

ExecutionResult PythonPrimitiveAdapter::execute_internal(const PrimitiveContext& ctx) {
    try {
        py::gil_scoped_acquire acquire;

        std::string params_str = ctx.params.dump();

        // [Context Injection] Injecting C++ Context (Supported by Zero-Copy/ Shared Memory)

        // 1. ensures that the r2r_py module is loaded and the type registration is effective
        // (r2r_py is our built-in module ) as defined in bindings.cpp
        py::module_ r2r_py = py::module_::import("r2r_py");

        // 2. Construct C++ Packaging Object
        PyPrimitiveContext cpp_wrapper(ctx);

        // 3. to Python object
        py::object py_ctx_wrapper = py::cast(&cpp_wrapper);

        // 4. injects into the _cpp_context attribute of the Python instance
        // Both base class and decorator modes rely on this attribute to access bottom capabilities
        py::setattr(py_instance_, "_cpp_context", py_ctx_wrapper);

        // 5. Call for means of implementation
        py::object result_obj;

        // [New Feature] Prioritize 'execute_wrapper' (SDK base group mode )
        // The base class R2RPrimitiveBase provides the execute_wrapper method for initializing the context of ThreadLocal
        if (py::hasattr(py_instance_, "execute_wrapper")) {
            result_obj = py_instance_.attr("execute_wrapper")(params_str);
        }
        // [Fallback] back to the old 'execute' ( / decorator mode )
        else if (py::hasattr(py_instance_, "execute")) {
            result_obj = py_instance_.attr("execute")(params_str);
        }
        else {
            return ExecutionResult{false, "Python class missing 'execute' method"};
        }

        // 6. Cleanup Reference ( Options to Prevent Cyclical Reference or Resource Leaking )
        if (py::hasattr(py_instance_, "_cpp_context")) {
            py::delattr(py_instance_, "_cpp_context");
        }

        // 7. parsing return result (Dict -> ExecutionResult)
        bool success = false;
        std::string message = "";
        nlohmann::json data;

        if (result_obj.contains("success")) {
            success = result_obj["success"].cast<bool>();
        }

        if (result_obj.contains("message")) {
            message = result_obj["message"].cast<std::string>();
        }

        if (result_obj.contains("data") && !result_obj["data"].is_none()) {
            try {
                // Sequence Python dictionary back to JSON string and resolve to nlohmann::json
                // ( is designed to deal with complex nesting structures, which, despite performance losses, are acceptable ) on the control plane.
                py::module_ json_mod = py::module_::import("json");
                std::string data_str = json_mod.attr("dumps")(result_obj["data"]).cast<std::string>();
                data = nlohmann::json::parse(data_str);
            } catch (const std::exception& e) {
                spdlog::warn("[Python] Failed to serialize returned data: {}", e.what());
            }
        }

        // Note: Blob data returns usually don't go here to the result_obj.
        // It's a Python code that directly operates _cpp_context.add_blob() ( if it supports ).
        // Or add an extra logic to this adapter to extract bytes fields from result_obj.
        // The current design tends to allow the Python base class to handle add_blob.

        ExecutionResult result{success, message, 0, data};
        if(result_obj.contains("checkpoint") && !result_obj["checkpoint"].is_none()) {
            auto raw=py::module_::import("json").attr("dumps")(result_obj["checkpoint"]).cast<std::string>();
            result.checkpoint=nlohmann::json::parse(raw);
        }
        return result;

    } catch (const std::exception& e) {
        spdlog::error("[Python] Execution error in {}: {}", module_name_, e.what());
        return ExecutionResult{false, std::string("Python Exception: ") + e.what()};
    }
}

} // namespace r2r::core
