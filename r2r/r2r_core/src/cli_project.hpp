/**
 * @file cli_project.hpp
 * Data models and interfaces for @brief `r2r project`: environmental harvest of " project " in the original manifest/ language / task /
 *
 * Project =, a + project.yaml main entrance that contains a directory. The relative path book in config is relative
 * config cataloguing (resolve_path for config_loader) so the project is naturally connected:
 *
 *   <proj>/
 *     project.yaml           # List of main entry points (Code Sequencation of ProjectManifest in this document)
 *     config/node.yaml       # daemon config, the relative path is all in the project.
 *     Config/manifest.yaml #manifest (capabilities/morphology)
 *     config/tasks.yaml       # Task Definition
 *     primitives/python/     # Default Environmental Origin (Choose R2R_*.py)
 *     venvs/<env>/           # Named Environment (env create in situ)
 *     logs/
 *
 * Creates a menuconfig-type wizard (run_project_wizard, defined in
 * cli_scaffold_tui.cpp, reuse the TUI helper there; export the / migration re-use the env export
 * Listed +wheels practices (export_env_into/import_env_from extracted from cli_env_pkg.cpp).
 */

#pragma once

#include <string>
#include <vector>

namespace r2r::project {

/// A named environment cited in the project.
struct EnvRef {
    std::string name;      // Environmental name (corresponding to venvs/<name>/)
    std::string python;    // python version, e. g. "3.11" (for migration reconstruction venv)
};

/// General list of works (RAM pattern for project.yaml).
/// Comma-separated list of empty non-empty segments (groups/connect/listen).
std::vector<std::string> split_csv(const std::string& s);
/// Inverse operation: List of commas separated single rows.
std::string join_csv(const std::vector<std::string>& v);

struct ProjectManifest;
/// Network configuration self-check, returns the list of errors (empty = pass). The same set of rules as daemon to start the check:
/// mode can only be peer/client; client must have connect; listen must contain interface_ip when not available.
std::vector<std::string> validate_network(const ProjectManifest& p);

struct ProjectManifest {
    std::string name;                 // Project name
    std::string created_at;           // ISO8601
    std::string r2r_version;          // r2r version at generation
    // The path of each component relative to the root of the project (the default fixed layout, where fields are kept to be defined).
    std::string config_rel = "config/node.yaml";
    std::string manifest_rel = "config/manifest.yaml";
    std::string tasks_rel = "config/tasks.yaml";
    std::string primitives_rel = "primitives/python";

    // Node Identity and Network (used when writing config/manifest).
    std::string node_uuid;
    std::string morphology = "Humanoid";
    // Node Grouping Tabs (Multiple Values). Write a list of groups for selection filtering
    // (task step requirements.group). Only notes are left in the empty manifest.
    std::vector<std::string> groups;
    // The robot describes (in the robot: block of manifest). name= uses its own name (requirements.name orientation).
    // It should be the only one in the cluster; two levels of the vendor/product= model (the primitive spec.compatible match).
    std::string robot_name;
    std::string robot_vendor;
    std::string robot_product;
    std::string interface_ip = "auto";   // Auto-detection; DHCP multi-net environmental recommendation segment ( to generate config comment )
    int zenoh_port = 7447;
    int vis_port = 30928;
    // Zenoh expands, writes in config network.zenoh:
    //   The robotic algorithmic device has access to robotic mode=client + connect, the machine computing device;
    //   mode=peer + listen, two gateways + connect-to-end computing devices.
    std::string zenoh_mode = "peer";            // peer | client
    std::vector<std::string> zenoh_connect;     // Actively connected endpoint, "tcp/IP: port " or naked IP
    std::vector<std::string> zenoh_listen;      // Visible listening endpoints; empty = only listening interface_ip
    std::string socket_path;          // Empty default /tmp/r2r_<name>.sock

    // Cluster security (in the security block of config/node.yaml). Default full level, consistent with old behavior.
    // role = ca→node; encrypt = payload encryption; require_auth = RPC identification;
    // key_rotation_*= only rotates automatically on CA switches and cycles. cluster_secret uses placeholders (replacement changes).
    std::string sec_role = "node";
    bool sec_require_auth = false;
    bool sec_encrypt = false;
    bool sec_rotation_enabled = false;
    int sec_rotation_interval_s = 3600;
    // Cluster key. Empty = generated config with placeholder CHANGE_ME (changed for deployment); non-empty = real value.
    // config/node.yaml and project.yaml (consistent with config, do not enter git).
    std::string sec_cluster_secret;

    std::vector<EnvRef> environments;
};

/// Loads project.yaml from the project catalogue. Successfully returns to true. dir can be the root of the project or its subdirectories (retroactively searched).
bool load_project(const std::string& dir, ProjectManifest& out, std::string& proj_root);

/// Merges the saving of project.yaml, preserves the extension field. Returns the success of writing.
bool write_project_yaml(const ProjectManifest& p, const std::string& proj_root);

/// Generates a complete daemon node config yaml (relative path points to the project).
std::string generate_node_config_yaml(const ProjectManifest& p);

/// Generates the node manifest yaml. capabilities is the list of capabilities id (capability authoritative fields are id).
std::string generate_manifest_yaml(const ProjectManifest& p,
                                   const std::vector<std::string>& capability_ids);

// Empty outside a project; generated files register only under configured roots.
std::string default_primitive_directory(const std::string& lang);
std::string default_task_directory();
bool register_generated_primitive(const std::string& path, const std::string& id, const std::string& lang);
bool register_generated_task(const std::string& path, const std::string& id);

/// menuconfig Project Wizard (defined in cli_scaffold_tui.cpp, reuse TUI helper).
/// create's Blank List, edit's Loaded List; proj_root is the project root catalogue (used to scan the original / environment).
/// returns true= confirmed saving; false= cancels. Only TTY calls.
bool run_project_wizard(ProjectManifest& p, const std::string& proj_root);

}  // namespace r2r::project

/// Top level entrance: `r2r project ...`. extern in cli_main.cpp declares and diverts.
int run_project(const std::vector<std::string>& args);
