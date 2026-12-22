#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <nlohmann/json.hpp>
#include <r2r/primitive_abi.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace r2r::detail {
inline constexpr size_t topic_value_limit = 64 * 1024 * 1024;

inline void validate_topic_utf8(const char *data, size_t size) {
  size_t pos = 0;
  while (pos < size) {
    while (size - pos >= 32) {
      uint64_t words[4];
      std::memcpy(words, data + pos, sizeof(words));
      if ((words[0] | words[1] | words[2] | words[3]) &
          UINT64_C(0x8080808080808080))
        break;
      pos += sizeof(words);
    }
    while (size - pos >= 8) {
      uint64_t word;
      std::memcpy(&word, data + pos, 8);
      if (word & UINT64_C(0x8080808080808080))
        break;
      pos += 8;
    }
    if (pos == size)
      break;
    const auto a = static_cast<uint8_t>(data[pos++]);
    if (a < 0x80)
      continue;
    const size_t following = a >= 0xc2 && a <= 0xdf   ? 1
                             : a >= 0xe0 && a <= 0xef ? 2
                             : a >= 0xf0 && a <= 0xf4 ? 3
                                                      : 0;
    if (!following || following > size - pos)
      throw std::runtime_error("invalid UTF-8 topic string");
    const auto b = static_cast<uint8_t>(data[pos]);
    if ((a == 0xe0 && b < 0xa0) || (a == 0xed && b >= 0xa0) ||
        (a == 0xf0 && b < 0x90) || (a == 0xf4 && b >= 0x90))
      throw std::runtime_error("invalid UTF-8 topic string");
    for (size_t i = 0; i < following; ++i)
      if ((static_cast<uint8_t>(data[pos++]) & 0xc0) != 0x80)
        throw std::runtime_error("invalid UTF-8 topic string");
  }
}

// Owns the container descriptors; strings borrow from the caller's Json.
// Neither side retains a descriptor or string after the synchronous ABI call.
class TopicValueView {
  using Json = nlohmann::json;
  std::vector<std::vector<r2r_value_v1>> children_;
  std::vector<std::unique_ptr<Json>> normalized_;
  std::array<r2r_value_v1, 16> inline_nodes_{};
  size_t used_nodes_ = 0;
  bool packed_bytes_ = false;
  r2r_value_v1 root_{};
  size_t budget_ = topic_value_limit;
  void consume(size_t size) {
    if (size > budget_)
      throw std::runtime_error("topic value exceeds 64 MiB");
    budget_ -= size;
  }
  void build(const Json &value, r2r_value_v1 &node, size_t depth) {
    if (depth > 64)
      throw std::runtime_error("topic value nesting too deep");
    consume(1);
    if (value.is_null())
      node.kind = R2R_VALUE_NULL;
    else if (value.is_boolean()) {
      node.kind = R2R_VALUE_BOOL;
      node.scalar = value.get<bool>();
    } else if (value.is_number_unsigned()) {
      node.kind = R2R_VALUE_UINT;
      node.scalar = value.get<uint64_t>();
    } else if (value.is_number_integer()) {
      node.kind = R2R_VALUE_INT;
      const auto n = value.get<int64_t>();
      std::memcpy(&node.scalar, &n, 8);
    } else if (value.is_number_float()) {
      const auto n = value.get<double>();
      if (!std::isfinite(n)) {
        node.kind = R2R_VALUE_NULL;
        return;
      }
      node.kind = R2R_VALUE_FLOAT;
      std::memcpy(&node.scalar, &n, 8);
    } else if (value.is_string()) {
      const auto &text = value.get_ref<const std::string &>();
      consume(text.size());
      validate_topic_utf8(text.data(), text.size());
      node.kind = R2R_VALUE_STRING;
      node.data = text.data();
      node.size = text.size();
#if NLOHMANN_JSON_VERSION_MAJOR > 3 || (NLOHMANN_JSON_VERSION_MAJOR == 3 && NLOHMANN_JSON_VERSION_MINOR >= 8)
    } else if (packed_bytes_ && value.is_binary()) {
      const auto &bytes = value.get_binary();
      consume(bytes.size());
      node.kind = R2R_VALUE_BYTES;
      node.data = bytes.data();
      node.size = bytes.size();
#endif
    } else if (value.is_array() || value.is_object()) {
      if (value.size() > budget_)
        throw std::runtime_error("topic container too large");
      node.kind = value.is_array() ? R2R_VALUE_ARRAY : R2R_VALUE_OBJECT;
      r2r_value_v1 *nodes;
      if (value.size() <= inline_nodes_.size() - used_nodes_) {
        nodes = inline_nodes_.data() + used_nodes_;
        used_nodes_ += value.size();
      } else {
        children_.emplace_back(value.size());
        nodes = children_.back().data();
      }
      node.data = nodes;
      node.size = value.size();
      size_t index = 0;
      for (const auto &item : value.items()) {
        auto &child = nodes[index++];
        if (value.is_object()) {
          const auto &key = item.key();
          consume(key.size());
          validate_topic_utf8(key.data(), key.size());
          child.name = key.data();
          child.name_size = key.size();
        }
        build(item.value(), child, depth + 1);
      }
#if NLOHMANN_JSON_VERSION_MAJOR > 3 || (NLOHMANN_JSON_VERSION_MAJOR == 3 && NLOHMANN_JSON_VERSION_MINOR >= 8)
    } else if (value.is_binary()) {
      // Match the pre-existing JSON ABI representation for binary_t.
      normalized_.push_back(std::make_unique<Json>(Json::parse(value.dump())));
      build(*normalized_.back(), node, depth);
#endif
    } else
      throw std::runtime_error("unsupported topic value");
  }

public:
  explicit TopicValueView(const Json &value, bool packed_bytes = false)
      : packed_bytes_(packed_bytes) { build(value, root_, 0); }
  TopicValueView(const TopicValueView &) = delete;
  TopicValueView &operator=(const TopicValueView &) = delete;
  const r2r_value_v1 *get() const { return &root_; }
};

class TopicValueReader {
  using Json = nlohmann::json;
  bool packed_bytes_ = false;
  size_t budget_ = topic_value_limit;
  void consume(size_t n) {
    if (n > budget_)
      throw std::runtime_error("topic value exceeds 64 MiB");
    budget_ -= n;
  }
  Json read(const r2r_value_v1 &node, size_t depth) {
    if (depth > 64)
      throw std::runtime_error("topic value nesting too deep");
    consume(1);
    switch (node.kind) {
    case R2R_VALUE_NULL:
      return nullptr;
    case R2R_VALUE_BOOL:
      if (node.scalar > 1)
        throw std::runtime_error("invalid topic boolean");
      return node.scalar == 1;
    case R2R_VALUE_UINT:
      return node.scalar;
    case R2R_VALUE_INT: {
      int64_t n;
      std::memcpy(&n, &node.scalar, 8);
      return n;
    }
    case R2R_VALUE_FLOAT: {
      double n;
      std::memcpy(&n, &node.scalar, 8);
      return std::isfinite(n) ? Json(n) : Json(nullptr);
    }
    case R2R_VALUE_STRING: {
      consume(node.size);
      if (!node.data && node.size)
        throw std::runtime_error("missing topic string");
      const auto *text = static_cast<const char *>(node.data);
      validate_topic_utf8(text, node.size);
      return node.size ? Json(std::string(text, node.size)) : Json("");
    }
    case R2R_VALUE_BYTES: {
      consume(node.size);
      if (node.size && !node.data) throw std::runtime_error("missing Stream bytes");
      const auto *bytes = static_cast<const uint8_t *>(node.data);
#if NLOHMANN_JSON_VERSION_MAJOR > 3 || (NLOHMANN_JSON_VERSION_MAJOR == 3 && NLOHMANN_JSON_VERSION_MINOR >= 8)
      if (packed_bytes_) {
        std::vector<uint8_t> copy;
        if (node.size) copy.assign(bytes, bytes + node.size);
        return Json::binary(std::move(copy));
      }
#endif
      if (node.size > budget_ / sizeof(Json))
        throw std::runtime_error("Stream byte array exceeds 64 MiB working storage");
      consume(node.size * sizeof(Json));
      auto result = Json::array();
      auto &items = result.get_ref<Json::array_t &>();
      items.reserve(node.size);
      for (size_t i = 0; i < node.size; ++i) items.emplace_back(bytes[i]);
      return result;
    }
    case R2R_VALUE_ARRAY:
    case R2R_VALUE_OBJECT: {
      if (node.size > budget_ || (node.size && !node.data))
        throw std::runtime_error("invalid topic container");
      const auto *children = static_cast<const r2r_value_v1 *>(node.data);
      auto result =
          node.kind == R2R_VALUE_ARRAY ? Json::array() : Json::object();
      for (size_t i = 0; i < node.size; ++i) {
        const auto &child = children[i];
        if (node.kind == R2R_VALUE_ARRAY)
          result.push_back(read(child, depth + 1));
        else {
          consume(child.name_size);
          if (!child.name && child.name_size)
            throw std::runtime_error("missing topic member name");
          validate_topic_utf8(child.name, child.name_size);
          auto key = child.name_size ? std::string(child.name, child.name_size)
                                     : std::string();
          auto item = read(child, depth + 1);
          if (!result.emplace(std::move(key), std::move(item)).second)
            throw std::runtime_error("duplicate topic member");
        }
      }
      return result;
    }
    default:
      throw std::runtime_error("invalid topic value kind");
    }
  }

public:
  explicit TopicValueReader(bool packed_bytes = false) : packed_bytes_(packed_bytes) {}
  Json decode(const r2r_value_v1 *value) {
    if (!value)
      throw std::runtime_error("missing topic value");
    return read(*value, 0);
  }
};
// New hosts accept arguments and payload as one borrowed object when the
// textual argument pointer is null. Older hosts keep the textual arguments.
struct ValueCallInput {
  nlohmann::json args;
  const r2r_value_v1 *payload = nullptr;
};
inline ValueCallInput decode_value_call(const char *text, const r2r_value_v1 *input) {
  if (text)
    return {nlohmann::json::parse(text), input};
  if (!input || input->kind != R2R_VALUE_OBJECT || input->size != 2 || !input->data)
    throw std::runtime_error("invalid value call envelope");
  const auto *fields = static_cast<const r2r_value_v1 *>(input->data);
  if (!fields[0].name || fields[0].name_size != 4 || std::memcmp(fields[0].name,"args",4) ||
      !fields[1].name || fields[1].name_size != 5 || std::memcmp(fields[1].name,"value",5))
    throw std::runtime_error("invalid value call fields");
  return {TopicValueReader{}.decode(fields), fields[1].kind == R2R_VALUE_NULL ? nullptr : fields + 1};
}
// Borrowed arguments for the two common Topic operations. Other envelopes
// retain the generic reader, including its duplicate-field validation.
struct TopicCallView {
  std::string_view topic;
  std::string_view type;
  int timeout_ms = 0;
  const r2r_value_v1* payload = nullptr;
};
inline bool topic_call_view(const r2r_value_v1* input, bool publish, TopicCallView& out) {
  if (!input || input->kind != R2R_VALUE_OBJECT || input->size != 2 || !input->data)
    return false;
  const auto* envelope = static_cast<const r2r_value_v1*>(input->data);
  auto named = [](const r2r_value_v1& value, std::string_view key) {
    return value.name && value.name_size == key.size() &&
           std::memcmp(value.name, key.data(), key.size()) == 0;
  };
  if (!named(envelope[0], "args") || !named(envelope[1], "value") ||
      envelope[0].kind != R2R_VALUE_OBJECT || envelope[0].size != 2 || !envelope[0].data)
    return false;
  const auto* args = static_cast<const r2r_value_v1*>(envelope[0].data);
  const r2r_value_v1* topic = nullptr;
  const r2r_value_v1* other = nullptr;
  for (size_t i = 0; i < 2; ++i) {
    if (named(args[i], "topic") && !topic) topic = args + i;
    else if (named(args[i], publish ? "type" : "timeout_ms") && !other) other = args + i;
    else return false;
  }
  if (!topic || !other) return false;
  size_t budget = topic_value_limit - 3 - topic->name_size - other->name_size;
  auto text = [&budget](const r2r_value_v1& value) {
    if (value.kind != R2R_VALUE_STRING || (value.size && !value.data) || value.size > budget)
      throw std::runtime_error("invalid topic argument string");
    const auto* bytes = value.size ? static_cast<const char*>(value.data) : "";
    validate_topic_utf8(bytes, value.size);
    budget -= value.size;
    return std::string_view(bytes, value.size);
  };
  out.topic = text(*topic);
  if (publish) out.type = text(*other);
  else {
    int64_t timeout = 0;
    if (other->kind == R2R_VALUE_INT) std::memcpy(&timeout, &other->scalar, sizeof(timeout));
    else if (other->kind == R2R_VALUE_UINT && other->scalar <= 3600000) timeout = other->scalar;
    else throw std::runtime_error("timeout_ms must be an integer in -1..3600000");
    if (timeout < -1 || timeout > 3600000)
      throw std::runtime_error("timeout_ms must be -1..3600000");
    out.timeout_ms = static_cast<int>(timeout);
  }
  out.payload = envelope[1].kind == R2R_VALUE_NULL ? nullptr : envelope + 1;
  return true;
}
inline nlohmann::json decode_topic_value(const r2r_value_v1 *value, bool packed_bytes = false) {
  return TopicValueReader(packed_bytes).decode(value);
}
} // namespace r2r::detail
