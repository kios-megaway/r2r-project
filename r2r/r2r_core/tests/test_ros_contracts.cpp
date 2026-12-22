#include <catch.hpp>
#include <r2r/ros.hpp>

TEST_CASE("ROS confirmed submit results avoid another host call", "[ros][sdk]") {
    r2r_host_v1 host{};
    host.abi_version = R2R_PRIMITIVE_ABI_VERSION;
    host.struct_size = sizeof(host);
    host.call = [](void*, const char*, const char*, const uint8_t*, size_t, r2r_buffer_v1*) -> int {
        throw std::runtime_error("unexpected host call");
    };
    host.release = [](r2r_buffer_v1) {};
    r2r::Context context(&host, r2r::Json::object());
    r2r::RosBridgeClient client(context);
    const r2r::Json initial = {{"state", "SUCCEEDED"}, {"result", {{"sum", 42}}}};
    r2r::RosRequest request(client, std::string(32, 'a'), initial);
    CHECK(request.result().at("sum") == 42);
    auto copy = request.wait();
    copy["result"]["sum"] = 0;
    CHECK(request.result().at("sum") == 42);
    r2r::RosRequest uncertain(client, std::string(32, 'b'), {{"state", "UNKNOWN"}});
    CHECK_THROWS(uncertain.wait());
    CHECK_THROWS_AS(client.call_service("add", {}, "", "", 11), std::invalid_argument);
}

TEST_CASE("ROS acquisition time matching checks clock epochs and uncertainty", "[ros][sdk]") {
    r2r::RosTimeAligner aligner({"camera", "lidar"}, 10, 2);
    aligner.add("camera", {100, "robot", 1, 1}, {{"v", 1}});
    aligner.add("lidar", {106, "robot", 1, 1}, {{"v", 2}});
    auto result = aligner.match("camera");
    REQUIRE(result);
    CHECK(result->at("lidar").at("delta_ns") == 6);
    aligner.add("camera", {200, "robot", 1, 5}, {});
    aligner.add("lidar", {207, "robot", 1, 1}, {});
    CHECK(aligner.match("camera")->at("lidar").is_null());
    CHECK_THROWS(aligner.add("camera", {1, "robot", 2, 0}, {}));
    aligner.reset();
    CHECK_NOTHROW(aligner.add("camera", {1, "robot", 2, 0}, {}));
}

TEST_CASE("ROS point transforms preserve acquisition stamp and validate frames", "[ros][sdk]") {
    const r2r::Json point = {{"header", {{"frame_id", "base"}, {"stamp", {{"sec", 1}, {"nanosec", 0}}}}},
                            {"point", {{"x", 1}, {"y", 0}, {"z", 0}}}, {"clock_id", "robot"}, {"clock_epoch", 1}};
    r2r::Json transform = {{"header", {{"frame_id", "map"}}}, {"child_frame_id", "base"},
        {"requested_stamp_ns", 1000000000}, {"clock_id", "robot"}, {"clock_epoch", 1},
        {"transform", {{"translation", {{"x", 2}, {"y", 0}, {"z", 0}}}, {"rotation", {{"x", 0}, {"y", 0}, {"z", 0}, {"w", 1}}}}}};
    auto result = r2r::ros_transform_stamped_point(point, transform);
    CHECK(result.at("point").at("x") == 3);
    CHECK(result.at("header").at("stamp") == point.at("header").at("stamp"));
    transform["clock_epoch"] = 2;
    CHECK_THROWS(r2r::ros_transform_stamped_point(point, transform));
    transform["clock_epoch"] = 1;
    transform["transform"]["rotation"]["w"] = 0;
    CHECK_THROWS(r2r::ros_transform_stamped_point(point, transform));
}
