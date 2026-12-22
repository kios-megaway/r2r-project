// Port Type Registration Table: .msg Parsing, RIHS01 Hash (cf. official rosidl reference value), aliases and compatibility
#include <catch.hpp>

#include <fstream>
#include <nlohmann/json.hpp>

#include "r2r/core/msg_types.hpp"

using namespace r2r::core;

namespace {
MsgTypeRegistry& builtin() {
    static MsgTypeRegistry* reg = [] {
        auto* r = new MsgTypeRegistry();
        r->add_root(R2R_TEST_MSGS_DIR);
        return r;
    }();
    return *reg;
}
}  // namespace

TEST_CASE("内置类型全部加载且引用可解析", "[msg_types]") {
    auto& reg = builtin();
    CHECK(reg.load_errors().empty());
    CHECK(reg.check_resolved().empty());
    CHECK(reg.contains("sensor_msgs/msg/Image"));
    CHECK(reg.contains("r2r_msgs/msg/Tensor"));
    CHECK(reg.names().size() >= 143);
}

TEST_CASE("RIHS01 与官方 rosidl 参考哈希逐个一致", "[msg_types]") {
    std::ifstream ifs(std::string(R2R_TEST_DATA_DIR) + "/rihs01_reference.json");
    REQUIRE(ifs);
    auto ref = nlohmann::json::parse(ifs)["hashes"];
    REQUIRE(ref.size() >= 131);
    size_t checked = 0;
    for (auto& [name, h] : ref.items()) {
        INFO(name);
        CHECK(builtin().type_hash(name) == h.get<std::string>());
        ++checked;
    }
    CHECK(checked == ref.size());
}

TEST_CASE("规范化：短名、别名、@humble", "[msg_types]") {
    CHECK(normalize_type_name("sensor_msgs/Image").full == "sensor_msgs/msg/Image");
    auto a = normalize_type_name("Image");
    CHECK(a.full == "sensor_msgs/msg/Image");
    CHECK(a.via_alias);
    CHECK(normalize_type_name("bytes").full == "r2r_msgs/msg/Bytes");
    CHECK(normalize_type_name("JSON").full == "r2r_msgs/msg/Json");
    auto h = normalize_type_name("geometry_msgs/msg/Twist@humble");
    CHECK(h.full == "geometry_msgs/msg/Twist");
    CHECK(h.humble);
    CHECK(port_types_compatible("Image", "sensor_msgs/msg/Image"));
    CHECK_FALSE(port_types_compatible("sensor_msgs/msg/Image", "sensor_msgs/msg/CompressedImage"));
}

TEST_CASE("自定义类型：结构变化改变哈希，同名冲突拒绝", "[msg_types]") {
    MsgTypeRegistry reg;
    reg.add_root(R2R_TEST_MSGS_DIR);
    reg.add_text("my_pkg", "Foo", "std_msgs/Header header\nfloat64 x  # @r2r.unit m\n");
    std::string h1 = reg.type_hash("my_pkg/msg/Foo");
    CHECK(h1.rfind("RIHS01_", 0) == 0);
    CHECK(h1.size() == 7 + 64);
    // Reloading, etc. with structure; different notes do not affect
    reg.add_text("my_pkg", "Foo", "std_msgs/Header header\nfloat64 x\n", "other");
    CHECK(reg.type_hash("my_pkg/msg/Foo") == h1);
    // Different structures, conflicts.
    CHECK_THROWS(reg.add_text("my_pkg", "Foo", "float32 x\n", "bad"));

    MsgTypeRegistry reg2;
    reg2.add_root(R2R_TEST_MSGS_DIR);
    reg2.add_text("my_pkg", "Foo", "std_msgs/Header header\nfloat32 x\n");
    CHECK(reg2.type_hash("my_pkg/msg/Foo") != h1);
}

TEST_CASE("语法错误给出位置", "[msg_types]") {
    CHECK_THROWS_WITH(parse_msg_text("p", "Bad", "float64\n"), Catch::Contains("p/Bad:1"));
    CHECK_THROWS(parse_msg_text("p", "Bad", "float64 X\n"));          // Field name to lowercase
    CHECK_THROWS(parse_msg_text("p", "Bad", "int32 a\nint32 a\n"));   // Repeat
    CHECK_THROWS(parse_msg_text("p", "Bad", "int32[0] a\n"));         // Fixed length 0
    CHECK_THROWS(parse_msg_text("p", "Bad", "int32<=3 a\n"));         // ♪ Only string can take the boundary ♪
    CHECK_THROWS(parse_msg_text("p", "bad", "int32 a\n"));            // The name of the message needs a big crest.
    auto d = parse_msg_text("p", "Ok", "uint8 A=1\nstring<=8[<=4] names\nfloat64[3] v [1,2,3]\n");
    REQUIRE(d.fields.size() == 2);
    CHECK(d.fields[0].type.to_string() == "string<=8[<=4]");
    CHECK(d.constants.size() == 1);
}

TEST_CASE("未解析引用被报告", "[msg_types]") {
    MsgTypeRegistry reg;
    reg.add_root(R2R_TEST_MSGS_DIR);
    reg.add_text("my_pkg", "Bar", "my_pkg/Missing m\n");
    auto errs = reg.check_resolved();
    REQUIRE(errs.size() == 1);
    CHECK(errs[0].find("my_pkg/msg/Missing") != std::string::npos);
    CHECK_THROWS(reg.type_hash("my_pkg/msg/Bar"));
}

TEST_CASE("ROS service and action interface fingerprints", "[msg_types][ros]") {
    CHECK(ros_interface_hash("example_interfaces/srv/AddTwoInts") == "R2RI01_cc68153d28169602292a842d739f6dfc7d889cd3a12ab70a9c265d59d612cf4b");
    CHECK(ros_interface_hash("example_interfaces/action/Fibonacci") == "R2RI01_44c695faf1298c9010acfae922293fffc63ef99b0e896c57e53d44069351686f");
    CHECK_THROWS(ros_interface_hash("../srv/AddTwoInts"));
    CHECK_THROWS(ros_interface_hash("example_interfaces/msg/AddTwoInts"));
}
