#include "r2r/core/scheduling_contract.hpp"
#include "r2r/core/primitive_spec.hpp"
#include "r2r/core/request_contract.hpp"

#include <cmath>
#include <cctype>
#include <regex>
#include <set>
#include <stdexcept>

namespace r2r::core {

std::string validate_primitive_id(const std::string& id) {
    // ASCII only: each dot-separated segment starts with a letter; the optional
    // author suffix is alphanumeric and belongs to the end of the whole ID.
    static const std::regex pattern("R2R(\\.[A-Za-z][A-Za-z0-9]*)+(__[A-Za-z0-9]+)?");
    if (!std::regex_match(id, pattern))
        return "invalid primitive id '" + id + "': expected R2R.<Name>[.<Name>...][__author]; "
               "segments start with a letter and contain only ASCII letters/digits; author is alphanumeric";
    return {};
}

std::string primitive_base_id(const std::string& reference) {
    return reference.substr(0, reference.find('@'));
}

std::string primitive_reference(const std::string& id, const std::string& version) {
    if (auto error = validate_primitive_id(id); !error.empty()) throw std::invalid_argument(error);
    if (version.empty() || version.size() > 128 ||
        version.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._+-") != std::string::npos ||
        !std::isalnum(static_cast<unsigned char>(version.front()))) throw std::invalid_argument("invalid primitive version reference");
    return id + "@" + version;
}

bool primitive_metadata_has_text(const std::string& text) {
    // Python str.isspace's Unicode whitespace set, expressed as UTF-8 tokens.
    // Avoid locale-sensitive cctype calls: author names can contain non-ASCII text.
    static const std::vector<std::string> whitespace = {
        " ", "\t", "\n", "\v", "\f", "\r", "\x1c", "\x1d", "\x1e", "\x1f",
        u8"\u0085", u8"\u00a0", u8"\u1680", u8"\u2000", u8"\u2001", u8"\u2002",
        u8"\u2003", u8"\u2004", u8"\u2005", u8"\u2006", u8"\u2007", u8"\u2008",
        u8"\u2009", u8"\u200a", u8"\u2028", u8"\u2029", u8"\u202f", u8"\u205f", u8"\u3000"
    };
    for (size_t pos = 0; pos < text.size();) {
        const auto start = pos;
        for (const auto& token : whitespace) {
            if (text.compare(pos, token.size(), token) == 0) { pos += token.size(); break; }
        }
        if (pos == start) return true;
    }
    return false;
}

namespace {
void validate_extensions(const nlohmann::json& value, const std::string& path,
                         std::vector<std::string>& errors) {
    if(!value.is_object()){errors.push_back(path+": must be an object with namespaced keys");return;}
    for(const auto& item:value.items())if(item.key().find('.')==std::string::npos)
        errors.push_back(path+": extension keys must be namespaced, e.g. com.acme.label");
}
void validate_semantic(const nlohmann::json& value, const std::string& path,
                       std::vector<std::string>& errors) {
    if(!value.is_object()){errors.push_back(path+": must be an object");return;}
    for(const auto& item:value.items()) {
        const auto& key=item.key();const auto& v=item.value();bool valid=false;
        if(key=="unit" || key=="frame" || key=="clock" || key=="encoding")valid=v.is_string() && primitive_metadata_has_text(v.get<std::string>());
        else if(key=="shape") {
            valid=v.is_array() && !v.empty();
            if(valid)for(const auto& n:v)if(!n.is_number_integer() || n<1 || n>2147483647)valid=false;
        } else if(key=="max_age_ms" || key=="rate_hz")valid=v.is_number() && std::isfinite(v.get<double>()) && v.get<double>()>0;
        if(!valid)errors.push_back(path+"."+key+": invalid or unknown semantic constraint");
    }
}
}

std::vector<std::string> validate_primitive_spec(const nlohmann::json& spec) {
    std::vector<std::string> errors;
    auto fail = [&](const std::string& path, const std::string& message) {
        errors.push_back(path + ": " + message);
    };
    if (!spec.is_object()) return {"spec: must be an object"};
    static const std::set<std::string> fields={"id","version","author","summary","lang","cost","resident","spec_declared","supports_service","supports_arbitration","environment","operation_protocol","arbitration_protocol","arbitration","resumption","scheduling","node_requirements","compatible","args","inputs","outputs","waits","emits","request_schema","config_schema","result_channels","extensions","execution","entry","assets","dependencies","stream_inputs","stream_outputs"};
    for(const auto& item:spec.items())if(!fields.count(item.key()))fail(item.key(),"unknown declaration field; namespaced descriptive metadata belongs in extensions");
    if(spec.contains("extensions"))validate_extensions(spec["extensions"],"extensions",errors);
    if(spec.contains("execution")) {
        const auto& execution=spec["execution"];
        if(!execution.is_object())fail("execution","must be an object");
        else {
            for(const auto& item:execution.items()) {
                const auto& key=item.key();const auto& value=item.value();bool valid=false;
                if(key=="idempotent")valid=value.is_boolean();
                else if(key=="side_effects") {
                    valid=value.is_array();if(valid)for(const auto& effect:value)if(!effect.is_string() || !primitive_metadata_has_text(effect.get<std::string>()))valid=false;
                } else if(key=="retry")valid=value=="never" || value=="safe";
                else if(key=="cancellation")valid=value=="unsupported" || value=="cooperative" || value=="controller_confirmed";
                if(!valid)fail("execution."+key,"invalid or unknown execution field");
            }
            if(execution.value("retry",nlohmann::json())=="safe" && execution.value("idempotent",nlohmann::json())!=true)
                fail("execution.retry","safe retry requires idempotent=true");
        }
    }

    if (!spec.contains("id") || !spec["id"].is_string()) fail("id", "must be a string");
    else if (auto error = validate_primitive_id(spec["id"].get<std::string>()); !error.empty()) fail("id", error);
    for (const auto* field : {"version", "author"}) {
        if (!spec.contains(field) || !spec[field].is_string() ||
            !primitive_metadata_has_text(spec[field].get<std::string>()))
            fail(field, "is required and must be a non-empty string");
    }
    if (!spec.contains("summary") || !spec["summary"].is_string()) fail("summary", "must be a string (may be empty)");
    if (!spec.contains("lang") || !spec["lang"].is_string() ||
        (spec["lang"] != "cpp" && spec["lang"] != "python")) fail("lang", "must be cpp or python");
    if (spec.contains("cost") && (!spec["cost"].is_number() || !std::isfinite(spec["cost"].get<double>()) ||
        spec["cost"].get<double>() < 0 || spec["cost"].get<double>() > 1)) fail("cost", "must be a finite number between 0 and 1");
    for (const auto* field : {"resident", "spec_declared", "supports_service", "supports_arbitration"})
        if (spec.contains(field) && !spec[field].is_boolean()) fail(field, "must be a boolean");
    if (spec.contains("resumption")) {
        const auto& r=spec["resumption"];
        if(!r.is_object())errors.push_back("resumption: must be an object");
        else {
            for(const auto& item:r.items())if(item.key()!="checkpoint_version" && item.key()!="restartable")errors.push_back("resumption: unknown field "+item.key());
            if(r.contains("checkpoint_version") && (!r["checkpoint_version"].is_string() || r["checkpoint_version"].get<std::string>().empty()))errors.push_back("resumption.checkpoint_version: must be a nonempty string");
            if(r.contains("restartable") && !r["restartable"].is_boolean())errors.push_back("resumption.restartable: must be boolean");
        }
    }
    if(spec.contains("arbitration") && !spec["arbitration"].is_object())errors.push_back("arbitration: must be an object");
    for (const auto* field : {"environment", "operation_protocol", "arbitration_protocol"})
        if (spec.contains(field) && !spec[field].is_string()) fail(field, "must be a string");
    if (spec.contains("node_requirements") && !spec["node_requirements"].is_object()) fail("node_requirements", "must be an object");
    if (spec.contains("scheduling")) {
        const auto scheduling_errors = validate_scheduling_contract(spec["scheduling"]);
        errors.insert(errors.end(), scheduling_errors.begin(), scheduling_errors.end());
    }
    if (spec.contains("compatible")) {
        try { (void)robot_models_from_json(spec["compatible"]); }
        catch (const std::exception& error) { fail("compatible", error.what()); }
    }
    static const std::set<std::string> types = {"any", "string", "int", "integer", "float", "number", "bool", "boolean", "array", "list", "object", "dict"};
    static const std::regex arg_name("[A-Za-z_][A-Za-z0-9_]*"), port_name("[A-Za-z0-9_]+");
    for (const auto* field : {"args", "inputs", "outputs", "waits", "emits"}) {
        if (!spec.contains(field) || !spec[field].is_array()) { fail(field, "is required and must be an array"); continue; }
        std::set<std::string> names;
        size_t i = 0;
        for (const auto& entry : spec[field]) {
            const auto path = std::string(field) + "[" + std::to_string(i++) + "]";
            if (!entry.is_object()) { fail(path, "must be an object"); continue; }
            const bool arg = std::string(field) == "args";
            if(std::string(field)=="args" || std::string(field)=="inputs" || std::string(field)=="outputs") {
                auto allowed=std::set<std::string>{"name","type","summary","required","extensions"};
                if(arg){allowed.insert("default");allowed.insert("enum");}
                else{allowed.insert("method");allowed.insert("semantic");}
                for(const auto& item:entry.items())if(!allowed.count(item.key()))fail(path+"."+item.key(),"unknown declaration field");
                if(entry.contains("extensions"))validate_extensions(entry["extensions"],path+".extensions",errors);
                if(!arg && entry.contains("semantic"))validate_semantic(entry["semantic"],path+".semantic",errors);
            }

            const bool signal = std::string(field) == "waits" || std::string(field) == "emits";
            if (!entry.contains("name") || !entry["name"].is_string() ||
                (!(signal && entry["name"] == "*") &&
                 !std::regex_match(entry["name"].get<std::string>(), arg ? arg_name : port_name)))
                fail(path + ".name", "must be a non-empty ASCII identifier (ports/signals may start with a digit)");
            else if (!names.insert(entry["name"].get<std::string>()).second) fail(path + ".name", "duplicate name");
            if (entry.contains("summary") && !entry["summary"].is_string()) fail(path + ".summary", "must be a string");
            if (entry.contains("required") && !entry["required"].is_boolean()) fail(path + ".required", "must be a boolean");
            if (arg) {
                const auto type = entry.value("type", nlohmann::json("any"));
                if (!type.is_string() || !types.count(type.get<std::string>())) fail(path + ".type", "unknown argument type");
                else if (entry.contains("default") && !entry["default"].is_null() &&
                         !json_matches_arg_type(entry["default"], arg_type_from_string(type.get<std::string>())))
                    fail(path + ".default", "argument default type mismatch");
                if (entry.contains("enum") && !entry["enum"].is_array()) fail(path + ".enum", "must be an array");
            } else if (std::string(field) == "inputs" || std::string(field) == "outputs") {
                if (!entry.contains("type") || !entry["type"].is_string() ||
                    !primitive_metadata_has_text(entry["type"].get_ref<const std::string&>()))
                    fail(path + ".type", "is required and must be a non-empty string");
                const auto method = entry.value("method", nlohmann::json("stream"));
                if (method != "stream" && method != "rpc") fail(path + ".method", "must be stream or rpc");
            }
        }
    }
    if (spec.contains("config_schema")) {
        try {
            const auto& schema=spec["config_schema"];
            validate_request_schema(schema,"config_schema");
            if(schema.value("type",std::string())!="object")fail("config_schema.type","must be object");
            if(spec.contains("args") && spec["args"].is_array())for(const auto& arg:spec["args"])
                if(arg.is_object() && arg.value("name",nlohmann::json())=="config")
                    fail("config_schema","config is reserved; do not also declare it in args");
            if(spec.contains("request_schema") && spec["request_schema"].is_object() &&
               spec["request_schema"].contains("properties") && spec["request_schema"]["properties"].is_object() &&
               spec["request_schema"]["properties"].contains("config"))
                fail("config_schema","config conflicts with request_schema");
        } catch(const std::exception& e) { errors.push_back(e.what()); }
    }
    if (spec.contains("request_schema")) {
        try {
            const auto& schema=spec["request_schema"];
            validate_request_schema(schema);
            if(schema.value("type",std::string())!="object")fail("request_schema.type","must be object");
            const auto properties=schema.value("properties",nlohmann::json::object());
            static const std::regex public_name("[A-Za-z_][A-Za-z0-9_]*");
            for(const auto& item:properties.items()) {
                const auto& name=item.key();
                if(!std::regex_match(name,public_name) || name.rfind("__",0)==0 || name=="channel" || name=="profile")
                    fail("request_schema.properties."+name,"must be a public ASCII identifier");
                if(spec.contains("args") && spec["args"].is_array())for(const auto& arg:spec["args"])
                    if(arg.is_object() && arg.contains("name") && arg["name"]==name)
                        fail("request_schema.properties."+name,"conflicts with initialization argument");
            }
        } catch(const std::exception& e) { errors.push_back(e.what()); }
    }
    if (spec.contains("result_channels")) {
        if (!spec["result_channels"].is_array()) fail("result_channels", "must be an array");
        else {
            std::set<std::string> names;
            static const std::regex channel_name("[A-Za-z_][A-Za-z0-9_]*");
            static const std::set<std::string> channel_types = {
                "any", "string", "int", "integer", "float", "number", "bool", "boolean",
                "array", "list", "object", "dict", "null"
            };
            size_t i = 0;
            for (const auto& channel : spec["result_channels"]) {
                const auto path = "result_channels[" + std::to_string(i++) + "]";
                if (!channel.is_object()) { fail(path, "must be an object"); continue; }
                if (!channel.contains("name") || !channel["name"].is_string() ||
                    !std::regex_match(channel["name"].get<std::string>(), channel_name))
                    fail(path + ".name", "must be an ASCII identifier");
                else if (!names.insert(channel["name"].get<std::string>()).second)
                    fail(path + ".name", "duplicate name");
                if (channel.contains("type") && (!channel["type"].is_string() ||
                    !channel_types.count(channel["type"].get<std::string>())))
                    fail(path + ".type", "unknown result channel type");
                static const std::set<std::string> channel_fields={"name","type","summary","required","schema","extensions"};
                for(const auto& item:channel.items())if(!channel_fields.count(item.key()))fail(path+"."+item.key(),"unknown result field");
                if(channel.contains("extensions"))validate_extensions(channel["extensions"],path+".extensions",errors);
                if(channel.contains("schema"))try {
                    validate_request_schema(channel["schema"],path+".schema");
                    const auto type=channel.value("type",std::string("any"));
                    const auto nested=channel["schema"].value("type",std::string("any"));
                    const auto canonical=[](std::string value){if(value=="int")return std::string("integer");if(value=="float")return std::string("number");if(value=="bool")return std::string("boolean");if(value=="list")return std::string("array");if(value=="dict")return std::string("object");return value;};
                    if(type!="any" && canonical(type)!=canonical(nested))fail(path+".schema","schema type conflicts with channel type");
                } catch(const std::exception& e){errors.push_back(e.what());}
                if (channel.contains("summary") && !channel["summary"].is_string())
                    fail(path + ".summary", "must be a string");
                if (channel.contains("required") && !channel["required"].is_boolean())
                    fail(path + ".required", "must be a boolean");
            }
        }
    }
    return errors;
}

void require_valid_primitive_spec(const nlohmann::json& spec) {
    auto errors = validate_primitive_spec(spec);
    if (errors.empty()) return;
    std::string message = "Primitive spec validation failed";
    for (const auto& error : errors) message += "\n  " + error;
    throw std::runtime_error(message);
}

std::string arg_type_to_string(ArgType t) {
    switch (t) {
        case ArgType::String: return "string";
        case ArgType::Int:    return "int";
        case ArgType::Float:  return "float";
        case ArgType::Bool:   return "bool";
        case ArgType::Array:  return "array";
        case ArgType::Object: return "object";
        case ArgType::Any:    break;
    }
    return "any";
}

ArgType arg_type_from_string(const std::string& s) {
    if (s == "string") return ArgType::String;
    if (s == "int" || s == "integer")    return ArgType::Int;
    if (s == "float" || s == "number") return ArgType::Float;
    if (s == "bool" || s == "boolean") return ArgType::Bool;
    if (s == "array" || s == "list")   return ArgType::Array;
    if (s == "object" || s == "dict")  return ArgType::Object;
    // Legacy/stub parsing stays tolerant. Public SDK declarations are validated
    // by validate_primitive_spec before reaching this conversion.
    return ArgType::Any;
}

bool json_matches_arg_type(const nlohmann::json& v, ArgType t) {
    switch (t) {
        case ArgType::Any:    return true;
        case ArgType::String: return v.is_string();
        case ArgType::Int:    return v.is_number_integer();
        // JSON's 1 and 1.0 cannot be distinguished, so Float has to accept the integer number.
        // Otherwise, `rate: 20`, the most natural way to write, is to be misled.
        case ArgType::Float:  return v.is_number();
        case ArgType::Bool:   return v.is_boolean();
        case ArgType::Array:  return v.is_array();
        case ArgType::Object: return v.is_object();
    }
    return true;
}

// -----------------------------------------------------------------------------
// ArgSpec
// -----------------------------------------------------------------------------
nlohmann::json ArgSpec::to_json() const {
    nlohmann::json j;
    j["name"] = name;
    j["type"] = arg_type_to_string(type);
    j["required"] = required;
    if (!summary.empty()) j["summary"] = summary;
    if (!default_value.is_null()) j["default"] = default_value;
    if (!enum_values.empty()) j["enum"] = enum_values;
    if (!extensions.is_null()) j["extensions"] = extensions;
    return j;
}

ArgSpec ArgSpec::from_json(const nlohmann::json& j) {
    ArgSpec a;
    a.name = j.value("name", "");
    a.type = arg_type_from_string(j.value("type", "any"));
    a.required = j.value("required", false);
    a.summary = j.value("summary", "");
    if (j.contains("default")) a.default_value = j["default"];
    if (j.contains("enum") && j["enum"].is_array()) {
        for (const auto& e : j["enum"]) {
            if (e.is_string()) a.enum_values.push_back(e.get<std::string>());
            else a.enum_values.push_back(e.dump());
        }
    }
    if (j.contains("extensions")) a.extensions = j["extensions"];
    return a;
}

// -----------------------------------------------------------------------------
// PortSpec
// -----------------------------------------------------------------------------
nlohmann::json PortSpec::to_json() const {
    nlohmann::json j;
    j["name"] = name;
    if (!summary.empty()) j["summary"] = summary;
    j["required"] = required;
    if (!type.empty()) j["type"] = type;
    // Method default stream, written only in a visible statement rpc to avoid contamination of existing spec diff.
    if (!method.empty() && method != "stream") j["method"] = method;
    if (!extensions.is_null()) j["extensions"] = extensions;
    if (!semantic.is_null()) j["semantic"] = semantic;
    return j;
}

PortSpec PortSpec::from_json(const nlohmann::json& j) {
    PortSpec p;
    p.name = j.value("name", "");
    p.summary = j.value("summary", "");
    p.required = j.value("required", true);
    p.type = j.value("type", "");
    p.method = j.value("method", "stream");  // default stream, compatible with undeclared old spec
    if (j.contains("extensions")) p.extensions = j["extensions"];
    if (j.contains("semantic")) p.semantic = j["semantic"];
    return p;
}

// -----------------------------------------------------------------------------
// PrimitiveSpec
// -----------------------------------------------------------------------------
nlohmann::json PrimitiveSpec::to_json() const {
    nlohmann::json j;
    j["id"] = id;
    j["summary"] = summary;
    j["lang"] = lang;
    j["cost"] = cost;
    j["resident"] = resident;
    if (!arbitration.is_null()) j["arbitration"] = arbitration;
    if (!resumption.is_null()) j["resumption"] = resumption;
    if (!scheduling.is_null()) j["scheduling"] = scheduling;
    if (supports_arbitration) j["supports_arbitration"] = true;
    if (!arbitration_protocol.empty()) j["arbitration_protocol"] = arbitration_protocol;
    if (supports_service) j["supports_service"] = true;
    if (!operation_protocol.empty()) j["operation_protocol"] = operation_protocol;
    j["spec_declared"] = spec_declared;
    if (!environment.empty()) j["environment"] = environment;  // Named environments
    if (!version.empty()) j["version"] = version;   // Optional metadata, non-empty output
    if (!author.empty())  j["author"]  = author;

    nlohmann::json ja = nlohmann::json::array();
    for (const auto& a : args) ja.push_back(a.to_json());
    j["args"] = ja;

    nlohmann::json ji = nlohmann::json::array();
    for (const auto& p : inputs) ji.push_back(p.to_json());
    j["inputs"] = ji;

    nlohmann::json jo = nlohmann::json::array();
    for (const auto& p : outputs) jo.push_back(p.to_json());
    j["outputs"] = jo;
    if (!result_channels.is_null()) j["result_channels"] = result_channels;
    if (!request_schema.is_null()) j["request_schema"] = request_schema;
    if (!config_schema.is_null()) j["config_schema"] = config_schema;
    j["waits"] = waits;
    j["emits"] = emits;

    if (!node_requirements.empty()) {
        nlohmann::json jr = nlohmann::json::object();
        for (const auto& [k, v] : node_requirements) jr[k] = v;
        j["node_requirements"] = jr;
    }
    if (!compatible.empty()) j["compatible"] = robot_models_to_json(compatible);
    if (!extensions.is_null()) j["extensions"] = extensions;
    if (!execution.is_null()) j["execution"] = execution;
    return j;
}

PrimitiveSpec PrimitiveSpec::from_json(const nlohmann::json& j) {
    PrimitiveSpec s;
    s.id = j.value("id", "");
    s.summary = j.value("summary", "");
    s.lang = j.value("lang", "cpp");
    s.cost = j.value("cost", 0.5);
    s.resident = j.value("resident", false);
    s.arbitration = j.value("arbitration", nlohmann::json());
    s.resumption = j.value("resumption", nlohmann::json());
    if (j.contains("scheduling")) {
        (void)SchedulingContract::from_json(j["scheduling"]);
        s.scheduling = j["scheduling"];
    }
    s.supports_arbitration = j.value("supports_arbitration", false);
    s.arbitration_protocol = j.value("arbitration_protocol", "");
    s.supports_service = j.value("supports_service", false);
    s.environment = j.value("environment", "");  // Name Environment, empty = default
    s.version = j.value("version", "");           // optional metadata, default
    s.author  = j.value("author", "");
    s.operation_protocol = j.value("operation_protocol", "");

    // spec_declared default is true: to come here is to show that there is a text of a declaration.
    // stub() is the only place to produce false.
    s.spec_declared = j.value("spec_declared", true);

    if (j.contains("args") && j["args"].is_array())
        for (const auto& a : j["args"]) s.args.push_back(ArgSpec::from_json(a));
    if (j.contains("inputs") && j["inputs"].is_array())
        for (const auto& p : j["inputs"]) s.inputs.push_back(PortSpec::from_json(p));
    if (j.contains("outputs") && j["outputs"].is_array())
        for (const auto& p : j["outputs"]) s.outputs.push_back(PortSpec::from_json(p));
    if (j.contains("result_channels")) s.result_channels = j["result_channels"];
    if (j.contains("request_schema")) s.request_schema = j["request_schema"];
    if (j.contains("config_schema")) s.config_schema = j["config_schema"];

    if (j.contains("waits") && j["waits"].is_array()) s.waits = j["waits"];
    if (j.contains("emits") && j["emits"].is_array()) s.emits = j["emits"];

    if (j.contains("node_requirements") && j["node_requirements"].is_object()) {
        for (auto& [k, v] : j["node_requirements"].items()) {
            s.node_requirements[k] = v.is_string() ? v.get<std::string>() : v.dump();
        }
    }
    if (j.contains("compatible")) s.compatible = robot_models_from_json(j["compatible"]);
    if (j.contains("extensions")) s.extensions = j["extensions"];
    if (j.contains("execution")) s.execution = j["execution"];
    return s;
}

void validate_primitive_lock(const PrimitiveSpec& spec, const nlohmann::json& required) {
    if(!required.is_object() || !required.contains("version") || !required["version"].is_string() ||
       required.size()>(required.contains("contract")?2:1))throw std::invalid_argument("requires must contain an exact version and optional contract");
    if(spec.version!=required["version"].get<std::string>())throw std::invalid_argument("primitive-version-mismatch");
    if(required.contains("contract")) {
        require_valid_primitive_spec(required["contract"]);
        auto expected=PrimitiveSpec::from_json(required["contract"]).to_json(), actual=spec.to_json();
        for(const auto* key:{"spec_declared","environment"}){expected.erase(key);actual.erase(key);}
        if(expected!=actual)throw std::invalid_argument("primitive-contract-mismatch");
    }
}

PrimitiveSpec PrimitiveSpec::stub(const std::string& id, const std::string& lang) {
    PrimitiveSpec s;
    s.id = id;
    s.lang = lang;
    s.spec_declared = false;
    return s;
}

const ArgSpec* PrimitiveSpec::find_arg(const std::string& n) const {
    for (const auto& a : args) if (a.name == n) return &a;
    return nullptr;
}

const PortSpec* PrimitiveSpec::find_input(const std::string& n) const {
    for (const auto& p : inputs) if (p.name == n) return &p;
    return nullptr;
}

const PortSpec* PrimitiveSpec::find_output(const std::string& n) const {
    for (const auto& p : outputs) if (p.name == n) return &p;
    return nullptr;
}

nlohmann::json normalize_primitive_request(const PrimitiveSpec& spec, const nlohmann::json& payload,
                                         bool finite, bool bindings) {
    if(spec.request_schema.is_null()) {
        auto request=payload;
        if(finite && !spec.config_schema.is_null() && request.is_object())request.erase("config");
        return request;
    }
    contract_need(payload.is_object(),"request","must be an object");
    auto request=payload;
    if(finite)for(const auto& item:payload.items())
        if((item.key()=="config" && !spec.config_schema.is_null()) || spec.find_arg(item.key()) || item.key().rfind("__",0)==0 || item.key()=="channel" || item.key()=="profile")request.erase(item.key());
    return normalize_request_value(request,spec.request_schema,"request",bindings);
}

std::string validate_result_channels(const PrimitiveSpec& spec, const nlohmann::json& data) {
    if (spec.result_channels.is_null()) return {};
    if (!data.is_object()) return "successful result must be an object with declared result_channels";
    std::set<std::string> declared;
    for (const auto& channel : spec.result_channels) {
        const auto name = channel.at("name").get<std::string>();
        declared.insert(name);
        if (channel.value("required", true) && !data.contains(name))
            return "missing required result channel '" + name + "'";
    }
    for (const auto& item : data.items())
        if (!declared.count(item.key())) return "undeclared result channel '" + item.key() + "'";
    auto matches = [](const nlohmann::json& value, const std::string& type) {
        if (type == "any") return true;
        if (type == "string") return value.is_string();
        if (type == "int" || type == "integer") return value.is_number_integer();
        if (type == "float" || type == "number") return value.is_number();
        if (type == "bool" || type == "boolean") return value.is_boolean();
        if (type == "array" || type == "list") return value.is_array();
        if (type == "object" || type == "dict") return value.is_object();
        if (type == "null") return value.is_null();
        return false;
    };
    for (const auto& channel : spec.result_channels) {
        const auto name = channel.at("name").get<std::string>();
        if (!data.contains(name)) continue;
        const auto type = channel.value("type", std::string("any"));
        if (!matches(data.at(name), type))
            return "result channel '" + name + "' does not match type '" + type + "'";
        if (channel.contains("schema")) {
            try { (void)normalize_request_value(data.at(name),channel["schema"],"result."+name,false,false); }
            catch(const std::exception& e) {return e.what();}
        }
    }
    return {};
}

}  // namespace r2r::core
