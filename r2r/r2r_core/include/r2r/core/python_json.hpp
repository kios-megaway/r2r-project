#pragma once
#include <r2r/core/python_rpc_value.hpp>
#include <r2r/detail/json_size.hpp>
#include <openssl/sha.h>

namespace r2r::core {
inline std::string python_json_number(const r2r_value_v1& value) {
    if (value.kind == R2R_VALUE_UINT) return std::to_string(value.scalar);
    if (value.kind == R2R_VALUE_INT) {
        int64_t number; std::memcpy(&number, &value.scalar, 8); return std::to_string(number);
    }
    double number; std::memcpy(&number, &value.scalar, 8);
    return pybind11::repr(pybind11::float_(number)).cast<std::string>();
}
inline size_t python_json_size(const r2r_value_v1& value) {
    switch (value.kind) {
    case R2R_VALUE_NULL: return 4;
    case R2R_VALUE_BOOL: return value.scalar ? 4 : 5;
    case R2R_VALUE_STRING: {
        const auto text = std::string_view(static_cast<const char*>(value.data), value.size);
        if (text.size() >= 8192) {
            pybind11::gil_scoped_release release;
            return r2r::detail::json_string_size(text);
        }
        return r2r::detail::json_string_size(text);
    }
    case R2R_VALUE_ARRAY:
    case R2R_VALUE_OBJECT: {
        size_t size = 2 + (value.size ? value.size - 1 : 0);
        auto* children = static_cast<const r2r_value_v1*>(value.data);
        for (size_t i = 0; i < value.size; ++i) {
            if (value.kind == R2R_VALUE_OBJECT)
                size += r2r::detail::json_string_size(std::string_view(children[i].name, children[i].name_size)) + 1;
            size += python_json_size(children[i]);
        }
        return size;
    }
    default: return python_json_number(value).size();
    }
}
inline void append_python_json_string_bytes(std::string& out, const char* text, size_t size) {
    static constexpr char hex[] = "0123456789abcdef";
    out.push_back('"');
    size_t start = 0, pos = 0;
    while (pos < size) {
        while (size - pos >= 8) {
            uint64_t word; std::memcpy(&word, text + pos, 8);
            if (r2r::detail::has_zero_byte(word ^ UINT64_C(0x2222222222222222)) ||
                r2r::detail::has_zero_byte(word ^ UINT64_C(0x5c5c5c5c5c5c5c5c)) ||
                r2r::detail::has_zero_byte(word & UINT64_C(0xe0e0e0e0e0e0e0e0))) break;
            pos += 8;
        }
        if (pos == size) break;
        const auto c = static_cast<unsigned char>(text[pos++]);
        if (c >= 32 && c != '"' && c != '\\') continue;
        out.append(text + start, pos - 1 - start);
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += "\\u00"; out.push_back(hex[c >> 4]); out.push_back(hex[c & 15]);
        }
        start = pos;
    }
    out.append(text + start, size - start);
    out.push_back('"');
}
inline void append_python_json_string(std::string& out, const char* text, size_t size) {
    if (size >= 8192) {
        pybind11::gil_scoped_release release;
        append_python_json_string_bytes(out, text, size);
    } else append_python_json_string_bytes(out, text, size);
}
inline void append_python_json(std::string& out, const r2r_value_v1& value) {
    switch (value.kind) {
    case R2R_VALUE_NULL: out += "null"; break;
    case R2R_VALUE_BOOL: out += value.scalar ? "true" : "false"; break;
    case R2R_VALUE_STRING:
        append_python_json_string(out, static_cast<const char*>(value.data), value.size); break;
    case R2R_VALUE_ARRAY:
    case R2R_VALUE_OBJECT: {
        const bool object = value.kind == R2R_VALUE_OBJECT;
        out.push_back(object ? '{' : '[');
        auto* children = static_cast<const r2r_value_v1*>(value.data);
        for (size_t i = 0; i < value.size; ++i) {
            if (i) out.push_back(',');
            if (object) {
                append_python_json_string(out, children[i].name, children[i].name_size);
                out.push_back(':');
            }
            append_python_json(out, children[i]);
        }
        out.push_back(object ? '}' : ']'); break;
    }
    default: out += python_json_number(value);
    }
}
inline std::string python_json_fingerprint(const r2r_value_v1& value) {
    const auto size = python_json_size(value);
    if (size > native_rpc_detail::max_bytes) throw std::runtime_error("bridge message exceeds 4 MiB");
    std::string encoded; encoded.reserve(size); append_python_json(encoded, value);
    unsigned char digest[SHA256_DIGEST_LENGTH];
    if (encoded.size() >= 8192) {
        pybind11::gil_scoped_release release;
        SHA256(reinterpret_cast<const unsigned char*>(encoded.data()), encoded.size(), digest);
    } else SHA256(reinterpret_cast<const unsigned char*>(encoded.data()), encoded.size(), digest);
    std::string result; result.reserve(64);
    for (auto byte : digest) {
        result.push_back("0123456789abcdef"[byte >> 4]); result.push_back("0123456789abcdef"[byte & 15]);
    }
    return result;
}
} // namespace r2r::core
