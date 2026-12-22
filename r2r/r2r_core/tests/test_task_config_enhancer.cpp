/**
 * @file test_task_config_enhancer.cpp
 * @brief task configuration enabler module test (Catch2 version )
 */

#include "catch.hpp"
#include "r2r/collab/task_config_enhancer.hpp"
#include <nlohmann/json.hpp>

using namespace r2r::collab;
using json = nlohmann::json;

TEST_CASE("TaskConfigEnhancer: Parse Connections", "[task_config_enhancer]") {
    json test_plan = json{
        {"id", "test_pipeline"},
        {"steps", json::array({
            {
                {"step_id", "source"},
                {"action", "R2R.Vision.ImageSource"},
                {"outputs", {{"image", "img"}}}
            },
            {
                {"step_id", "detect"},
                {"action", "R2R.Vision.Detect"},
                {"inputs", {{"image", "source.img"}}},
                {"outputs", {{"detections", "dets"}}}
            },
            {
                {"step_id", "track"},
                {"action", "R2R.Vision.Track"},
                {"inputs", {{"detections", "detect.dets"}}},
                {"outputs", {{"tracks", "trks"}}}
            }
        })}
    };

    auto connections = TaskConfigEnhancer::parse_connections(test_plan);

    REQUIRE(connections.size() == 2);

    // First connection
    CHECK(connections[0].source_step == "source");
    CHECK(connections[0].source_alias == "img");
    CHECK(connections[0].source_port == "image");
    CHECK(connections[0].target_step == "detect");
    CHECK(connections[0].target_port == "image");

    // Second connection
    CHECK(connections[1].source_step == "detect");
    CHECK(connections[1].source_alias == "dets");
    CHECK(connections[1].source_port == "detections");
    CHECK(connections[1].target_step == "track");
    CHECK(connections[1].target_port == "detections");
}

TEST_CASE("TaskConfigEnhancer: Build Output Alias Table", "[task_config_enhancer]") {
    json steps = json::array({
        {
            {"step_id", "source"},
            {"outputs", {{"image", "img"}}}
        },
        {
            {"step_id", "detect"},
            {"outputs", {{"detections", "dets"}}}
        },
        {
            {"step_id", "track"},
            {"outputs", {{"tracks", "trks"}}}
        }
    });

    auto alias_table = TaskConfigEnhancer::build_output_alias_table(steps);

    REQUIRE(alias_table.size() == 3);

    CHECK(alias_table["source.img"].first == "source");
    CHECK(alias_table["source.img"].second == "image");

    CHECK(alias_table["detect.dets"].first == "detect");
    CHECK(alias_table["detect.dets"].second == "detections");

    CHECK(alias_table["track.trks"].first == "track");
    CHECK(alias_table["track.trks"].second == "tracks");
}

TEST_CASE("TaskConfigEnhancer: Validate Connections", "[task_config_enhancer]") {
    json steps = json::array({
        {{"step_id", "source"}},
        {{"step_id", "detect"}},
        {{"step_id", "track"}}
    });

    std::vector<PortConnection> valid_connections = {
        {"source", "img", "image", "detect", "image"}
    };

    auto errors = TaskConfigEnhancer::validate_connections(valid_connections, steps);
    CHECK(errors.empty());
}

TEST_CASE("TaskConfigEnhancer: Validate Connections With Invalid Step", "[task_config_enhancer]") {
    json steps = json::array({
        {{"step_id", "detect"}}
    });

    std::vector<PortConnection> invalid_connections = {
        {"nonexistent", "alias", "port", "detect", "image"}
    };

    auto errors = TaskConfigEnhancer::validate_connections(invalid_connections, steps);

    REQUIRE_FALSE(errors.empty());
    CHECK(errors[0].find("not found") != std::string::npos);
}

TEST_CASE("TaskConfigEnhancer: Enhance Step Config", "[task_config_enhancer]") {
    json step = json{
        {"step_id", "detect"},
        {"action", "R2R.Vision.Detect"}
    };

    std::vector<PortConnection> connections = {
        {"source", "img", "image", "detect", "image"},
        {"detect", "dets", "detections", "track", "detections"}
    };

    auto enhanced = TaskConfigEnhancer::enhance_step_config(step, connections, "detect");

    REQUIRE(enhanced.contains("__input_streams"));
    CHECK(enhanced["__input_streams"].contains("image"));
    CHECK(enhanced["__input_streams"]["image"]["source_step"] == "source");
    CHECK(enhanced["__input_streams"]["image"]["source_port"] == "image");

    REQUIRE(enhanced.contains("__output_streams"));
    CHECK(enhanced["__output_streams"].contains("detections"));
}

TEST_CASE("TaskConfigEnhancer: Multi Input Output", "[task_config_enhancer]") {
    json plan = json{
        {"id", "multi_io"},
        {"steps", json::array({
            {
                {"step_id", "producer"},
                {"action", "Test.Producer"},
                {"outputs", {
                    {"out1", "data1"},
                    {"out2", "data2"}
                }}
            },
            {
                {"step_id", "consumer"},
                {"action", "Test.Consumer"},
                {"inputs", {
                    {"in1", "producer.data1"},
                    {"in2", "producer.data2"}
                }}
            }
        })}
    };

    auto connections = TaskConfigEnhancer::parse_connections(plan);

    REQUIRE(connections.size() == 2);
    CHECK(connections[0].target_port == "in1");
    CHECK(connections[1].target_port == "in2");
}

TEST_CASE("TaskConfigEnhancer: Parse documented shared tunnel aliases for Stream", "[task_config_enhancer]") {
    json plan = json{
        {"steps", json::array({
            {{"step_id", "camera"}, {"action", "R2R.Mock.Camera"},
             {"outputs", {{"frames", "observation_bus"}}}},
            {{"step_id", "vla"}, {"action", "R2R.Mock.VLA"},
             {"inputs", {{"frames", "observation_bus"}}},
             {"outputs", {{"actions", "action_bus"}}}},
            {{"step_id", "joints"}, {"action", "R2R.Mock.Joints"},
             {"inputs", {{"actions", "action_bus"}}}}
        })}
    };
    auto metadata = [](const std::string& action) {
        if (action == "R2R.Mock.Camera") return json{{"stream_outputs", json::array({"frames"})}};
        if (action == "R2R.Mock.VLA") return json{{"stream_inputs", json::array({"frames"})},
                                                    {"stream_outputs", json::array({"actions"})}};
        return json{{"stream_inputs", json::array({"actions"})}};
    };
    auto connections = TaskConfigEnhancer::parse_stream_connections(plan, metadata);
    REQUIRE(connections.size() == 2);
    CHECK(connections[0].from_step == "camera");
    CHECK(connections[0].from_port == "frames");
    CHECK(connections[0].to_step == "vla");
    CHECK(connections[0].to_port == "frames");
    CHECK(connections[1].from_step == "vla");
    CHECK(connections[1].from_port == "actions");
    CHECK(connections[1].to_step == "joints");
    CHECK(connections[1].to_port == "actions");
}
