// Shared drafts and generation interfaces for CLI flags and terminal wizards.
#pragma once

#include <map>
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace r2r::scaffold {

/// Draft of one spec.args entry.
struct ArgDraft {
    std::string name;
    std::string type = "string";   // string|int|float|bool|array|object|any
    std::string default_literal;   // User-entered literal; emitted according to the declared type.
    std::string summary;
    bool required = false;         // spec.args[].required
    std::vector<std::string> enum_values;  // Allowed values; validated when nonempty.
    nlohmann::json extensions = nullptr;
};

/// Draft of one spec.inputs or spec.outputs entry.
struct PortDraft {
    std::string name;
    std::string summary;
    std::string data_type;   // Declared payload type, used by worker_stream.
    bool required = true;    // Whether an input is required; ignored for output ports.
    // Transport method: stream (default) or rpc (Blob routing by port).
    // RPC scaffolds generate get_blob/add_return_blob examples in execute().
    std::string method = "stream";
    nlohmann::json extensions = nullptr;
    nlohmann::json semantic = nullptr;
};

/// Draft of one spec.emits or spec.waits entry.
struct SignalDraft {
    std::string name;
    std::string summary;
};

/// Inputs shared by the primitive wizard and command-line flags.
struct PrimitiveDraft {
    std::string id;                 // "R2R.Vision.Detect"
    double cost = 0.5;
    std::string summary;
    std::vector<ArgDraft> args;
    std::vector<PortDraft> inputs;
    std::vector<PortDraft> outputs;
    std::vector<SignalDraft> emits;   // signals template
    std::vector<SignalDraft> waits;   // signals template
    bool resident = false;
    // Empty: finite/continuous legacy template. v1: request-driven resident template.
    // Preserve unknown versions during spec-only editing rather than deleting them.
    std::string operation_protocol;
    std::string kind; // auto|execute|handler|stream|arbiter|model-arbiter|replica-stage
    bool monitor = false;
    bool task_service = false; // --service: shared model handler template
    nlohmann::json interface_spec = nlohmann::json::object(); // Preserve request/config/result contracts during editing.
    bool editing_spec = false; // lifecycle cannot change without rewriting execute()
    std::string version;   // will fill metadata; default 0.1.0
    std::string author;    // Third-party IDs include an alphanumeric author suffix.
    bool official = false; // --official omits the author suffix.
    std::map<std::string, std::string> node_requirements;  // Like "type": "VisionSensor"
    // Repeatable Vendor/Product constraints; Vendor alone matches all products.
    // Written to the primitive decorator's compatible argument.
    std::vector<std::string> compatible;
    // A named environment writes spec.environment and selects
    // venvs/<env>/primitives. Empty selects the default environment.
    std::string environment;
    // Generate a package with __init__.py, primitive.py, metadata, and assets.
    // The default generates a single-file primitive.
    bool package = false;
};

// Task drafts keep data references, completion dependencies, and signal waits
// separate. They can also call shared/composed services and bind named arbiters.

/// Upstream wait references combined with AND (default) or OR.
/// YAML uses a string, a list for AND, or {or: [...]} for OR.
struct WaitDep {
    std::vector<std::string> upstreams;   // List of step_id upstream
    bool use_or = false;                  // True=OR (any satisfaction); false=AND (all satisfaction, default)
};

/// A step in the task map.
struct TaskStepDraft {
    std::string step_id;                          // "step1"
    std::string action;                           // Primitive ID, for example "R2R.Math.Add".
    std::string service;
    nlohmann::json scheduling = nlohmann::json::object();
    bool service_owner = false; // --service ID:PRIMITIVE -> task.services binding
    nlohmann::json request = nlohmann::json::object();
    nlohmann::json inputs = nlohmann::json::object();
    nlohmann::json outputs = nlohmann::json::object();
    bool background = false;
    std::string role = "node";                    // Reference to a id in roles[]
    std::map<std::string, std::string> params;    // User-entered values, prefilled from spec.args defaults.
    // Waits: wait signal name upstream dependency (more upstream + AND/OR).
    std::map<std::string, WaitDep> waits;
    // The following two are derived from the selected primitive spec, which is interactive only with the wizard (without yaml):
    std::vector<std::string> spec_wait_names;     // spec.waits names shown by the wizard.
    std::vector<std::string> spec_emit_names;     // spec.emits names offered as upstream sources.
    // Record the type (int/float/bool/string) of each param key and decide whether to add quotation marks to the yaml.
    std::map<std::string, std::string> param_types;
};

/// The task role requirement block.
struct TaskRoleDraft {
    std::string id = "node";
    std::map<std::string, std::string> requirements = {{"type", "Humanoid"}};
};

/// All inputs for a new task.
struct TaskDraft {
    std::string id;                       // "my_task"
    std::string name;                     // Display name.
    std::vector<TaskRoleDraft> roles = {TaskRoleDraft{}};
    std::vector<TaskStepDraft> steps;
    bool operations = false; // simple all-operation sequence, no roles/control wiring
    std::string task_template = "dag";
    nlohmann::json arbitrators = nlohmann::json::object();
    nlohmann::json service_definitions = nlohmann::json::object();
    nlohmann::json data_sources = nlohmann::json::object();
    std::map<std::string, std::string> intent_bindings;
    std::map<std::string, nlohmann::json> dependencies;
    nlohmann::json flow_schema;
    nlohmann::json flow_result;
    nlohmann::json input = nlohmann::json::object();
    nlohmann::json base_plan = nlohmann::json::object();
};

/// A valid parameter type (spec only this 7 species, see primitive_spec.hpp).
extern const std::vector<std::string> kArgTypes;

/// id → Module Name of / Class: R2R.Vision.Detect → R2R_Vision_Detect
std::string id_to_module(const std::string& id);

/// Validate the primitive ID grammar; return an empty string on success.
std::string validate_id(const std::string& id);

nlohmann::json argument_default(const ArgDraft& arg);
nlohmann::json primitive_manifest(const PrimitiveDraft& draft, const std::string& lang);
int write_cpp_primitive(const PrimitiveDraft& draft, const std::string& directory, bool force);

/// Return primitive draft errors; an empty list allows generation.
std::vector<std::string> validate_draft(const PrimitiveDraft& d);

/// Complete and validate an author-qualified ID for a new primitive.
/// Preserve identity during spec editing. Return an error without modifying the draft on failure.
std::string prepare_primitive_identity(PrimitiveDraft& d);

/// Default version to 0.1.0 and infer author from the ID suffix or local identity.
/// If no author is available, validation requires an explicit --author.
void fill_default_metadata(PrimitiveDraft& d);

/// Generate Python source from a validated primitive draft.
std::string generate_primitive_py(const PrimitiveDraft& d);

/// Validate, generate, write, and syntax-check a primitive. Return zero on success.
int write_primitive(const PrimitiveDraft& d, const std::string& out_dir, bool force);

/// Find the bundled Python interpreter, falling back to python3 on PATH.
std::string find_python();

/// Check generated Python syntax at file_path.
/// Return an empty string on success, an error on failure, or "skip" without Python.
std::string py_compile_check(const std::string& py, const std::string& file_path);

/// Edit a primitive draft on a TTY; return true on save and false on cancel.
bool run_primitive_wizard(PrimitiveDraft& draft);

// --- `r2r new task` / `r2r edit primitive` ---------------------------------

/// Import a module and read class metadata without constructing its primitive.
/// Return spec JSON, an empty string without Python, or an "ERROR: " diagnostic.
std::string extract_primitive_spec_json(const std::string& py_file_path);

/// Generate task YAML while preserving declared value types.
std::string generate_task_yaml(const TaskDraft& d);
nlohmann::json task_draft_plan(const TaskDraft& d);
nlohmann::json scaffold_json(const std::string& value);
void select_primitive_kind(PrimitiveDraft& d, const std::string& kind);

/// Return task draft errors; an empty list allows generation.
std::vector<std::string> validate_task_draft(const TaskDraft& d);

/// Populate an editable draft from spec JSON; return whether conversion succeeded.
bool spec_json_to_draft(const nlohmann::json& spec, PrimitiveDraft& out);

/// Edit a task draft on a TTY, discovering primitives under primitives_dir.
/// Return true on save and false on cancel.
bool run_task_wizard(TaskDraft& draft, const std::string& primitives_dir);

struct ResourceDraft {
    std::string name;
    std::string kind="data";
    std::string version="1.0.0";
    std::string loader; // empty: infer json template / bytes file
    std::string source;
    std::string root="resources"; // shared independent resource root
    std::string package_dir; // optional embedded mode
    nlohmann::json options=nlohmann::json::object();
    uint64_t cost=1;
    bool force=false;
};
std::string validate_resource_draft(const ResourceDraft& draft);
std::string resource_destination(const ResourceDraft& draft);
std::string write_resource(const ResourceDraft& draft);
/// Generates on confirmed save; returns false on cancel. Errors stay in wizard.
bool run_resource_wizard(ResourceDraft& draft, const std::string& project_root="");

/// Offline versioned resource package generator (`r2r new resource`).
int run_new_resource(const std::vector<std::string>& args);

}  // namespace r2r::scaffold

/// Dispatch the top-level new command.
int run_scaffold(const std::vector<std::string>& args);

/// Dispatch the top-level edit command.
int run_edit(const std::vector<std::string>& args);
