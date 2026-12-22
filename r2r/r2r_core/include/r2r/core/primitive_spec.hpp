/**
 * @file primitive_spec.hpp
 * Shared primitive metadata for capability discovery and plan validation.
 *
 * Initialization arguments use string/int/float/bool/array/object/any. Invocation
 * request_schema uses a supported JSON Schema subset for nested data.
 * spec_declared distinguishes declared contracts from legacy placeholders.
 */

#pragma once

#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "r2r/core/robot_model.hpp"

namespace r2r::core {

/**
 * Initialization argument types.
 *
 * Any explicitly accepts unconstrained values, such as configuration blocks
 * forwarded to another library. It is an authored declaration, unlike a missing
 * contract.
 */
enum class ArgType { Any, String, Int, Float, Bool, Array, Object };

// Public declarations use one ID grammar and one spec contract for both backends.
// Empty error string / error list means valid. from_json remains tolerant for legacy stubs.
std::string validate_primitive_id(const std::string& id);
std::string primitive_base_id(const std::string& reference);
std::string primitive_reference(const std::string& id, const std::string& version);
// Match Python str.strip(): an all-whitespace author/version is not metadata.
bool primitive_metadata_has_text(const std::string& text);
std::vector<std::string> validate_primitive_spec(const nlohmann::json& spec);
void require_valid_primitive_spec(const nlohmann::json& spec);
struct PrimitiveSpec;
void validate_primitive_lock(const PrimitiveSpec& spec, const nlohmann::json& required);

std::string arg_type_to_string(ArgType t);
ArgType arg_type_from_string(const std::string& s);

/**
 * Return whether a JSON value matches the declared argument type.
 *
 * Int accepts integers. Float accepts integer and floating-point JSON numbers.
 */
bool json_matches_arg_type(const nlohmann::json& v, ArgType t);

/**
 * @brief Declaration of individual parameters
 */
struct ArgSpec {
    std::string name;
    ArgType type = ArgType::Any;
    bool required = false;
    /// Default value. null indicates no default (required=false and no default means the primitive is used for its own purposes)
    nlohmann::json default_value;
    /// A description of the parameters in the capability catalog.
    std::string summary;
    /// Allows an item count value; non-empty time check if the reference is in it.
    std::vector<std::string> enum_values;
    nlohmann::json extensions = nullptr;

    nlohmann::json to_json() const;
    static ArgSpec from_json(const nlohmann::json& j);
};

/**
 * @brief data port statement to verify port fields of inputs/outputs in tasks.yaml.
 */
struct PortSpec {
    std::string name;
    std::string summary;
    /// Enter the port: true means you can't run without a connection. The output port is meaningless.
    bool required = true;
    /// The port at which spec is published must state the type of message.
    std::string type;
    /// Transtask mechanism: "stream" for flow tunnel (default); "rpc" for blob/RPC channel by port route.
    std::string method = "stream";
    nlohmann::json extensions = nullptr;
    nlohmann::json semantic = nullptr;

    nlohmann::json to_json() const;
    static PortSpec from_json(const nlohmann::json& j);
};

/**
 * @brief full self-presentation of an primitive
 */
struct PrimitiveSpec {
    std::string id;
    /// A description of the primitive in the competency catalogue.
    std::string summary;
    /// "cpp" | "python"
    std::string lang = "cpp";
    double cost = 0.5;

    /// Name environment. Empty = default environment. Primitive states which version of Python + venv to run,
    /// daemon thus directs the task to the environment-specific worker (see config_loader.hpp EnvironmentDef).
    std::string environment;

    /// The new SDK declaration must be filled in in version, author. Old plugins and unsolved stub can be empty.
    std::string version;
    std::string author;

    /**
     * Resident primitive: returns when its duration ends or it is cancelled.
     *
     * Validation requires background execution for resident DAG steps; otherwise
     * downstream steps could wait indefinitely for a completion signal.
     */
    bool resident = false;

    /// Explicit OperationService wire contract; background alone is not compatibility.
    std::string operation_protocol;
    /// Python optional serve(request, context) capability, independently of resident.
    bool supports_service = false;
    bool supports_arbitration = false;
    std::string arbitration_protocol;
    nlohmann::json arbitration = nullptr;
    nlohmann::json resumption = nullptr;
    nlohmann::json scheduling = nullptr;

    std::vector<ArgSpec> args;
    std::vector<PortSpec> inputs;
    std::vector<PortSpec> outputs;
    /// Optional synchronous result contract; distinct from stream output ports.
    nlohmann::json result_channels = nullptr;
    /// Optional synchronous call input; separate from args and Stream/Blob ports.
    nlohmann::json request_schema = nullptr;
    /// Initialization configuration; staged API edits apply at resource restart.
    nlohmann::json config_schema = nullptr;
    // Signal declarations retain all fields (including timeout/data metadata).
    nlohmann::json waits = nlohmann::json::array();
    nlohmann::json emits = nlohmann::json::array();

    /// Requirements for carrying nodes, such as {"type": "VisionSensor"}.
    /// Matches manifest's morphology for bid filtering.
    std::map<std::string, std::string> node_requirements;

    /// For a suitable robotic model (manufacturing/product level), see robot_model.hpp. Empty = open-ended.
    /// The non-empty time scheduler bid is automatically injected, and only manifest robot matches the node.
    std::vector<RobotModel> compatible;

    /**
     * Whether @brief is an author 's declaration (rather than an automatic synthesis of an empty shell)
     *
     * See header. The false timer may not be denied on args/inputs/outputs basis.
     */
    bool spec_declared = false;
    nlohmann::json extensions = nullptr;
    nlohmann::json execution = nullptr;

    nlohmann::json to_json() const;
    static PrimitiveSpec from_json(const nlohmann::json& j);

    /**
     * @brief synthesizes an empty shell (spec_declared=false) with id only
     */
    static PrimitiveSpec stub(const std::string& id, const std::string& lang);

    const ArgSpec* find_arg(const std::string& name) const;
    const PortSpec* find_input(const std::string& name) const;
    const PortSpec* find_output(const std::string& name) const;
};

/// Normalize an opt-in call contract; finite params omit initialization/internal fields.
nlohmann::json normalize_primitive_request(const PrimitiveSpec& spec, const nlohmann::json& payload,
                                         bool finite=false, bool bindings=false);

/// Validate one successful business result against an optional channel contract.
/// Returns an empty string when valid or when no result contract was declared.
std::string validate_result_channels(const PrimitiveSpec& spec, const nlohmann::json& data);

}  // namespace r2r::core
