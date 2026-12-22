#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <vector>
#include <map>
#include <optional>

namespace r2r::collab {

/**
 * @brief port connection information (RPC/Blob mode)
 */
struct PortConnection {
    std::string source_step;      // Source Step ID
    std::string source_alias;     // Source alias
    std::string source_port;      // Source port name
    std::string target_step;      // Target Step ID
    std::string target_port;      // Destination port name
};

/**
 * @briefstream connection information
 */
struct StreamConnection {
    std::string from_step;        // Source Step ID
    std::string from_port;        // Source port name
    std::string to_step;          // Target Step ID
    std::string to_port;          // Destination port name
    std::string topic;            // Optional: Zenoh topic (auto-generated when empty)
};

/**
 * @brief Task Configuration Parser Enhancement
 *
 * Support new input and output syntax:
 * - outputs: {port_name: alias}  (RPC/Blob)
 * - inputs: {port_name: step.alias}  (RPC/Blob)
 * - streams.outputs: ["port_name"]  (Stream)
 * - streams.inputs: [{port: "name", from: "step.port"}]  (Stream)
 */
class TaskConfigEnhancer {
public:
    /**
     * @brief parsing connectivity in task configuration (RPC/Blob)
     *
     * @param plan task plan JSON
     * @return Port Connection List
     */
    static std::vector<PortConnection> parse_connections(const nlohmann::json& plan);

    /**
     * @brief parsing Strem connection in task configuration
     *
     * Note: Only when original metadata state that they are not available, they are not available.
     * Only then will you be recognized as a true Stream connection. The object format inputs/outputs
     * If there is no corresponding stream statement, it will be processed by Pass 4 as RPC/Blob.
     *
     * @param plan task plan JSON
     * @param primitive_metadata original metadata query function
     * List of @return Stream connections
     */
    static std::vector<StreamConnection> parse_stream_connections(
        const nlohmann::json& plan,
        std::function<nlohmann::json(const std::string&)> primitive_metadata);

    /**
     * @brief Build-out aliases
     *
     * List of @param steps steps
     * @return alias map {step_id.alias-> (step_id, port_name)}
     */
    static std::map<std::string, std::pair<std::string, std::string>>
    build_output_alias_table(const nlohmann::json& steps);

    /**
     * @brief Validation of Connection
     *
     * @param connects list
     * List of @param steps steps
     * @return list of errors, empty for authentication
     */
    static std::vector<std::string>
    validate_connections(const std::vector<PortConnection>& connections,
                        const nlohmann::json& steps);

    /**
     * @brief Verify the validity of the Stream connection
     *
     * List of @param connections Stream connections
     * List of @param steps steps
     * @return list of errors, empty for authentication
     */
    static std::vector<std::string>
    validate_stream_connections(const std::vector<StreamConnection>& connections,
                               const nlohmann::json& steps);

    /**
     * @brief enhance step configuration, add stream connection information
     *
     * Convert new inputs/outputs syntax to actual stream connection configuration
     *
     * @param step StepJSON
     * @param connects list
     * @param step_id Current StepID
     * @return enhanced step configuration
     */
    static nlohmann::json enhance_step_config(
        const nlohmann::json& step,
        const std::vector<PortConnection>& connections,
        const std::string& step_id
    );

private:
    /**
     * @brief parsing input source string "step.alias"
     *
     * @param source string
     * @return {step_id, alias}
     */
    static std::optional<std::pair<std::string, std::string>>
    parse_input_source(const std::string& source);

    /**
     * @brief parsing Stream source string "step.port"
     *
     * @param source string
     * @return {step_id, port_name}
     */
    static std::optional<std::pair<std::string, std::string>>
    parse_stream_source(const std::string& source);
};

} // namespace r2r::collab
