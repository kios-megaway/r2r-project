#pragma once
#include <r2r/core/python_rpc_value.hpp>
#include <r2r/primitive_abi.h>
#include <cmath>

namespace r2r::core {
// Decode directly to Python; no JSON text or intermediate Json tree is needed.
class PythonStreamValueReader {
    size_t budget_ = r2r::detail::topic_value_limit;
    void consume(size_t size) {
        if (size > budget_) throw std::runtime_error("Stream value exceeds 64 MiB");
        budget_ -= size;
    }
    pybind11::str text(const void* data, size_t size) {
        consume(size);
        if (size && !data) throw std::runtime_error("missing Stream string");
        return pybind11::str(size ? static_cast<const char*>(data) : "", size);
    }
public:
    pybind11::object read(const r2r_value_v1& value, size_t depth = 0) {
        namespace py = pybind11;
        if (depth > 64) throw std::runtime_error("Stream value nesting exceeds 64");
        consume(1);
        switch (value.kind) {
        case R2R_VALUE_NULL: return py::none();
        case R2R_VALUE_BOOL:
            if (value.scalar > 1) throw std::runtime_error("invalid Stream boolean");
            return py::bool_(value.scalar != 0);
        case R2R_VALUE_INT: {
            int64_t number; std::memcpy(&number, &value.scalar, sizeof(number));
            return py::int_(number);
        }
        case R2R_VALUE_UINT: return py::int_(value.scalar);
        case R2R_VALUE_FLOAT: {
            double number; std::memcpy(&number, &value.scalar, sizeof(number));
            if (!std::isfinite(number)) throw std::runtime_error("Stream floats must be finite");
            return py::float_(number);
        }
        case R2R_VALUE_STRING: return text(value.data, value.size);
        case R2R_VALUE_BYTES: {
            consume(value.size);
            if (value.size && !value.data) throw std::runtime_error("missing Stream bytes");
            return py::bytes(value.size ? static_cast<const char*>(value.data) : "", value.size);
        }
        case R2R_VALUE_ARRAY:
        case R2R_VALUE_OBJECT: {
            if (value.size > budget_ / sizeof(r2r_value_v1) || (value.size && !value.data))
                throw std::runtime_error("invalid Stream container");
            consume(value.size * sizeof(r2r_value_v1));
            const auto* children = static_cast<const r2r_value_v1*>(value.data);
            if (value.kind == R2R_VALUE_ARRAY) {
                py::list result(value.size);
                for (size_t i = 0; i < value.size; ++i) result[i] = read(children[i], depth + 1);
                return result;
            }
            py::dict result;
            for (size_t i = 0; i < value.size; ++i) {
                auto key = text(children[i].name, children[i].name_size);
                if (result.contains(key)) throw std::runtime_error("duplicate Stream member");
                result[key] = read(children[i], depth + 1);
            }
            return result;
        }
        default: throw std::runtime_error("invalid Stream value kind");
        }
    }
};

class __attribute__((visibility("hidden"))) PythonNativeStreamHost {
    pybind11::object operation_, error_;
    r2r_host_v1 host_{};
    static int call(void* opaque, const char* operation, const char* args,
                    const r2r_value_v1* input, r2r_value_receiver_v1 receiver,
                    void* receiver_context, r2r_buffer_v1* error) noexcept {
        namespace py = pybind11;
        py::gil_scoped_acquire acquire;
        auto& self = *static_cast<PythonNativeStreamHost*>(opaque);
        try {
            py::object arguments, payload = py::none();
            PythonStreamValueReader reader;
            if (args) {
                arguments = py::module_::import("json").attr("loads")(args);
                if (input) payload = reader.read(*input);
            } else {
                if (!input) throw std::runtime_error("missing Stream call envelope");
                auto envelope = reader.read(*input).cast<py::dict>();
                if (envelope.size() != 2 || !envelope.contains("args") || !envelope.contains("value"))
                    throw std::runtime_error("invalid Stream call envelope");
                arguments = envelope["args"];
                payload = envelope["value"];
            }
            auto value = self.operation_(operation, arguments, payload);
            if (value.is_none()) return 0;
            if (!receiver) return 1;
            const bool bytes = py::isinstance<py::dict>(arguments) &&
                arguments.cast<py::dict>().contains("stream_bytes") &&
                py::cast<bool>(arguments["stream_bytes"]);
            PythonRpcValue view(value, bytes);
            // The descriptors own their string references through the synchronous receiver.
            py::gil_scoped_release release;
            return receiver(receiver_context, view.get()) < 0 ? -1 : 1;
        } catch (const py::error_already_set& failure) {
            try { self.error_(failure.value(), reinterpret_cast<uintptr_t>(error)); } catch (...) {}
        } catch (const std::exception& failure) {
            try { self.error_(py::module_::import("builtins").attr("RuntimeError")(failure.what()),
                              reinterpret_cast<uintptr_t>(error)); } catch (...) {}
        } catch (...) {
            try { self.error_(py::module_::import("builtins").attr("RuntimeError")("native Stream host failed"),
                              reinterpret_cast<uintptr_t>(error)); } catch (...) {}
        }
        return -1;
    }
public:
    PythonNativeStreamHost(uintptr_t address, pybind11::object operation, pybind11::object error)
        : operation_(std::move(operation)), error_(std::move(error)) {
        const auto* original = reinterpret_cast<const r2r_host_v1*>(address);
        if (!original || original->abi_version != R2R_PRIMITIVE_ABI_VERSION ||
            original->struct_size < sizeof(r2r_host_v1))
            throw std::runtime_error("incompatible native Stream host");
        host_ = *original;
        host_.context = this;
        host_.capabilities |= R2R_HOST_CAP_STREAM_VALUE | R2R_HOST_CAP_VALUE_ARGS | R2R_HOST_CAP_STREAM_BYTES;
        host_.call_value = call;
    }
    uintptr_t address() const { return reinterpret_cast<uintptr_t>(&host_); }
};
inline void bind_native_stream_host(pybind11::module_& module) {
    pybind11::class_<PythonNativeStreamHost>(module, "_NativeStreamHost", pybind11::module_local())
        .def(pybind11::init<uintptr_t, pybind11::object, pybind11::object>())
        .def_property_readonly("address", &PythonNativeStreamHost::address);
}
} // namespace r2r::core
