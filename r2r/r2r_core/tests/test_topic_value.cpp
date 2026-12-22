#include "catch.hpp"
#include <cstdlib>
#include <limits>
#include <r2r/primitive.hpp>

namespace {
using Json = r2r::Json;
struct Host {
  r2r_host_v1 api{1,       sizeof(r2r_host_v1),      this,      call,
                  release, R2R_HOST_CAP_TOPIC_VALUE, value_call};
  Json message;
  bool borrowed = false;
  bool read_envelope = false;
  int mode = 1;
  static int releases;
  static void release(r2r_buffer_v1 value) {
    ++releases;
    std::free(const_cast<uint8_t *>(value.data));
  }
  static void text(const std::string &s, r2r_buffer_v1 *out) {
    auto *ptr = static_cast<uint8_t *>(std::malloc(s.size()));
    if (s.size())
      std::memcpy(ptr, s.data(), s.size());
    *out = {ptr, s.size()};
  }
  static int call(void *self, const char *op, const char *, const uint8_t *data,
                  size_t size, r2r_buffer_v1 *out) {
    auto &h = *static_cast<Host *>(self);
    h.borrowed = false;
    if (std::string(op) == "topic_publish") {
      h.message = Json::parse(data, data + size);
      return 1;
    }
    if (h.mode == 0)
      return 0;
    text(h.mode < 0 ? "error" : h.message.dump(), out);
    return h.mode < 0 ? -1 : 1;
  }
  static int value_call(void *self, const char *op, const char *args,
                        const r2r_value_v1 *input,
                        r2r_value_receiver_v1 receiver, void *context,
                        r2r_buffer_v1 *error) {
    auto &h = *static_cast<Host *>(self);
    h.borrowed = true;
    const bool publish = std::string_view(op) == "topic_publish";
    const auto decoded = r2r::detail::decode_value_call(args, input);
    h.read_envelope = args == nullptr;
    if (!args) {
      r2r::detail::TopicCallView view;
      const bool parsed = r2r::detail::topic_call_view(input, publish, view);
      REQUIRE(parsed);
      CHECK(view.topic == decoded.args.at("topic").get<std::string>());
      if (publish) CHECK(view.type == decoded.args.at("type").get<std::string>());
      else CHECK(view.timeout_ms == decoded.args.at("timeout_ms").get<int>());
      CHECK(view.payload == decoded.payload);
    }
    if (publish) {
      h.message = r2r::detail::decode_topic_value(decoded.payload);
      return h.mode;
    }
    if (h.mode == 0)
      return 0;
    if (h.mode < 0) {
      text("error", error);
      return -1;
    }
    if (h.mode == 2) {
      r2r_value_v1 invalid{};
      invalid.kind = 999;
      return receiver(context, &invalid);
    }
    r2r::detail::TopicValueView view(h.message);
    return receiver(context, view.get());
  }
};
int Host::releases = 0;
} // namespace

TEST_CASE(
    "Borrowed topic ABI roundtrips JSON types without borrowing output strings",
    "[sdk][topic]") {
  const Json value = {
      {"null", nullptr},
      {"bool", true},
      {"signed", std::numeric_limits<int64_t>::min()},
      {"unsigned", std::numeric_limits<uint64_t>::max()},
      {"float", -1.25},
      {"text", std::string("a\0b", 3) + "中文😀"},
      {"array", Json::array({false, 0, 1.5, "x", Json::object()})}};
  r2r::detail::TopicValueView view(value);
  CHECK(r2r::detail::decode_topic_value(view.get()) == value);
  for (const auto size :
       {size_t(0), size_t(31), size_t(256), size_t(65536), size_t(1048576)}) {
    Json text = std::string(size, 'x');
    r2r::detail::TopicValueView borrowed(text);
    CHECK(borrowed.get()->data == text.get_ref<const std::string &>().data());
    auto result = r2r::detail::decode_topic_value(borrowed.get());
    if (size)
      text.get_ref<std::string &>()[0] = 'y';
    CHECK(result == std::string(size, 'x'));
  }
  Json array = Json::array();
  for (int i = 0; i < 70000; ++i)
    array.push_back(i - 35000);
  r2r::detail::TopicValueView items(array);
  CHECK(r2r::detail::decode_topic_value(items.get()) == array);
  Json nested = Json::object();
  for (int i = 0; i < 50; ++i)
    nested[std::to_string(i)] = {{"text", std::string(256, 'x')},
                                 {"values", Json::array({1, 2, 3})}};
  r2r::detail::TopicValueView nested_view(nested);
  CHECK(r2r::detail::decode_topic_value(nested_view.get()) == nested);
#if NLOHMANN_JSON_VERSION_MAJOR > 3 || (NLOHMANN_JSON_VERSION_MAJOR == 3 && NLOHMANN_JSON_VERSION_MINOR >= 8)
  Json binary = Json::binary({1, 2, 3});
  r2r::detail::TopicValueView bytes(binary);
  CHECK(r2r::detail::decode_topic_value(bytes.get()) ==
        Json::parse(binary.dump()));
  r2r::detail::TopicValueView packed_bytes(binary, true);
  CHECK(packed_bytes.get()->kind == R2R_VALUE_BYTES);
  CHECK(r2r::detail::decode_topic_value(packed_bytes.get(), true) == binary);
  CHECK(r2r::detail::decode_topic_value(packed_bytes.get()) == Json::array({1, 2, 3}));
  Json octets = Json::array();
  for (size_t i = 0; i < 256; ++i) octets.push_back(i % 256);
  r2r::detail::TopicValueView packed_array(octets, true);
  CHECK(packed_array.get()->kind == R2R_VALUE_ARRAY);
  CHECK(r2r::detail::decode_topic_value(packed_array.get(), true) == octets);
  for (const auto& value : {Json::array({-1, 0, 256}), Json::array({false, 1.5}), Json::array()}) {
    r2r::detail::TopicValueView values(value, true);
    CHECK(r2r::detail::decode_topic_value(values.get(), true) == value);
  }
  Json empty_binary = Json::binary({});
  r2r::detail::TopicValueView packed_empty(empty_binary, true);
  CHECK(r2r::detail::decode_topic_value(packed_empty.get(), true) == empty_binary);
  CHECK(r2r::detail::decode_topic_value(packed_empty.get()) == Json::array());
  Json nested_binary = {{"pixels", binary}};
  r2r::detail::TopicValueView packed_nested(nested_binary, true);
  CHECK(r2r::detail::decode_topic_value(packed_nested.get(), true) == nested_binary);
#endif
  Json infinity = std::numeric_limits<double>::infinity();
  r2r::detail::TopicValueView nonfinite(infinity);
  CHECK(r2r::detail::decode_topic_value(nonfinite.get()).is_null());
}

TEST_CASE("Borrowed topic ABI validates malformed descriptors UTF8 and depth",
          "[sdk][topic]") {
  CHECK_THROWS(r2r::detail::decode_topic_value(nullptr));
  for (const uint32_t kind :
       {R2R_VALUE_STRING, R2R_VALUE_ARRAY, R2R_VALUE_OBJECT, R2R_VALUE_BYTES}) {
    r2r_value_v1 bad{};
    bad.kind = kind;
    bad.size = 1;
    CHECK_THROWS(r2r::detail::decode_topic_value(&bad));
    bad.size = r2r::detail::topic_value_limit + 1;
    CHECK_THROWS(r2r::detail::decode_topic_value(&bad));
  }
  r2r_value_v1 bad{};
  bad.kind = 999;
  CHECK_THROWS(r2r::detail::decode_topic_value(&bad));
  bad.kind = R2R_VALUE_BOOL;
  bad.scalar = 2;
  CHECK_THROWS(r2r::detail::decode_topic_value(&bad));
  r2r_value_v1 children[2]{};
  for (auto &child : children) {
    child.name = "a";
    child.name_size = 1;
  }
  bad = {R2R_VALUE_OBJECT, nullptr, 0, children, 2, 0};
  CHECK_THROWS(r2r::detail::decode_topic_value(&bad));
  children[0].name = nullptr;
  CHECK_THROWS(r2r::detail::decode_topic_value(&bad));
  Json deep = nullptr;
  for (int i = 0; i < 66; ++i)
    deep = Json::array({deep});
  CHECK_THROWS(r2r::detail::TopicValueView(deep));
  r2r_value_v1 cyclic{R2R_VALUE_ARRAY, nullptr, 0, nullptr, 1, 0};
  cyclic.data = &cyclic;
  CHECK_THROWS(r2r::detail::decode_topic_value(&cyclic));
  for (const std::string invalid :
       {std::string("\xc0\x80", 2), std::string("\xed\xa0\x80", 3),
        std::string("\xf4\x90\x80\x80", 4), std::string("\xc2", 1),
        std::string("\xe2x\x80", 3)}) {
    Json text = invalid;
    CHECK_THROWS(r2r::detail::TopicValueView(text));
    bad = {R2R_VALUE_STRING, nullptr, 0, invalid.data(), invalid.size(), 0};
    CHECK_THROWS(r2r::detail::decode_topic_value(&bad));
  }
}

TEST_CASE(
    "Default C++ Topic negotiates old and new hosts and releases error buffers",
    "[sdk][topic]") {
  Host host;
  const Json value = {{"data", std::string(1048576, 'x')}};
  {
    r2r::Context ctx(&host.api, Json::object());
    ctx.publish("test", value, "std_msgs/msg/String");
    CHECK(host.borrowed);
    CHECK(host.message == value);
    CHECK(ctx.receive("test") == value);
    CHECK(host.borrowed);
    const auto before = Host::releases;
    host.mode = 0;
    CHECK_FALSE(ctx.receive("test"));
    CHECK_THROWS(ctx.publish("test", value));
    host.mode = -1;
    CHECK_THROWS_WITH(ctx.receive("test"), "error");
    host.mode = 2;
    CHECK_THROWS(ctx.receive("test"));
    CHECK(Host::releases == before + 4);
  }
  host.mode = 1;
  {
    host.api.capabilities |= R2R_HOST_CAP_VALUE_ARGS;
    r2r::Context ctx(&host.api, Json::object());
    ctx.publish("test/水", value, "std_msgs/msg/String");
    CHECK(host.read_envelope);
    CHECK(ctx.receive("test/水", -1) == value);
    CHECK(host.read_envelope);
    CHECK_THROWS(ctx.receive("test/水", -2));
    CHECK_THROWS(ctx.receive("test/水", 3600001));
    CHECK_THROWS(ctx.publish(std::string("x\xc0\x80"), value));
  }
  for (const auto size :
       {size_t(R2R_HOST_V1_BASE_SIZE), offsetof(r2r_host_v1, call_value),
        sizeof(r2r_host_v1)}) {
    host.api.struct_size = size;
    host.api.capabilities =
        size == sizeof(r2r_host_v1) ? 0 : R2R_HOST_CAP_TOPIC_VALUE;
    r2r::Context ctx(&host.api, Json::object());
    ctx.publish("test", value, "std_msgs/msg/String");
    CHECK_FALSE(host.borrowed);
    CHECK(ctx.receive("test") == value);
    CHECK_FALSE(host.borrowed);
  }
  host.api.capabilities = R2R_HOST_CAP_TOPIC_VALUE;
  host.api.call_value = nullptr;
  {
    r2r::Context ctx(&host.api, Json::object());
    ctx.publish("test", value);
    CHECK_FALSE(host.borrowed);
  }
  host.api.struct_size = R2R_HOST_V1_BASE_SIZE - 1;
  CHECK_THROWS(r2r::Context(&host.api, Json::object()));
}

TEST_CASE("Topic UTF8 validation agrees with JSON across ASCII block boundaries", "[sdk][topic]") {
  const std::vector<std::string> valid = {"", std::string("\0", 1), "中文", "😀", "é", "\x7f"};
  const std::vector<std::string> invalid = {
      std::string("\x80", 1), std::string("\xc0\x80", 2),
      std::string("\xed\xa0\x80", 3), std::string("\xf4\x90\x80\x80", 4),
      std::string("\xc2", 1), std::string("\xe2x\x80", 3)};
  for (size_t prefix = 0; prefix < 97; ++prefix) {
    for (const auto& text : valid) {
      const auto value = std::string(prefix, 'x') + text + std::string(65, 'y');
      CHECK_NOTHROW(r2r::detail::validate_topic_utf8(value.data(), value.size()));
    }
    for (const auto& text : invalid) {
      for (const auto& suffix : {std::string(), std::string(65, 'y')}) {
        const auto value = std::string(prefix, 'x') + text + suffix;
        CHECK_THROWS(r2r::detail::validate_topic_utf8(value.data(), value.size()));
      }
    }
  }
  uint32_t state = 0x137a6b21;
  for (size_t sample = 0; sample < 1000; ++sample) {
    std::string value(sample % 129, 'x');
    for (auto& byte : value) {
      state = state * 1664525u + 1013904223u;
      if ((state & 7) == 0) byte = static_cast<char>(state >> 24);
    }
    bool reference = true, actual = true;
    try { (void)Json(value).dump(); } catch (const Json::type_error&) { reference = false; }
    try { r2r::detail::validate_topic_utf8(value.data(), value.size()); }
    catch (const std::runtime_error&) { actual = false; }
    CHECK(actual == reference);
  }
}
