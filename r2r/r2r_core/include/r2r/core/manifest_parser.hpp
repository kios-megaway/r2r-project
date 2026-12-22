#pragma once

#include <string>
#include <vector>
#include <map>
#include <optional>
#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>

#include "r2r/core/robot_model.hpp"

namespace r2r::core {

struct BrainProfile {
    std::string hardware_id;
    struct { int total_vram_mb = 0; double bandwidth_gbs = 0.0; } memory;
    std::map<std::string, double> precision_performance;
};

// Add ] multi-dimensional cost vector to [
struct CostVector {
    double energy = 0.1;    // It's working.
    double compute = 0.1;   // I'm counting.
    double latency = 0.1;   // Inherent delay
    double bandwidth = 0.0; // Bandwidth occupation
};

// [New] Profile Structure (corresponds to profiles in YAML)
struct PrimitiveProfile {
    std::string name;        // e.g., "UHD_H264"
    double quality = 0.5;    // (0.0-1.0) mass score

    nlohmann::json params;   // Default Execution Parameters
    CostVector costs;        // Resource costs

    // Physical/hardware constraints (for competitive selection)
    std::map<std::string, std::string> constraints;
};

// [New] Implantation Structure (relative to YAML Implications)
struct PrimitiveImpl {
    std::string name;        // e.g., "Front_Main_Cam"
    std::string driver;      // e.g., "v4l2"
    std::vector<PrimitiveProfile> profiles;
};

struct Capability {
    std::string id;
    std::string description;
    std::vector<PrimitiveImpl> implementations;
};

struct Manifest {
    std::string uuid;
    BrainProfile brain;
    std::vector<Capability> capabilities;
    // Node grouping labels (multiple values). step declaration for auction candidate filter: task
    // requirements.group is bid only when the groups contains the node of that value. Empty = is not a group
    // Change the group name across the nodes to a stable one.
    // Distinguished from morphology.type (capacity dimension) and uuid (single identity).
    std::vector<std::string> groups;
    // The robotic model of this machine: manifest Top Level robot: {vendor, product}. The empty = does not state that,
    // Node like this doesn't say the primitive of compatible. It's broadcast on the heartbeat.
    RobotModel robot;
    // The user's own name of robot: manifest robot.name. The task is directed by requirements.name.
    // It's a supplement to requirements.uuid (name to remember, uuid to recognize the machine).
    // auction failed with a different name and did not randomly select one when renamed. Empty = is not named.
    std::string robot_name;
    // The name of this organ (manifest robot.joints) is in order, i.e., the lower mark of the joint.
    // `@r2r.shape robot.joints` verifies the / joint name for the length of the array. The empty = does not declare it and does not verify it.
    std::vector<std::string> robot_joints;
    YAML::Node raw_node;
};

class ManifestParser {
public:
    static Manifest load(const std::string& path);
private:
    static YAML::Node load_recursive(const std::string& path);
    static void merge_yaml_nodes(YAML::Node& target, const YAML::Node& source);
    static Manifest parse_node(const YAML::Node& node);
};

} // namespace r2r::core
