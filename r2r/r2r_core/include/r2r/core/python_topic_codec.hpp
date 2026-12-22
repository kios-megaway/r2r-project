#pragma once
#include "r2r/core/msg_types.hpp"
#include "r2r/core/native_message_codec.hpp"
#include "r2r/core/python_rpc_value.hpp"
#include "r2r/core/topic_buffer_pool.hpp"

namespace r2r::core {
using PythonTopicFrame = TopicFrame;
// Constructed only when both registries describe the same flat scalar schema.
class PythonTopicCodec {
    std::string type_;
public:
    PythonTopicCodec(const std::string& type, const std::string& hash) : type_(type) {
        auto& registry = MsgTypeRegistry::global();
        const auto def = registry.get(type);
        if (!def || registry.type_hash(type) != hash)
            throw std::runtime_error("Python/native topic schema differs");
        for (const auto& field : def->fields)
            if (!field.type.is_primitive() || field.type.array != MsgFieldType::Array::None ||
                field.type.base == "wstring")
                throw std::runtime_error("Topic schema requires Python codec");
    }
    PythonTopicFrame prepare(pybind11::handle value) const {
        PythonRpcValue view(value);
        if (view.get()->kind != R2R_VALUE_OBJECT)
            throw pybind11::type_error("Topic message requires an object");
        const auto* fields = static_cast<const r2r_value_v1*>(view.get()->data);
        size_t text_bytes = 0;
        for (size_t i = 0; i < view.get()->size; ++i)
            if (fields[i].kind == R2R_VALUE_STRING) text_bytes += fields[i].size;
        std::shared_ptr<TopicBufferPool> pool;
        std::vector<uint8_t> bytes;
        if (text_bytes >= 8192) {
            pybind11::gil_scoped_release release;
            if (text_bytes >= 128 * 1024 && TopicBufferPool::eligible(text_bytes)) {
                pool=TopicBufferPool::shared();
                bytes=pool->take();
            }
            encode_native_topic_value(type_,view.get(),bytes);
        } else encode_native_topic_value(type_,view.get(),bytes);
        return {std::move(bytes),std::move(pool)};
    }
    pybind11::bytes encode(pybind11::handle value) const {
        const auto frame = prepare(value);
        return pybind11::bytes(reinterpret_cast<const char*>(frame.bytes.data()), frame.bytes.size());
    }
    pybind11::object decode(pybind11::buffer payload) const {
        namespace py = pybind11;
        const auto buffer = payload.request();
        if (buffer.ndim != 1 || buffer.itemsize != 1 || buffer.strides[0] != 1)
            throw py::value_error("Topic frame requires contiguous bytes");
        const std::string_view bytes(static_cast<const char*>(buffer.ptr), buffer.size);
        if (bytes.size() < 42 || bytes.substr(0, 4) != "R2RM" || bytes[4] != 1 || bytes[5] != 1)
            return py::none();
        py::object result;
        // python_rpc_value constructs strings with CPython's strict UTF-8 decoder.
        const auto receive = [](void* context, const r2r_value_v1* value) {
            py::gil_scoped_acquire acquire;
            *static_cast<py::object*>(context) = python_rpc_value(*value);
            return 0;
        };
        if (bytes.size() >= 8192) {
            py::gil_scoped_release release;
            receive_native_topic_value(type_, bytes, {}, receive, &result, NativeTopicStringCheck::Receiver);
        } else {
            receive_native_topic_value(type_, bytes, {}, receive, &result, NativeTopicStringCheck::Receiver);
        }
        return result;
    }
};
} // namespace r2r::core
