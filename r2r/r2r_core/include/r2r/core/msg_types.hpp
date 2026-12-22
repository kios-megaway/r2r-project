#pragma once

/**
 * @file msg_types.hpp
 * ROS-style .msg identity and RIHS01 hashes for native port validation.
 *
 * The native registry parses declarations and compares identities. Python Workers
 * encode CDR/JSON while Daemon forwards bytes. Reference tests verify hash parity
 * with Python and rosidl. Search roots include R2R_MSGS_DIR, project msgs,
 * R2R_MSG_PATH, and explicit add_root() calls.
 */

#include <map>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace r2r::core {

/// Port type check strength (extensions.type_check / R2R_TYPE_CHECK)
enum class TypeCheckMode { Off, Warn, Strict };

TypeCheckMode type_check_mode();
void set_type_check_mode(TypeCheckMode m);
TypeCheckMode type_check_mode_from_string(const std::string& s);  ///< returns to Strict if it cannot be identified
std::string to_string(TypeCheckMode m);

struct MsgFieldType {
    std::string base;           ///< Basic Type Name, or Embedded Type Full Name Pkg/ msg/Name
    int string_bound = -1;      ///< string<=N; -1 = without upper bounds
    enum class Array { None, Fixed, Bounded, Unbounded } array = Array::None;
    int size = 0;               ///< set long array length / has sequence upper bounds

    bool is_primitive() const;
    std::string to_string() const;
};

struct MsgField {
    std::string name;
    MsgFieldType type;
    std::string comment;
};

struct MsgDef {
    std::string pkg;
    std::string name;
    std::string source;
    std::vector<MsgField> fields;
    std::vector<std::string> constants;  ///Original < "TYPE NAME=VALUE", for display only

    std::string full_name() const { return pkg + "/msg/" + name; }
};

/// Standardized port type name
struct NormalizedType {
    std::string full;        ///< pkg/msg/Name
    bool via_alias = false;  ///< Map by bytes/JSON/Image...
    bool humble = false;     ///< with @humble suffix: no more than a name than Hash
};

NormalizedType normalize_type_name(const std::string& name);

class MsgTypeRegistry {
public:
    /// Process-level registry (inertial loading of default search path)
    static MsgTypeRegistry& global();

    /// Emptys all types (the next visit reloads the default search path). The project switch is used.
    void reset();
    /// Loads root/<pkg>/msg/*.msg. Returns the number of files loaded; root does not return 0.
    size_t add_root(const std::string& root);
    /// Load a package directory (under msg_dir is *.msg)
    size_t add_package_dir(const std::string& pkg, const std::string& msg_dir);
    /// Parsing and registering a .msg text. Syntax error or conflict with a registered type of structure
    const MsgDef& add_text(const std::string& pkg, const std::string& name,
                           const std::string& text, const std::string& source = "<string>");

    uint64_t revision() const noexcept {return revision_.load(std::memory_order_acquire);}
    bool contains(const std::string& name) const;
    std::optional<MsgDef> get(const std::string& name) const;
    std::vector<std::string> names() const;
    std::vector<std::string> roots() const;
    /// Errors during loading (paralysis failed, definition conflict), do not throw to avoid a bad .msg drag down daemon
    std::vector<std::string> load_errors() const;
    /// Unsolved Embedded / Cycle Reference
    std::vector<std::string> check_resolved() const;

    /// JSON text for REP-2011 TypeDescription (Hashi input), unknown type discard std::out_of_range
    std::string type_description_json(const std::string& name) const;
    /// "RIHS01_<64 hex>"
    std::string type_hash(const std::string& name) const;

private:
    void load_defaults_locked();
    size_t add_root_locked(const std::string& root);
    const MsgDef& add_text_locked(const std::string& pkg, const std::string& name,
                                  const std::string& text, const std::string& source);
    const MsgDef* find_locked(const std::string& full) const;

    std::atomic<uint64_t> revision_{0};
    mutable std::mutex mu_;
    bool defaults_loaded_ = false;
    std::map<std::string, MsgDef> defs_;
    std::vector<std::string> roots_;
    std::vector<std::string> load_errors_;
    mutable std::map<std::string, std::string> hash_cache_;
};

/// Parsing a single .msg text (not registered). Syntax Error discarding std::runtime_error.
MsgDef parse_msg_text(const std::string& pkg, const std::string& name, const std::string& text,
                      const std::string& source = "<string>");

/// Whether the two port types are directly connected (the same name after standardization). The unknown type is reported separately from the caller unknown-type.
std::string ros_interface_hash(const std::string& name);

bool port_types_compatible(const std::string& producer, const std::string& consumer);

}  // namespace r2r::core
