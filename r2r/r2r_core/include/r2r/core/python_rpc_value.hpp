#pragma once
#include <r2r/core/native_rpc_codec.hpp>
#include <pybind11/pybind11.h>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

namespace r2r::core {
// Strings remain owned by immutable Python objects until encoding completes.
class PythonRpcValue {
    bool stream_bytes_ = false;
    std::vector<pybind11::object> strings_;
    std::vector<std::unique_ptr<r2r_value_v1[]>> containers_;
    r2r_value_v1 root_{};
    size_t budget_ = r2r::detail::topic_value_limit;
    void consume(size_t n) {
        if (n > budget_) throw std::runtime_error("RPC working storage exceeds 64 MiB");
        budget_ -= n;
    }
    const char* text(PyObject* value, size_t& size) {
        Py_ssize_t length;
        const char* data = PyUnicode_AsUTF8AndSize(value, &length);
        if (!data) throw pybind11::error_already_set();
        size = static_cast<size_t>(length);
        consume(size);
        strings_.push_back(pybind11::reinterpret_borrow<pybind11::object>(value));
        return data;
    }
    void build(PyObject* value, r2r_value_v1& node, size_t depth) {
        if (depth > 64) throw std::runtime_error("RPC nesting exceeds 64");
        consume(1);
        if (value == Py_None) node.kind = R2R_VALUE_NULL;
        else if (PyBool_Check(value)) {
            node.kind = R2R_VALUE_BOOL; node.scalar = value == Py_True;
        } else if (PyLong_Check(value)) {
            int overflow = 0;
            const auto integer = PyLong_AsLongLongAndOverflow(value, &overflow);
            if (PyErr_Occurred()) throw pybind11::error_already_set();
            if (!overflow) {
                node.kind = R2R_VALUE_INT;
                std::memcpy(&node.scalar, &integer, sizeof(integer));
            } else {
                node.kind = R2R_VALUE_UINT;
                node.scalar = PyLong_AsUnsignedLongLong(value);
                if (PyErr_Occurred()) throw pybind11::error_already_set();
            }
        } else if (PyFloat_Check(value)) {
            const double real = PyFloat_AS_DOUBLE(value);
            if (!std::isfinite(real)) throw std::runtime_error("RPC floats must be finite");
            node.kind = R2R_VALUE_FLOAT;
            std::memcpy(&node.scalar, &real, sizeof(real));
        } else if (PyUnicode_Check(value)) {
            node.kind = R2R_VALUE_STRING;
            node.data = text(value, node.size);
        } else if (stream_bytes_ && PyBytes_Check(value)) {
            node.kind = R2R_VALUE_BYTES;
            node.data = PyBytes_AS_STRING(value);
            node.size = static_cast<size_t>(PyBytes_GET_SIZE(value));
            consume(node.size);
            strings_.push_back(pybind11::reinterpret_borrow<pybind11::object>(value));
        } else if (PyDict_Check(value) || PyList_Check(value) || PyTuple_Check(value)) {
            const bool object = PyDict_Check(value);
            const size_t count = object ? PyDict_Size(value) : PySequence_Size(value);
            consume(count * sizeof(r2r_value_v1));
            auto children = std::make_unique<r2r_value_v1[]>(count);
            auto* nodes = children.get();
            containers_.push_back(std::move(children));
            node.kind = object ? R2R_VALUE_OBJECT : R2R_VALUE_ARRAY;
            node.data = nodes; node.size = count;
            if (object) {
                PyObject *key, *item; Py_ssize_t position = 0; size_t index = 0;
                while (PyDict_Next(value, &position, &key, &item)) {
                    if (!PyUnicode_Check(key)) throw pybind11::type_error("RPC object keys require legacy JSON coercion");
                    auto& child = nodes[index++];
                    child.name = text(key, child.name_size);
                    build(item, child, depth + 1);
                }
            } else for (size_t i = 0; i < count; ++i)
                build(PyList_Check(value) ? PyList_GET_ITEM(value, i) : PyTuple_GET_ITEM(value, i), nodes[i], depth + 1);
        } else throw std::runtime_error("RPC values must use JSON types");
    }
public:
    explicit PythonRpcValue(pybind11::handle value, bool stream_bytes = false)
        : stream_bytes_(stream_bytes) { build(value.ptr(), root_, 0); }
    const r2r_value_v1* get() const { return &root_; }
};

inline pybind11::object python_rpc_value(const r2r_value_v1& value) {
    namespace py = pybind11;
    switch (value.kind) {
    case R2R_VALUE_NULL: return py::none();
    case R2R_VALUE_BOOL: return py::bool_(value.scalar != 0);
    case R2R_VALUE_INT: {
        int64_t number; std::memcpy(&number, &value.scalar, 8); return py::int_(number);
    }
    case R2R_VALUE_UINT: return py::int_(value.scalar);
    case R2R_VALUE_FLOAT: {
        double number; std::memcpy(&number, &value.scalar, 8); return py::float_(number);
    }
    case R2R_VALUE_STRING: return py::str(static_cast<const char*>(value.data), value.size);
    case R2R_VALUE_ARRAY: {
        py::list items(value.size);
        auto* children = static_cast<const r2r_value_v1*>(value.data);
        for (size_t i = 0; i < value.size; ++i) items[i] = python_rpc_value(children[i]);
        return items;
    }
    case R2R_VALUE_OBJECT: {
        py::dict items;
        auto* children = static_cast<const r2r_value_v1*>(value.data);
        for (size_t i = 0; i < value.size; ++i)
            items[py::str(children[i].name, children[i].name_size)] = python_rpc_value(children[i]);
        return items;
    }
    default: throw std::runtime_error("Unsupported RPC value");
    }
}
inline pybind11::object decode_python_rpc(std::string_view bytes) {
    if (native_rpc_packed(bytes)) {
        auto reader = [&] {
            if (bytes.size() >= 8192) {
                pybind11::gil_scoped_release release;
                return native_rpc_detail::ValueReader(bytes);
            }
            return native_rpc_detail::ValueReader(bytes);
        }();
        return python_rpc_value(*reader.get());
    }
    if (bytes.size() > native_rpc_detail::max_bytes) throw std::runtime_error("RPC payload exceeds 4 MiB");
    return pybind11::module_::import("json").attr("loads")(pybind11::bytes(bytes.data(), bytes.size()));
}
} // namespace r2r::core
