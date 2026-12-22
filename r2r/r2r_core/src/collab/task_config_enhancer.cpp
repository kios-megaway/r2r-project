/**
 * @file task_config_enhancer.cpp
 * @brief Task Profile Enhancement Achieved
 */

#include "r2r/collab/task_config_enhancer.hpp"
#include <spdlog/spdlog.h>
#include <regex>
#include <set>

namespace r2r::collab {

std::vector<PortConnection>
TaskConfigEnhancer::parse_connections(const nlohmann::json& plan) {
    std::vector<PortConnection> connections;

    if (!plan.contains("steps") || !plan["steps"].is_array()) {
        spdlog::warn("[TaskConfigEnhancer] No steps found in plan");
        return connections;
    }

    // Build an output alias table first
    auto alias_table = build_output_alias_table(plan["steps"]);

    // Run through all steps, parse inputs fields
    for (const auto& step : plan["steps"]) {
        if (!step.contains("step_id")) {
            continue;
        }

        std::string step_id = step["step_id"].get<std::string>();

        // Parsing inputs fields
        if (step.contains("inputs") && step["inputs"].is_object()) {
            for (auto it = step["inputs"].begin(); it != step["inputs"].end(); ++it) {
                std::string target_port = it.key();
                std::string source_ref = it.value().get<std::string>();

                // Parsing Source Reference "step.alias"
                auto parsed = parse_input_source(source_ref);
                if (!parsed) {
                    spdlog::error("[TaskConfigEnhancer] Invalid input source '{}' in step '{}'",
                                 source_ref, step_id);
                    continue;
                }

                auto [source_step, source_alias] = *parsed;
                std::string full_alias = source_step + "." + source_alias;

                // Find ports with aliases
                auto alias_it = alias_table.find(full_alias);
                if (alias_it == alias_table.end()) {
                    spdlog::error("[TaskConfigEnhancer] Output alias '{}' not found", full_alias);
                    continue;
                }

                auto [resolved_step, source_port] = alias_it->second;

                // Create Connection
                PortConnection conn;
                conn.source_step = resolved_step;
                conn.source_alias = source_alias;
                conn.source_port = source_port;
                conn.target_step = step_id;
                conn.target_port = target_port;

                connections.push_back(conn);

                spdlog::debug("[TaskConfigEnhancer] Connection: {}:{} -> {}:{}",
                            conn.source_step, conn.source_port,
                            conn.target_step, conn.target_port);
            }
        }
    }

    return connections;
}

std::map<std::string, std::pair<std::string, std::string>>
TaskConfigEnhancer::build_output_alias_table(const nlohmann::json& steps) {
    std::map<std::string, std::pair<std::string, std::string>> alias_table;

    for (const auto& step : steps) {
        if (!step.contains("step_id")) {
            continue;
        }

        std::string step_id = step["step_id"].get<std::string>();

        // Parsing outputs fields
        if (step.contains("outputs") && step["outputs"].is_object()) {
            for (auto it = step["outputs"].begin(); it != step["outputs"].end(); ++it) {
                std::string port_name = it.key();
                std::string alias = it.value().get<std::string>();

                std::string full_alias = step_id + "." + alias;

                if (alias_table.find(full_alias) != alias_table.end()) {
                    spdlog::warn("[TaskConfigEnhancer] Duplicate output alias '{}'", full_alias);
                }

                alias_table[full_alias] = {step_id, port_name};

                spdlog::debug("[TaskConfigEnhancer] Output alias: {} -> {}:{}",
                            full_alias, step_id, port_name);
            }
        }
    }

    return alias_table;
}

std::vector<std::string>
TaskConfigEnhancer::validate_connections(
    const std::vector<PortConnection>& connections,
    const nlohmann::json& steps) {

    std::vector<std::string> errors;

    // Build Step ID Pool
    std::set<std::string> step_ids;
    for (const auto& step : steps) {
        if (step.contains("step_id")) {
            step_ids.insert(step["step_id"].get<std::string>());
        }
    }

    // Verify every connection
    for (const auto& conn : connections) {
        // Verify source step exists
        if (step_ids.find(conn.source_step) == step_ids.end()) {
            errors.push_back("Source step '" + conn.source_step + "' not found");
        }

        // Validate target step exists
        if (step_ids.find(conn.target_step) == step_ids.end()) {
            errors.push_back("Target step '" + conn.target_step + "' not found");
        }

        // Could add more authentication: port availability, type matching, etc.
    }

    return errors;
}

nlohmann::json
TaskConfigEnhancer::enhance_step_config(
    const nlohmann::json& step,
    const std::vector<PortConnection>& connections,
    const std::string& step_id) {

    nlohmann::json enhanced = step;

    // Find all input connections for this step
    nlohmann::json input_streams = nlohmann::json::object();

    for (const auto& conn : connections) {
        if (conn.target_step == step_id) {
            // Build stream connection information
            nlohmann::json stream_info;
            stream_info["source_step"] = conn.source_step;
            stream_info["source_port"] = conn.source_port;
            stream_info["source_alias"] = conn.source_alias;

            input_streams[conn.target_port] = stream_info;
        }
    }

    // Add to Step Configuration
    if (!input_streams.empty()) {
        enhanced["__input_streams"] = input_streams;
    }

    // Find all output connections for this step
    nlohmann::json output_streams = nlohmann::json::object();

    for (const auto& conn : connections) {
        if (conn.source_step == step_id) {
            // Record output port information
            if (!output_streams.contains(conn.source_port)) {
                output_streams[conn.source_port] = nlohmann::json::array();
            }

            nlohmann::json target_info;
            target_info["target_step"] = conn.target_step;
            target_info["target_port"] = conn.target_port;

            output_streams[conn.source_port].push_back(target_info);
        }
    }

    if (!output_streams.empty()) {
        enhanced["__output_streams"] = output_streams;
    }

    return enhanced;
}

std::optional<std::pair<std::string, std::string>>
TaskConfigEnhancer::parse_input_source(const std::string& source) {
    // Parsing : "step_id.alias"
    size_t dot_pos = source.find('.');

    if (dot_pos == std::string::npos || dot_pos == 0 || dot_pos == source.length() - 1) {
        return std::nullopt;
    }

    std::string step_id = source.substr(0, dot_pos);
    std::string alias = source.substr(dot_pos + 1);

    return std::make_pair(step_id, alias);
}

std::optional<std::pair<std::string, std::string>>
TaskConfigEnhancer::parse_stream_source(const std::string& source) {
    // Parsing : "step_id.port_name"
    size_t dot_pos = source.find('.');

    if (dot_pos == std::string::npos || dot_pos == 0 || dot_pos == source.length() - 1) {
        return std::nullopt;
    }

    std::string step_id = source.substr(0, dot_pos);
    std::string port_name = source.substr(dot_pos + 1);

    return std::make_pair(step_id, port_name);
}

std::vector<StreamConnection>
TaskConfigEnhancer::parse_stream_connections(
    const nlohmann::json& plan,
    std::function<nlohmann::json(const std::string&)> primitive_metadata) {

    std::vector<StreamConnection> connections;

    if (!plan.contains("steps") || !plan["steps"].is_array()) {
        spdlog::warn("[TaskConfigEnhancer] No steps found in plan");
        return connections;
    }

    // Build both reference forms used by the task contract. The public task
    // format connects ports through a shared tunnel alias (for example
    // `camera.outputs.frames = observation_bus` and
    // `vla.inputs.frames = observation_bus`). The qualified form
    // `camera.observation_bus` is kept for internal and legacy plans.
    std::map<std::string, std::tuple<std::string, std::string, std::string>> output_map;
    std::map<std::string, std::vector<std::tuple<std::string, std::string, std::string>>> tunnel_map;

    for (const auto& step : plan["steps"]) {
        if (!step.contains("step_id") || !step.contains("action")) {
            continue;
        }
        std::string step_id = step["step_id"].get<std::string>();
        std::string action = step["action"].get<std::string>();

        // Parsing outputs object format: {port_name: "lias"}
        if (step.contains("outputs") && step["outputs"].is_object()) {
            for (auto it = step["outputs"].begin(); it != step["outputs"].end(); ++it) {
                std::string port_name = it.key();
                std::string alias = it.value().get<std::string>();

                std::string full_key = step_id + "." + alias;
                auto binding = std::make_tuple(step_id, port_name, action);
                output_map[full_key] = binding;
                auto& producers = tunnel_map[alias];
                if (std::find(producers.begin(), producers.end(), binding) == producers.end())
                    producers.push_back(binding);

                spdlog::debug("[TaskConfigEnhancer] Output mapping: {} -> {}:{} (action: {})",
                            full_key, step_id, port_name, action);
            }
        }
    }

    // Second time: parse inputs and build connections (only handle real Stream ports)
    for (const auto& step : plan["steps"]) {
        if (!step.contains("step_id") || !step.contains("action")) {
            continue;
        }
        std::string step_id = step["step_id"].get<std::string>();
        std::string consumer_action = step["action"].get<std::string>();

        // Parsing inputs object format: {port_name: "source_step.alias"}
        if (step.contains("inputs") && step["inputs"].is_object()) {
            for (auto it = step["inputs"].begin(); it != step["inputs"].end(); ++it) {
                std::string to_port = it.key();
                std::string source_ref = it.value().get<std::string>();

                // Resolve the documented shared-tunnel form first, then the
                // qualified legacy form. Both forms produce the same internal
                // connection and therefore the same data-plane topic.
                std::vector<std::tuple<std::string, std::string, std::string>> bindings;
                auto tunnel_it = tunnel_map.find(source_ref);
                if (tunnel_it != tunnel_map.end()) {
                    bindings = tunnel_it->second;
                } else {
                    auto qualified_it = output_map.find(source_ref);
                    if (qualified_it == output_map.end()) {
                        spdlog::warn("[TaskConfigEnhancer] Input source '{}' not found in outputs for step '{}'",
                                   source_ref, step_id);
                        continue;
                    }
                    bindings.push_back(qualified_it->second);
                }

                for (const auto& binding : bindings) {
                auto [from_step, from_port, producer_action] = binding;

                // Query metadata and include only edges whose endpoint ports
                // both declare the Stream transport.
                bool is_stream = false;

                try {
                    // Query producer metadata
                    auto producer_meta = primitive_metadata(producer_action);
                    // Query consumer metadata
                    auto consumer_meta = primitive_metadata(consumer_action);

                    // Check if the producer has declared this port as stream_output.
                    bool producer_has_stream = false;
                    if (producer_meta.contains("stream_outputs") && producer_meta["stream_outputs"].is_array()) {
                        for (const auto& port : producer_meta["stream_outputs"]) {
                            if (port.is_string() && port.get<std::string>() == from_port) {
                                producer_has_stream = true;
                                break;
                            }
                        }
                    }

                    // Check if the consumer has declared this port as stream_input.
                    bool consumer_has_stream = false;
                    if (consumer_meta.contains("stream_inputs") && consumer_meta["stream_inputs"].is_array()) {
                        for (const auto& port : consumer_meta["stream_inputs"]) {
                            if (port.is_string() && port.get<std::string>() == to_port) {
                                consumer_has_stream = true;
                                break;
                            }
                        }
                    }

                    // Only if both ends state the stream port is considered a true Stream connection
                    is_stream = producer_has_stream && consumer_has_stream;

                    if (!is_stream) {
                        spdlog::debug("[TaskConfigEnhancer] Connection {}:{} -> {}:{} is NOT a stream "
                                    "(producer_stream={}, consumer_stream={}), will be handled by RPC/Blob pass",
                                    from_step, from_port, step_id, to_port,
                                    producer_has_stream, consumer_has_stream);
                        continue;
                    }

                } catch (const std::exception& e) {
                    spdlog::warn("[TaskConfigEnhancer] Failed to query primitive metadata: {}", e.what());
                    // Conservative processing when query failed: not as Stream, to Pass 4
                    continue;
                }

                // Confirm as Stream connection, add list
                StreamConnection conn;
                conn.from_step = from_step;
                conn.from_port = from_port;
                conn.to_step = step_id;
                conn.to_port = to_port;

                connections.push_back(conn);

                spdlog::info("[TaskConfigEnhancer] Stream connection validated: {}.{} -> {}.{} "
                           "(both ports declared as stream)",
                           conn.from_step, conn.from_port, conn.to_step, conn.to_port);
                }
            }
        }
    }

    spdlog::info("[TaskConfigEnhancer] Parsed {} stream connections (validated with primitive metadata)",
                connections.size());

    return connections;
}

std::vector<std::string>
TaskConfigEnhancer::validate_stream_connections(
    const std::vector<StreamConnection>& connections,
    const nlohmann::json& steps) {

    std::vector<std::string> errors;

    // Collect all steps of ID
    std::set<std::string> step_ids;
    for (const auto& step : steps) {
        if (step.contains("step_id")) {
            step_ids.insert(step["step_id"].get<std::string>());
        }
    }

    // Verify every stream connection
    for (const auto& conn : connections) {
        // Verify source step exists
        if (step_ids.find(conn.from_step) == step_ids.end()) {
            errors.push_back("Stream source step '" + conn.from_step + "' not found");
        }

        // Validate target step exists
        if (step_ids.find(conn.to_step) == step_ids.end()) {
            errors.push_back("Stream target step '" + conn.to_step + "' not found");
        }

        // Authentication port name is not empty
        if (conn.from_port.empty()) {
            errors.push_back("Stream source port is empty for connection from '" +
                           conn.from_step + "' to '" + conn.to_step + "'");
        }

        if (conn.to_port.empty()) {
            errors.push_back("Stream target port is empty for connection from '" +
                           conn.from_step + "' to '" + conn.to_step + "'");
        }
    }

    if (!errors.empty()) {
        spdlog::warn("[TaskConfigEnhancer] Found {} stream connection validation errors",
                    errors.size());
    }

    return errors;
}

} // namespace r2r::collab
