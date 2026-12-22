#pragma once
#include <nlohmann/json.hpp>
struct r2r_value_v1;
#include <functional>
#include <string>
#include <string_view>
#include <vector>
namespace r2r::core {
// The same R2RM type envelope consumed by Python workers. C++ writes JSON
// encoding and accepts both JSON and ordinary ROS2 CDR encoding on input.
std::vector<uint8_t> encode_native_message(const std::string& type,const nlohmann::json& value);
nlohmann::json decode_native_message(const std::string& type,const std::vector<char>& bytes);
nlohmann::json decode_native_message(const std::string& type,std::string_view bytes);
// Topic publication uses CDR so the ROS bridge can forward the payload directly.
std::vector<uint8_t> encode_native_topic_message(const std::string& type, const nlohmann::json& value);
std::vector<uint8_t> encode_native_topic_value(const std::string& type, const r2r_value_v1* value);
// Reuses caller-owned capacity; no borrowed pointer survives this call.
void encode_native_topic_value(const std::string& type, const r2r_value_v1* value,
                               std::vector<uint8_t>& storage);
using NativeBlobFetch = std::function<bool(const std::string&, std::string&)>;
nlohmann::json decode_native_topic_message(const std::string& type, const std::vector<char>& bytes,
                                          const NativeBlobFetch& fetch);
// The caller retains ownership until decoding (including blob resolution) returns.
nlohmann::json decode_native_topic_message(const std::string& type, std::string_view bytes,
                                          const NativeBlobFetch& fetch);
// Borrowed descriptors remain valid only during the synchronous receiver callback.
// Receiver is reserved for built-in receivers that validate every string while
// constructing owned values (e.g. CPython's strict UTF-8 decoder).
enum class NativeTopicStringCheck { Decoder, Receiver };
void receive_native_topic_value(const std::string& type, std::string_view bytes,
                                const NativeBlobFetch& fetch, int (*receiver)(void*,const r2r_value_v1*), void* context);
void receive_native_topic_value(const std::string& type, std::string_view bytes,
                                const NativeBlobFetch& fetch, int (*receiver)(void*,const r2r_value_v1*), void* context,
                                NativeTopicStringCheck string_check);
}
