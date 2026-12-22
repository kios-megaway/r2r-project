#include "cli_i18n.hpp"
// CLI scaffolds share draft validation, safe publication and project registration.
#include "cli_scaffold.hpp"
#include "cli_files.hpp"
#include "cli_project.hpp"
#include <yaml-cpp/yaml.h>

#include "r2r/core/config_loader.hpp"
#include "r2r/core/msg_types.hpp"
#include "r2r/core/primitive_catalog.hpp"
#include "r2r/core/primitive_spec.hpp"
#include "r2r/collab/task_control.hpp"
#include "r2r/collab/task_arbitration.hpp"
#include "r2r/collab/task_composition.hpp"
#include "r2r/collab/task_data.hpp"
#include "r2r/core/request_contract.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <unistd.h>

namespace fs = std::filesystem;

namespace r2r::scaffold {

const std::vector<std::string> kArgTypes = {
    "string", "int", "float", "bool", "array", "object", "any"};

// ---------------------------------------------------------------------------
// Name and Validation
// ---------------------------------------------------------------------------
std::string id_to_module(const std::string& id) {
    std::string m = id;
    std::replace(m.begin(), m.end(), '.', '_');
    return m;
}

std::string validate_id(const std::string& full_id) {
    return r2r::core::validate_primitive_id(full_id);
}

std::string prepare_primitive_identity(PrimitiveDraft& d) {
    if (auto error = validate_id(d.id); !error.empty()) return error;
    if (d.editing_spec) return {};  // Existing display names remain valid during spec editing.
    if (!r2r::core::primitive_metadata_has_text(d.author))
        return r2r::cli::tr("author 必填，请用 --author acme 指定作者标识");
    for (unsigned char c : d.author) {
        if (c < 0x20 || c == 0x7f)
            return r2r::cli::tr("author 不能包含换行、制表符或控制字符");
    }
    const auto suffix = d.id.find("__");
    if (d.official) {
        if (suffix != std::string::npos)
            return r2r::cli::tr("--official 只能用于不带 __作者 后缀的 ID");
        return {};
    }
    for (unsigned char c : d.author) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
            return r2r::cli::tr("author 作为 ID 作者标识只能含 ASCII 字母和数字（如 acme、alice2026）；"
                   "请显式使用 --author acme，不能含空格、中文、下划线或连字符");
    }
    if (suffix != std::string::npos) {
        if (d.id.substr(suffix + 2) != d.author)
            return r2r::cli::tr("ID 的作者后缀与 author 不一致（区分大小写），请统一 ID 与 --author");
    } else {
        d.id += "__" + d.author;
    }
    return {};
}

void fill_default_metadata(PrimitiveDraft& d) {
    if (d.version.empty()) d.version = "0.1.0";
    if (!d.author.empty()) return;
    if (!d.editing_spec && !d.official && validate_id(d.id).empty()) {
        const auto suffix = d.id.find("__");
        if (suffix != std::string::npos) {
            d.author = d.id.substr(suffix + 2);
            return;
        }
    }
    if (FILE* fp = popen("git config user.name 2>/dev/null", "r")) {
        char buf[256] = {0};
        std::string author;
        while (std::fgets(buf, sizeof buf, fp)) author += buf;
        // Remove only Git's output terminator; preserve invalid characters for validation.
        if (!author.empty() && author.back() == '\n') author.pop_back();
        d.author = author;
        pclose(fp);
    }
    if (d.author.empty()) if (const char* u = std::getenv("USER")) d.author = u;
}

namespace {
nlohmann::json literal_value(const std::string& value) {
    auto parsed = nlohmann::json::parse(value, nullptr, false);
    if (!parsed.is_discarded()) return parsed;
    const auto python = find_python();
    if (python.empty()) throw std::invalid_argument("default must be JSON when Python is unavailable");
    r2r::cli::TempDirectory temp;
    const auto rc = r2r::cli::run_process({python,"-c",
        "import ast,json,sys; print(json.dumps(ast.literal_eval(sys.argv[1]),allow_nan=False))",value},
        temp.path/"stdout",temp.path/"stderr");
    if (rc != 0) throw std::invalid_argument("default must be a JSON or Python literal: " + value);
    return nlohmann::json::parse(r2r::cli::read_text(temp.path/"stdout"));
}
}

nlohmann::json argument_default(const ArgDraft& arg) {
    const auto& value = arg.default_literal;
    if (arg.type == "string") {
        if (value.size() >= 2 && (value.front() == '\'' || value.front() == '"') && value.back() == value.front()) {
            auto parsed = literal_value(value);
            if (!parsed.is_string()) throw std::invalid_argument("string default expected");
            return parsed;
        }
        return value;
    }
    if (arg.type == "bool") {
        std::string lower = value;
        std::transform(lower.begin(),lower.end(),lower.begin(),[](unsigned char c){return std::tolower(c);});
        if (lower == "true" || lower == "1" || lower == "yes") return true;
        if (lower.empty() || lower == "false" || lower == "0" || lower == "no") return false;
        throw std::invalid_argument("invalid boolean default: " + value);
    }
    if (arg.type == "int" || arg.type == "float") {
        if (value.empty()) return arg.type == "int" ? nlohmann::json(0) : nlohmann::json(0.0);
        size_t used = 0;
        if (arg.type == "int") {
            auto number = std::stoll(value,&used);
            if (used != value.size()) throw std::invalid_argument("invalid integer default: " + value);
            return number;
        }
        auto number = std::stod(value,&used);
        if (used != value.size() || !std::isfinite(number)) throw std::invalid_argument("invalid finite float default: " + value);
        return number;
    }
    if (value.empty()) {
        if (arg.type == "array") return nlohmann::json::array();
        if (arg.type == "object") return nlohmann::json::object();
        return nullptr;
    }
    auto parsed = literal_value(value);
    if ((arg.type == "array" && !parsed.is_array()) || (arg.type == "object" && !parsed.is_object()))
        throw std::invalid_argument("default type does not match " + arg.type);
    return parsed;
}

nlohmann::json scaffold_json(const std::string& value) {
    auto text=value;
    if(!text.empty() && text.front()=='@') text=r2r::cli::read_text(text.substr(1));
    if(text.size()>1024*1024)throw std::invalid_argument("scaffold JSON exceeds 1 MiB");
    return nlohmann::json::parse(text);
}

void select_primitive_kind(PrimitiveDraft& d,const std::string& kind) {
    if(kind!="auto" && kind!="execute" && kind!="handler" && kind!="stream" && kind!="arbiter" && kind!="model-arbiter" && kind!="replica-stage")
        throw std::invalid_argument("--kind must be auto|execute|handler|stream|arbiter|model-arbiter|replica-stage");
    if(d.kind=="replica-stage" && kind!="replica-stage") {
        d.interface_spec.erase("scheduling");
        d.interface_spec.erase("execution");
        d.interface_spec.erase("request_schema");
    }
    d.kind=kind;
    d.resident=kind=="stream";
    d.task_service=false;
    d.operation_protocol.clear();
    d.interface_spec.erase("arbitration_protocol");
    if(kind=="replica-stage") {
        if(d.inputs.empty())d.inputs.push_back(PortDraft{"frames", "", "r2r_msgs/msg/Json"});
        if(d.outputs.empty())d.outputs.push_back(PortDraft{"results", "", "r2r_msgs/msg/Json"});
        d.interface_spec["execution"]={{"side_effects",nlohmann::json::array()}};
        d.interface_spec["request_schema"]={{"type","object"},{"properties",{{"count",{{"type","integer"},{"minimum",1},{"default",1}}}}}};
        d.interface_spec["scheduling"]={{"replica_safe",true},{"ram_mb",1},{"min_replicas",1},{"max_replicas",3},
            {"stream",{{"input_mode","partitioned"},{"output_mode","ordered"},
                {"partition_key","json.sample_id"},{"queue_capacity",24},{"frame_timeout_ms",30000}}}};
    }
    if(kind=="arbiter" || kind=="model-arbiter")
        d.interface_spec["arbitration_protocol"]="r2r.arbitration.v2";
    if(kind=="model-arbiter" && std::none_of(d.args.begin(),d.args.end(),[](const auto& a){return a.name=="model";})) {
        ArgDraft model;model.name="model";model.type="object";model.required=true;
        model.summary=r2r::cli::tr("模型连接、预算和流式输出配置");d.args.push_back(model);
    }
}

nlohmann::json primitive_manifest(const PrimitiveDraft& d, const std::string& lang) {
    using Json = nlohmann::json;
    Json spec={{"id",d.id},{"lang",lang},{"version",d.version},{"author",d.author},
        {"summary",d.summary.empty()?d.id:d.summary},{"cost",d.cost},
        {"args",Json::array()},{"inputs",Json::array()},{"outputs",Json::array()},
        {"waits",Json::array()},{"emits",Json::array()}};
    for (const auto& arg : d.args) {
        Json row={{"name",arg.name},{"type",arg.type},{"default",argument_default(arg)}};
        if(arg.required)row["required"]=true;
        if(!arg.summary.empty())row["summary"]=arg.summary;
        if(!arg.extensions.is_null())row["extensions"]=arg.extensions;
        if (!arg.enum_values.empty()) {
            row["enum"]=Json::array();
            for (const auto& value : arg.enum_values) { auto item=arg;item.default_literal=value;row["enum"].push_back(argument_default(item)); }
        }
        spec["args"].push_back(row);
    }
    auto ports=[&](const char* key,const auto& values,bool input) {
        for(const auto& port:values) {
            Json row={{"name",port.name},{"type",r2r::core::normalize_type_name(port.data_type.empty()?"bytes":port.data_type).full}};
            if(port.method=="rpc")row["method"]="rpc";
            if(input && !port.required)row["required"]=false;
            if(!port.summary.empty())row["summary"]=port.summary;
            if(!port.semantic.is_null())row["semantic"]=port.semantic;
            if(!port.extensions.is_null())row["extensions"]=port.extensions;
            spec[key].push_back(row);
        }
    };
    ports("inputs",d.inputs,true);ports("outputs",d.outputs,false);
    for(const auto& signal:d.waits) {
        Json row={{"name",signal.name}};if(!signal.summary.empty())row["summary"]=signal.summary;spec["waits"].push_back(row);
    }
    for(const auto& signal:d.emits) {
        Json row={{"name",signal.name}};if(!signal.summary.empty())row["summary"]=signal.summary;spec["emits"].push_back(row);
    }
    if(d.resident)spec["resident"]=true;
    if(!d.operation_protocol.empty())spec["operation_protocol"]=d.operation_protocol;
    if(!d.compatible.empty()) {
        spec["compatible"]=Json::array();
        for(const auto& item:d.compatible) {
            spec["compatible"].push_back(r2r::core::RobotModel::from_json(item).to_json());
        }
    }
    if(!d.node_requirements.empty())spec["node_requirements"]=d.node_requirements;
    for(auto it=d.interface_spec.begin();it!=d.interface_spec.end();++it)spec[it.key()]=it.value();
    if(d.task_service) {
        if(!spec.contains("config_schema"))spec["config_schema"]={{"type","object"},{"additionalProperties",false},{"properties",{{"weights",{{"type","string"},{"default",""}}}}}};
        if(!spec.contains("request_schema"))spec["request_schema"]={{"type","object"},{"additionalProperties",false},{"properties",{{"prompt",{{"type","string"},{"default",""}}}}}};
        if(!spec.contains("result_channels"))spec["result_channels"]=Json::array({{{"name","answer"},{"type","string"}}});
    }
    return spec;
}

std::vector<std::string> validate_draft(const PrimitiveDraft& d) {
    std::vector<std::string> errs;
    auto identity = d;
    if (auto error = prepare_primitive_identity(identity); !error.empty()) errs.push_back(error);
    if(d.kind=="replica-stage") {
        if(d.inputs.size()!=1 || d.outputs.size()!=1 || d.inputs.front().method=="rpc" || d.outputs.front().method=="rpc" ||
           r2r::core::normalize_type_name(d.inputs.front().data_type).full!="r2r_msgs/msg/Json" ||
           r2r::core::normalize_type_name(d.outputs.front().data_type).full!="r2r_msgs/msg/Json")
            errs.push_back("replica-stage template requires one Json Stream input and one Json Stream output; extend the generated contract for multiple ports");
    }
    if(d.monitor && d.kind!="arbiter" && d.kind!="model-arbiter")
        errs.push_back("--monitor requires --kind arbiter or model-arbiter");
    if ((d.kind=="arbiter" || d.kind=="model-arbiter") &&
        (d.resident || d.task_service || !d.operation_protocol.empty()))
        errs.push_back(r2r::cli::tr("仲裁模板与持续执行/操作模板互斥"));
    if((d.kind=="execute" || d.kind=="stream") && d.interface_spec.contains("request_schema") && !d.editing_spec)
        errs.push_back("request_schema requires a serve() template; use --kind handler or --service");
    if(d.kind=="handler" && d.resident)errs.push_back(r2r::cli::tr("handler 与 resident 互斥"));
    if ((d.kind=="handler" || d.task_service || d.interface_spec.contains("request_schema")) &&
        (std::any_of(d.inputs.begin(),d.inputs.end(),[](const auto& p){return p.method=="rpc";}) ||
         std::any_of(d.outputs.begin(),d.outputs.end(),[](const auto& p){return p.method=="rpc";})))
        errs.push_back(r2r::cli::tr("请求模板使用 request/result 与 Stream；Blob 返回使用 execute 模板"));
    if (!d.operation_protocol.empty() && !d.editing_spec) {
        if (d.operation_protocol != "r2r.operation.v1" || (!d.resident && !d.task_service))
            errs.push_back(r2r::cli::tr("常驻操作模板要求 resident 与 r2r.operation.v1"));
        if (!d.task_service && (!d.waits.empty() || !d.emits.empty()))
            errs.push_back(r2r::cli::tr("操作模板通过请求/结果推进，不生成 wait/emit 信号；请在 task operations.steps 配置顺序"));
        for (const auto& port : d.inputs) if (port.method == "rpc")
            errs.push_back(r2r::cli::tr("操作模板只支持 Stream 输入；每次请求的结果不是 execute() Blob 返回值"));
        for (const auto& port : d.outputs) if (port.method == "rpc")
            errs.push_back(r2r::cli::tr("操作模板只支持 Stream 输出；请用 ops.complete(data=...) 返回小型业务结果"));
        for (const auto& arg : d.args) if (arg.name == "channel")
            errs.push_back(r2r::cli::tr("操作模板的 channel 由运行时注入，不作为业务参数声明"));
    }

    // version/author is required to fill (operating execute_wrapper is also compulsory and cannot be executed without the primitive).
    if (!r2r::core::primitive_metadata_has_text(d.version))
        errs.push_back(r2r::cli::tr("version 必填（如 --version 0.1.0）"));
    if (!r2r::core::primitive_metadata_has_text(d.author))
        errs.push_back(r2r::cli::tr("author 必填（--author NAME；未配置 git user.name 时无法自动推断）"));

    if (!std::isfinite(d.cost) || d.cost < 0.0 || d.cost > 1.0)
        errs.push_back(r2r::cli::tr("cost 应在 0.0~1.0 之间（当前 ") + std::to_string(d.cost) + "）");

    // Parameters: non-empty, legal identifier, no name
    std::vector<std::string> seen;
    for (const auto& a : d.args) {
        if (a.name.empty()) { errs.push_back(r2r::cli::tr("存在未命名的参数")); continue; }
        if (std::isdigit(static_cast<unsigned char>(a.name[0])))
            errs.push_back(r2r::cli::tr("参数名不能以数字开头: ") + a.name);
        for (char c : a.name)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
                errs.push_back(r2r::cli::tr("参数名含非法字符: ") + a.name);
                break;
            }
        if (std::find(seen.begin(), seen.end(), a.name) != seen.end())
            errs.push_back(r2r::cli::tr("参数名重复: ") + a.name);
        seen.push_back(a.name);

        if (std::find(kArgTypes.begin(), kArgTypes.end(), a.type) == kArgTypes.end())
            errs.push_back(r2r::cli::tr("参数 ") + a.name + r2r::cli::tr(" 的类型非法: ") + a.type);

        try {
            (void)argument_default(a);
            for (const auto& value : a.enum_values) { auto item = a; item.default_literal = value; (void)argument_default(item); }
        } catch (const std::exception& e) { errs.push_back(r2r::cli::tr("参数 ") + a.name + ": " + e.what()); }

        // enum value: values not empty
        for (const auto& ev : a.enum_values)
            if (ev.empty()) errs.push_back(r2r::cli::tr("参数 ") + a.name + r2r::cli::tr(" 的枚举含空值"));
    }

    // Port name / signal name: legal identifier, non-empty, non-replacement.
    auto check_ident_list = [&](const std::vector<std::string>& names,
                                const std::string& what) {
        std::vector<std::string> s2;
        for (const auto& n : names) {
            if (n.empty()) { errs.push_back(what + r2r::cli::tr("存在空名")); continue; }
            for (char c : n)
                if (!((what == r2r::cli::tr("emit 信号") || what == r2r::cli::tr("wait 信号")) && n == "*") &&
                    !std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
                    errs.push_back(what + r2r::cli::tr("名含非法字符: ") + n);
                    break;
                }
            if (std::find(s2.begin(), s2.end(), n) != s2.end())
                errs.push_back(what + r2r::cli::tr("名重复: ") + n);
            s2.push_back(n);
        }
    };
    {
        std::vector<std::string> in_names, out_names, emit_names, wait_names;
        for (const auto& p : d.inputs) in_names.push_back(p.name);
        for (const auto& p : d.outputs) out_names.push_back(p.name);
        for (const auto& s : d.emits) emit_names.push_back(s.name);
        for (const auto& s : d.waits) wait_names.push_back(s.name);
        check_ident_list(in_names, r2r::cli::tr("输入端口"));
        check_ident_list(out_names, r2r::cli::tr("输出端口"));
        check_ident_list(emit_names, r2r::cli::tr("emit 信号"));
        check_ident_list(wait_names, r2r::cli::tr("wait 信号"));
    }

    if(errs.empty()) try {
        auto spec=primitive_manifest(d,"python");
        const auto errors=r2r::core::validate_primitive_spec(spec);
        errs.insert(errs.end(),errors.begin(),errors.end());
    } catch (const std::exception& error) { errs.push_back(error.what()); }
    return errs;
}

// ---------------------------------------------------------------------------
// Generator: Render draft as .py source
// ---------------------------------------------------------------------------
namespace {

// The Python string denomination (for summary, etc.).
std::string py_str(const std::string& s) {
    return nlohmann::json(s).dump();
}

// Render preserved interface contracts as Python literals.
std::string py_json(const nlohmann::json& value) {
    if (value.is_null()) return "None";
    if (value.is_boolean()) return value.get<bool>() ? "True" : "False";
    if (value.is_array() || value.is_object()) {
        std::string out = value.is_array() ? "[" : "{";
        size_t index = 0;
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (index++) out += ", ";
            if (value.is_object()) out += py_str(it.key()) + ": ";
            out += py_json(it.value());
        }
        return out + (value.is_array() ? "]" : "}");
    }
    return value.is_string() ? py_str(value.get<std::string>()) : value.dump();
}

// Convert a declared default to a Python literal, using a neutral value if absent.
std::string default_literal_for(const ArgDraft& a) {
    return py_json(argument_default(a));
}

// Python Numeric Number: ["a", "b"]
std::string py_str_list(const std::vector<std::string>& v) {
    std::string out = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        out += py_str(v[i]);
        if (i + 1 < v.size()) out += ", ";
    }
    out += "]";
    return out;
}

// Render args list block (indent into a spec). Overwrite all keys recognized by ArgSpec: :from_json:
// name / type / default / summary / required / enum。
void render_args(std::ostream& os, const PrimitiveDraft& d) {
    os << "        \"args\": [";
    if (d.args.empty()) { os << "],\n"; return; }
    os << "\n";
    for (size_t i = 0; i < d.args.size(); ++i) {
        const auto& a = d.args[i];
        os << "            {\"name\": " << py_str(a.name)
           << ", \"type\": " << py_str(a.type)
           << ", \"default\": " << default_literal_for(a);
        if (a.required) os << ", \"required\": True";
        if (!a.enum_values.empty()) {
            nlohmann::json values=nlohmann::json::array();
            for(const auto& value:a.enum_values){auto item=a;item.default_literal=value;values.push_back(argument_default(item));}
            os << ", \"enum\": " << py_json(values);
        }
        if (!a.extensions.is_null())os << ", \"extensions\": " << py_json(a.extensions);
        if (!a.summary.empty())
            os << ",\n             \"summary\": " << py_str(a.summary);
        os << "}" << (i + 1 < d.args.size() ? ",\n" : "\n");
    }
    os << "        ],\n";
}

// Rendering port list (inputs/outputs). name/summary/required that covers PortSpec::from_json,
// Add Python worker_stream read data format type. is_input=false does not write required
// (The output port does not make sense, PortSpec comment indicates).
std::string scaffold_port_type(const std::string& t);

void render_ports(std::ostream& os, const std::string& key,
                  const std::vector<PortDraft>& ports, bool is_input) {
    os << "        \"" << key << "\": [";
    if (ports.empty()) { os << "],\n"; return; }
    os << "\n";
    for (size_t i = 0; i < ports.size(); ++i) {
        const auto& p = ports[i];
        os << "            {\"name\": " << py_str(p.name);
        os << ", \"type\": " << py_str(scaffold_port_type(p.data_type));
        // method default stream, written only at rpc (end of blob by port route).
        if (p.method == "rpc") os << ", \"method\": \"rpc\"";
        if (is_input && !p.required) os << ", \"required\": False";
        if (!p.summary.empty()) os << ", \"summary\": " << py_str(p.summary);
        if (!p.semantic.is_null())os << ", \"semantic\": " << py_json(p.semantic);
        if (!p.extensions.is_null())os << ", \"extensions\": " << py_json(p.extensions);
        os << "}" << (i + 1 < ports.size() ? ",\n" : "\n");
    }
    os << "        ],\n";
}

// Render the signal list (emits/waits). The entry {name, summary}-Python base.py reads it and does it.
// emit/wait declaration verification.
void render_signals(std::ostream& os, const std::string& key,
                    const std::vector<SignalDraft>& sigs) {
    os << "        \"" << key << "\": [";
    if (sigs.empty()) { os << "],\n"; return; }
    os << "\n";
    for (size_t i = 0; i < sigs.size(); ++i) {
        const auto& s = sigs[i];
        os << "            {\"name\": " << py_str(s.name);
        if (!s.summary.empty()) os << ", \"summary\": " << py_str(s.summary);
        os << "}" << (i + 1 < sigs.size() ? ",\n" : "\n");
    }
    os << "        ],\n";
}

// Render @r2r.primitive(...) decoration block (from `@r2r.primitive(` to end `)\n`).
// Draw as a stand-alone function: new primitive calls it when generating the whole file, edit primitive only rewrites the decorator
// It's also called at the time of the session -- it's the same bytes of launch, and it avoids the style drift.
void render_decorator(std::ostream& os, const PrimitiveDraft& d) {
    // Decorators. Note: spec does not write id/cost/lang - from SDK 's _normalize_spec
    // name=/cost= returns and repeats create two sources of fact.
    // As long as the port is declared, the stream_outputs/inputs (for data tunnel identification port) is added.
    os << "@r2r.primitive(\n"
       << "    name=" << py_str(d.id) << ",\n"
       << "    cost=" << d.cost << ",\n";
    // Selective metadata: non-empty writing (decoration kwarg, _normalize_spec will be put into the spec version/author).
    if (!d.version.empty()) os << "    version=" << py_str(d.version) << ",\n";
    if (!d.author.empty())  os << "    author="  << py_str(d.author)  << ",\n";
    // Adaptive type: Non-empty writing, list of "Vendor/Product" strings (_normalize_spec set as objects).
    if (!d.compatible.empty()) os << "    compatible=" << py_str_list(d.compatible) << ",\n";
    // stream_outputs/stream_inputs only declares the port of the stream method; the rpc port takes the blob channel,
    // It is not a stream port (or it will be treated as a stream tunnel).
    {
        std::vector<std::string> onames;
        for (const auto& p : d.outputs) if (p.method != "rpc") onames.push_back(p.name);
        if (!onames.empty()) os << "    stream_outputs=" << py_str_list(onames) << ",\n";
        std::vector<std::string> inames;
        for (const auto& p : d.inputs) if (p.method != "rpc") inames.push_back(p.name);
        if (!inames.empty()) os << "    stream_inputs=" << py_str_list(inames) << ",\n";
    }
    os << "    spec={\n";

    os << "        \"summary\": " << py_str(d.summary.empty() ? d.id : d.summary) << ",\n";
    if (d.resident) os << "        \"resident\": True,\n";
    if (!d.operation_protocol.empty()) os << "        \"operation_protocol\": " << py_str(d.operation_protocol) << ",\n";
    // Named Environment (3b): It is not empty. It is an authoritative statement in the primitive and is consistent with the drop-down catalogue (see drop-down logic).
    if (!d.environment.empty()) os << "        \"environment\": " << py_str(d.environment) << ",\n";
    render_args(os, d);

    // inputs/outputs/waits/emits: Four fields are persistent (empty []), in line with the primitive of the current network.
    // Port belt name/type/summary/required; signal belt name/summary (base.py read it for declaration verification).
    render_ports(os, "inputs", d.inputs, /*is_input=*/true);
    render_ports(os, "outputs", d.outputs, /*is_input=*/false);
    render_signals(os, "waits", d.waits);
    render_signals(os, "emits", d.emits);

    if (!d.node_requirements.empty()) {
        os << "        \"node_requirements\": {";
        size_t i = 0;
        for (const auto& [k, v] : d.node_requirements) {
            os << py_str(k) << ": " << py_str(v)
               << (++i < d.node_requirements.size() ? ", " : "");
        }
        os << "},\n";
    }

    if(d.task_service) {
        const auto spec=primitive_manifest(d,"python");
        for(const auto& item:spec.items())
            if((item.key()=="config_schema" || item.key()=="request_schema" || item.key()=="result_channels") && !d.interface_spec.contains(item.key()))
                os << "        " << py_str(item.key()) << ": " << py_json(item.value()) << ",\n";
    }
    for (auto it = d.interface_spec.begin(); it != d.interface_spec.end(); ++it)
        os << "        " << py_str(it.key()) << ": " << py_json(it.value()) << ",\n";
    os << "    }\n"
       << ")\n";
}

}  // namespace

std::string generate_primitive_py(const PrimitiveDraft& draft) {
    auto d = draft;
    if (auto error = prepare_primitive_identity(d); !error.empty()) throw std::invalid_argument(error);
    const std::string cls = id_to_module(d.id);  // Class name = module name = filename stem
    std::ostringstream os;

    const bool simple_handler = d.kind=="handler" || (d.kind!="execute" && !d.resident && d.operation_protocol.empty() && (d.interface_spec.contains("request_schema") || (d.inputs.empty() && d.outputs.empty() && d.waits.empty() && d.emits.empty())));

    std::string description="R2R Primitive: "+d.id+"\n";
    if(!d.summary.empty())description+=r2r::cli::tr("功能: ")+d.summary+"\n";
    if (d.kind == "replica-stage")
        description += r2r::cli::tr("实现 compute() 和副本资源的加载与释放。");
    else
        description+=(d.kind=="arbiter" || d.kind=="model-arbiter")?r2r::cli::tr("填好 arbitrate()；按需实现 monitor()。"):d.task_service?r2r::cli::tr("填好 serve() 和资源生命周期。"):simple_handler?r2r::cli::tr("填好 serve()。"):r2r::cli::tr("填好 execute()。");
    os << py_str(description) << "\n";

    // Import only what the selected template uses.
    if (d.resident || !d.emits.empty()) os << "import time\n";
    const bool typed_output = std::any_of(d.outputs.begin(), d.outputs.end(), [](const auto& port) {
        const auto type = scaffold_port_type(port.data_type);
        return port.method != "rpc" && type != "r2r_msgs/msg/Bytes" && type != "r2r_msgs/msg/Json";
    });
    os << "import r2r\n";
    if (typed_output) os << "from r2r.msg import get_type\n";
    os << "from r2r import R2RPrimitiveBase\n\n";

    render_decorator(os, d);

    // Category definitions
    os << "class " << cls << (d.kind=="model-arbiter" ? "(r2r.Arbitrator):\n" : "(R2RPrimitiveBase):\n")
       << "    " << py_str(d.summary.empty() ? d.id : d.summary) << "\n\n";

    if (d.kind=="replica-stage") {
        const auto input=py_str(d.inputs.at(0).name), output=py_str(d.outputs.at(0).name);
        os << "    def load_compute(self, context):\n"
           << "        # Each compute replica loads its own resources once. Replace with model loading.\n"
           << "        self.model = True\n\n"
           << "    def close_compute(self, context):\n"
           << "        self.model = None\n\n"
           << "    def setup(self):\n"
           << "        self.load_compute({})\n"
           << "        self.output = self.get_output_stream(" << output << ")\n"
           << "        self.completions = self.compute.map(**{" << input << ": self.get_input_stream(" << input << ")})\n\n"
           << "    @r2r.replica_stage(setup='load_compute', teardown='close_compute', inputs=(" << input
           << ",), outputs=(" << output << ",), correlation_key='json.sample_id')\n"
           << "    def compute(self, **sources):\n"
           << "        # Keep this stage independent between frames; replace identity with inference.\n"
           << "        return {" << output << ": sources[" << input << "]}\n\n"
           << "    def serve(self, request, context):\n"
           << "        for _ in range(request.get('count', 1)):\n"
           << "            if context.cancelled():\n"
           << "                return context.result(success=False, message='Cancelled')\n"
           << "            completion = next(self.completions)\n"
           << "            # completion.sources retains the matching original input on the owner.\n"
           << "            # Add owner-only postprocessing here, using sources and results by port name.\n"
           << "            if not self.output.write(completion.results[" << output << "]):\n"
           << "                raise RuntimeError('output stream rejected result')\n"
           << "        return context.result({})\n\n"
           << "    def teardown(self):\n"
           << "        try:\n"
           << "            if getattr(self, 'completions', None) is not None:\n"
           << "                self.completions.close()\n"
           << "        finally:\n"
           << "            self.close_compute({})\n\n"
           << "UserPrimitive = " << cls << "\n";
        return os.str();
    }
    if (d.kind=="model-arbiter") {
        os << "    def arbitrate(self, event, context):\n"
           << "        return super().arbitrate(event, context)\n\n";
        if(d.monitor)os << "    def monitor(self, sample, context):\n"
            << "        if context.cancelled():\n            return None\n"
            << r2r::cli::tr("        # 分析 sample.message；返回 r2r.Detection(key, present, data)。\n")
            << "        raise NotImplementedError('implement observation policy')\n\n";
        os << "UserPrimitive = " << cls << "\n";
        return os.str();
    }
    if (d.kind=="arbiter") {
        os << "    def arbitrate(self, event, context):\n"
           << r2r::cli::tr("        # 从 context 读取可选意图及当前活动；返回 v2 decision。\n")
           << "        raise NotImplementedError('implement arbitration policy')\n\n";
        if(d.monitor)os << "    def monitor(self, sample, context):\n"
            << "        if context.cancelled():\n            return None\n"
            << r2r::cli::tr("        # 分析 sample.message；返回 r2r.Detection(key, present, data)。\n")
            << "        raise NotImplementedError('implement observation policy')\n\n";
        os << "UserPrimitive = " << cls << "\n";
        return os.str();
    }
    if (d.task_service) {
        os << "    def setup(self):\n"
           << r2r::cli::tr("        # 每次普通调用或共享服务启动时执行一次；READY 在此成功后发出。\n")
           << r2r::cli::tr("        # TODO: 通过资源管理器加载模型；初始化参数读取 self.params，配置读取 self.config。\n")
           << "        self.model = None\n\n"
           << "    def serve(self, payload, context):\n"
           << "        request = payload\n"
           << r2r::cli::tr("        # 本次业务输入由 request_schema 校验并补齐默认值。\n")
           << "        if context.cancelled():\n"
           << "            return context.result(success=False, message='Cancelled')\n"
           << r2r::cli::tr("        # TODO: 处理 request，按 result_channels 返回命名结果。\n")
           << r2r::cli::tr("        # 设备动作从 context.device_grants 读取授权；确认停止后返回 context.stopped()。\n")
           << "        raise NotImplementedError('implement model inference')\n\n"
           << "    def teardown(self):\n"
           << r2r::cli::tr("        # TODO: 释放本次 setup 创建的模型；也可能在部分初始化后调用。\n")
           << "        self.model = None\n\n"
           << "UserPrimitive = " << cls << "\n";
        return os.str();
    }
    if (simple_handler) {
        os << "    def serve(self, request, context):\n"
           << "        if context.cancelled():\n"
           << "            return context.result(success=False, message='Cancelled')\n";
        for (const auto& arg : d.args)
            os << "        arg_" << arg.name << " = self.params.get(" << py_str(arg.name) << ", " << default_literal_for(arg) << ")\n";
        os << r2r::cli::tr("        # TODO: 返回业务结果字典；显式失败用 context.result(success=False, message=...)。\n")
           << "        raise NotImplementedError('implement request handler')\n\n"
           << "UserPrimitive = " << cls << "\n";
        return os.str();
    }
    os << "    def execute(self):\n";
    if (d.operation_protocol == "r2r.operation.v1") {
        os << r2r::cli::tr("        # 本次请求经 task.operations 自动进入；无需编写目标入口/channel/控制 Stream。\n")
           << "        resources = None\n"
           << "        try:\n"
           << "            with self.operation_endpoint() as ops:\n"
           << r2r::cli::tr("                # TODO: 在这里加载模型/连接设备。仅初始化一次。\n")
           << r2r::cli::tr("                # 部分初始化失败时，在初始化函数内清理已分配的资源。\n")
           << r2r::cli::tr("                resources = {}  # 替换为真实资源对象\n")
           << r2r::cli::tr("                ops.ready()  # 必须在初始化确实完成后调用\n\n")
           << "                while not r2r.is_cancelled():\n"
           << "                    request = ops.next_request(timeout_ms=100)\n"
           << "                    if request is None:\n"
           << "                        continue\n"
           << "                    if r2r.is_cancelled():\n"
           << "                        ops.fail(request, message=\"cancelled before action\")\n"
           << "                        break\n"
           << "                    goal = request[\"payload\"]\n"
           << r2r::cli::tr("                    # 不要修改 request 的身份字段；需要改目标时先复制 goal。\n");
        for (const auto& arg : d.args)
            os << r2r::cli::tr("                    # 业务参数: self.params.get(") << py_str(arg.name) << ", " << default_literal_for(arg) << ")\n";
        for (const auto& port : d.inputs)
            os << r2r::cli::tr("                    # 传感数据: self.get_input_stream(") << py_str(port.name) << ").read(timeout_ms=100)\n";
        for (const auto& port : d.outputs)
            os << r2r::cli::tr("                    # 数据输出: self.get_output_stream(") << py_str(port.name) << ").write(data_bytes)\n";
        os << r2r::cli::tr("                    # TODO: 执行动作并等待必要的设备反馈，配合 r2r.is_cancelled()。\n")
           << r2r::cli::tr("                    # 完成后调用 ops.complete(request, success=ok, data=result)。\n")
           << r2r::cli::tr("                    # 效果不确定的异常不要伪报失败未执行；退出 with 将报告资源 FAULT。\n")
           << r2r::cli::tr("                    # 未实现骨架明确失败，不能把空操作当成成功：\n")
           << "                    ops.fail(request, message=\"TODO: implement operation\")\n"
           << "        finally:\n"
           << "            if resources is not None:\n"
           << r2r::cli::tr("                # TODO: 在这里释放自己拥有的模型/设备资源。\n")
           << r2r::cli::tr("                # Endpoint 仅负责退订，不替你停止电机或关闭设备。\n")
           << "                pass\n"
           << "        return self.create_result(False, \"resident service stopped; per-operation results are separate\")\n\n"
           << "UserPrimitive = " << cls << "\n";
        return os.str();
    }

    // Take parameters
    if (d.args.empty()) {
        os << r2r::cli::tr("        # 本原语无声明参数。如需读取运行时参数：self.params.get('key', default)\n");
    } else {
        os << r2r::cli::tr("        # 从 self.params 取参数（键名与上面 spec.args 的 name 对应）\n");
        for (const auto& a : d.args)
            os << "        arg_" << a.name << " = self.params.get("
               << py_str(a.name) << ", " << default_literal_for(a) << ")\n";
    }
    os << "\n";

    // Subject: What is actually stated in the draft to give examples (examples of signal signals, examples of port streams).
    // The normal one-time / continuous data model maintains the example of the original port; the operating mode returns separately above.

    // Waiting for a signal upstream (to be declared at spec.waits, base.py will verify).
    // **: waits is a start-up dependencies before ** takes place in a permanent cycle.
    if (!d.waits.empty()) {
        os << r2r::cli::tr("        # 等待上游信号（信号名须在上面 spec.waits 里声明过）\n");
        for (const auto& w : d.waits)
            os << "        # sig = self.wait_signal(" << py_str(w.name)
               << ", timeout_ms=5000)\n";
        os << "\n";
    }

    // resident: The main logic has to be put into the `while not r2r.is_cancelled():` cycle.
    // Otherwise, execute will go to return, worker to recover early, not permanent; it's written as raw `while.
    // True:` will kill worker and not quit. Collaboration cancellation is the only correct formulation (see base.py).
    // . Non-resident language serialized, return.
    // body is the indentation of the main lines: 8+4, which is permanent at multiple levels in the cycle, and 8, which is not permanent.
    const std::string body = d.resident ? "            " : "        ";
    if (d.resident) {
        os << r2r::cli::tr("        # 常驻原语：循环执行直到被取消。取消是协作式的——必须查\n")
           << r2r::cli::tr("        # r2r.is_cancelled()，不要写 `while True:`（那样任务取消后不会退出）。\n")
           << "        while not r2r.is_cancelled():\n";
    }

    // Enter port: rpc port takes blob (taken by port), stream port flows.
    if (!d.inputs.empty()) {
        const auto& in0 = d.inputs.front();
        if (in0.method == "rpc") {
            os << body << r2r::cli::tr("# 按输入端口名取上游产出的 blob（blob 按端口路由）\n")
               << body << "blob = self.get_blob(port=" << py_str(in0.name) << ")\n"
               << body << "if blob is not None:\n"
               << body << r2r::cli::tr("    data = blob[\"data\"]  # bytes；大数据可改用 get_blob_data(port=...)\n")
               << body << r2r::cli::tr("    # TODO: 处理 data\n")
               << body << "    pass\n\n";
        } else {
            os << body << r2r::cli::tr("# 打开输入流并读取（端口名须在上面声明过）\n")
               << body << "inp = self.get_input_stream(" << py_str(in0.name) << ")\n"
               << body << "if inp is not None:\n"
               << body << r2r::cli::tr("    # TODO: 循环 item = inp.read(timeout_ms=200) 处理数据；\n")
               << body << r2r::cli::tr("    # 结构化端口收到消息对象，r2r_msgs/msg/Bytes 端口收到 bytes，超时返回 None\n")
               << body << "    pass\n\n";
        }
    }

    os << body << r2r::cli::tr("# TODO: 在此实现原语逻辑\n");
    if(!d.resident)os << body << "raise NotImplementedError(" << py_str("implement primitive execution") << ")\n\n";

    // Output port: rpc port output blob (bound to port name), stream port flow.
    if (!d.outputs.empty()) {
        const auto& out0 = d.outputs.front();
        if (out0.method == "rpc") {
            os << body << r2r::cli::tr("# 产出 blob 并绑定到输出端口名（blob 按端口路由）\n")
               << body << r2r::cli::tr("# data 接受 bytes/bytearray/str\n")
               << body << "# self.add_return_blob(data_bytes, port=" << py_str(out0.name) << ")\n\n";
        } else {
            os << body << r2r::cli::tr("# 打开输出流并发送（端口名须在上面声明过）\n")
               << body << "out = self.get_output_stream(" << py_str(out0.name) << ")\n"
               << body << "if out is not None:\n"
               << body << r2r::cli::tr("    # TODO: 循环产生数据并 out.write(item)\n");
            const std::string t = scaffold_port_type(out0.data_type);
            if (t == "r2r_msgs/msg/Bytes") {
                os << body << r2r::cli::tr("    # out.write(data_bytes)  # Bytes 端口：写真实 bytes\n") << body << "    pass\n\n";
            } else if (t == "r2r_msgs/msg/Json") {
                os << body << r2r::cli::tr("    # out.write(result)  # Json 端口：写真实 dict/list\n") << body << "    pass\n\n";
            } else {
                os << body << r2r::cli::tr("    # 结构化端口：写消息对象或 dict，按声明类型校验，不符即抛 PortTypeError\n")
                   << body << "    msg = get_type(" << py_str(t) << r2r::cli::tr(")()  # 全部字段取默认值\n")
                   << body << r2r::cli::tr("    # 填充 msg 后再调用 out.write(msg)\n\n");
            }
        }
    }

    // Send a signal (to be declared in spec.emites)
    if (!d.emits.empty()) {
        os << body << r2r::cli::tr("# 发出信号（信号名须在上面 spec.emits 里声明过）\n");
        for (const auto& e : d.emits)
            os << body << "# self.emit_signal(" << py_str(e.name)
               << ", {\"timestamp\": time.time()})\n";
        os << "\n";
    }

    if (d.resident) {
        // Cycle saver: No sleep will be empty enough to eat CPU. The permanent language adjusts the beat as needed.
        os << body << r2r::cli::tr("time.sleep(0.1)  # 循环节拍，按需调整\n\n")
           << r2r::cli::tr("        # 循环因 is_cancelled() 变真而退出，在此做收尾清理\n")
           << "        return self.create_result(True, " << py_str(d.id + " cancelled") << ")\n";
    } else {
        os << "        return self.create_result(True, "
           << py_str(d.id + " done") << ")\n";
    }

    // Explicit export also supports package __init__.py re-exports.
    os << r2r::cli::tr("\n\n# 显式导出，供包内 __init__.py 重导出；单文件装饰器也会自动注册。\n")
       << "UserPrimitive = " << cls << "\n";

    return os.str();
}

// ---------------------------------------------------------------------------
// `r2r new task`: Task yaml to generate + verification
// ---------------------------------------------------------------------------
namespace {

// yaml Double-Quote Strings (transposing \ and "). Use the name / string values.
std::string yaml_str(const std::string& text) { return nlohmann::json(text).dump(); }

// A param value determines raw or quotation marks by type. int/float/bool raw; array/object (in [ {)
// (starts) raw; the rest when the string is followed by quotation marks. type for empty "what looks like."
std::string yaml_param_value(const std::string& val, const std::string& type) {
    if(type=="string")return yaml_str(val);
    if(!type.empty()) {
        ArgDraft argument;argument.type=type;argument.default_literal=val;
        return argument_default(argument).dump();
    }
    auto parsed=nlohmann::json::parse(val,nullptr,false);
    if(!parsed.is_discarded())return parsed.dump();
    if(!val.empty() && (val.front()=='[' || val.front()=='{'))
        return literal_value(val).dump();
    return yaml_str(val);
}

}  // namespace

namespace {
nlohmann::json task_yaml_value(const YAML::Node& node,int depth=0) {
    using Json=nlohmann::json;
    if(depth>64)throw std::invalid_argument("task YAML exceeds 64 nesting levels");
    if(node.IsNull())return nullptr;
    if(node.IsSequence()) {
        Json result=Json::array();for(const auto& child:node)result.push_back(task_yaml_value(child,depth+1));return result;
    }
    if(node.IsMap()) {
        Json result=Json::object();
        for(const auto& child:node) {
            const auto key=child.first.as<std::string>();
            if(result.contains(key))throw std::invalid_argument("duplicate YAML key: "+key);
            result[key]=task_yaml_value(child.second,depth+1);
        }
        return result;
    }
    if(node.Tag()=="!" || node.Tag()=="tag:yaml.org,2002:str")return node.Scalar();
    const auto value=Json::parse(node.Scalar(),nullptr,false);
    return value.is_discarded()?Json(node.Scalar()):value;
}
}

nlohmann::json task_draft_plan(const TaskDraft& d) {
    using Json=nlohmann::json;
    auto plan=d.base_plan;
    plan["id"]=d.id;plan["name"]=d.name.empty()?plan.value("name",d.id):d.name;
    if(d.base_plan.empty()) {
        plan["type"]="graph";
        if(!d.operations)plan["graph_version"]=2;
    }
    if(!d.steps.empty()) {
        if(!d.base_plan.empty())throw std::invalid_argument("--from cannot be combined with --step/--service/--call; edit the source task or generate separately");
        const bool unified=d.task_template!="dag" || !d.arbitrators.empty() || !d.service_definitions.empty() ||
            std::any_of(d.steps.begin(),d.steps.end(),[](const auto& step){return step.service_owner || !step.service.empty() || r2r::collab::is_task_control(step.action);});
        if(!d.operations && !unified)for(const auto& role:d.roles) {
            Json row={{"id",role.id},{"requirements",Json::object()}};
            for(const auto& item:role.requirements)row["requirements"][item.first]=Json::parse(yaml_param_value(item.second,""));
            plan["roles"].push_back(row);
        }
        plan["steps"]=Json::array();
        for(const auto& step:d.steps) {
            Json params=Json::object();
            for(const auto& item:step.params) {
                const auto type=step.param_types.find(item.first);
                params[item.first]=Json::parse(yaml_param_value(item.second,type==step.param_types.end()?"":type->second));
            }
            if(step.service_owner) {
                if(plan.value("services",Json::object()).contains(step.step_id))throw std::invalid_argument("duplicate service: "+step.step_id);
                plan["services"][step.step_id]={{"primitive",step.action}};
                if(!params.empty())plan["services"][step.step_id]["params"]=params;
                if(!step.inputs.empty())plan["services"][step.step_id]["inputs"]=step.inputs;
                if(!step.outputs.empty())plan["services"][step.step_id]["outputs"]=step.outputs;
                if(!step.scheduling.empty())plan["services"][step.step_id]["scheduling"]=step.scheduling;
                continue;
            }
            Json row={{"step_id",step.step_id}};
            if(!d.operations && !unified)row["role"]=step.role;
            if(!step.service.empty()){row["service"]=step.service;row["request"]=step.request;}
            else row["action"]=step.action;
            if(!params.empty())row["params"]=params;
            if(step.background)row["background"]=true;
            if(!step.inputs.empty())row["inputs"]=step.inputs;
            if(!step.outputs.empty())row["outputs"]=step.outputs;
            for(const auto& item:step.waits) {
                if(item.second.upstreams.size()==1)row["waits"][item.first]=item.second.upstreams.front();
                else if(item.second.use_or)row["waits"][item.first]={{"or",item.second.upstreams}};
                else row["waits"][item.first]=item.second.upstreams;
            }
            plan["steps"].push_back(row);
            if(d.operations)plan["operations"]["steps"].push_back(step.step_id);
        }
    }
    if(!d.service_definitions.is_object())throw std::invalid_argument("services requires an object");
    for(const auto& item:d.service_definitions.items()) {
        if(plan.value("services",Json::object()).contains(item.key()))throw std::invalid_argument("duplicate service: "+item.key());
        plan["services"][item.key()]=item.value();
    }
    if(!d.arbitrators.is_object() || !d.service_definitions.is_object() || !d.data_sources.is_object())
        throw std::invalid_argument("arbitrators/services/data_sources require objects");
    if(!d.input.is_object())throw std::invalid_argument("--input requires an object");
    if(!d.input.empty())plan["input"]=d.input;
    for(const auto& item:d.arbitrators.items()) {
        if(plan.value("arbitrators",Json::object()).contains(item.key()))throw std::invalid_argument("duplicate arbiter: "+item.key());
        plan["arbitrators"][item.key()]=item.value();
    }
    for(const auto& item:d.data_sources.items()) {
        if(plan.value("data_sources",Json::object()).contains(item.key()))throw std::invalid_argument("duplicate data source: "+item.key());
        plan["data_sources"][item.key()]=item.value();
    }
    const auto& preset=d.task_template;
    if(preset!="dag" && preset!="service" && preset!="composed-service" && preset!="arbitration")
        throw std::invalid_argument("--template must be dag|service|composed-service|arbitration");
    if(preset!="composed-service" && (!d.flow_schema.is_null() || !d.flow_result.is_null()))
        throw std::invalid_argument("task --request-schema/--result require --template composed-service");
    if(preset=="service" && !plan.contains("services"))throw std::invalid_argument("service template requires --service/--composed-service and --call");
    if(preset=="composed-service") {
        for(auto& step:plan["steps"])if(auto dep=d.dependencies.find(step.at("step_id").get<std::string>());dep!=d.dependencies.end())step["depends_on"]=dep->second;
        if(d.flow_schema.is_null() || d.flow_result.is_null())throw std::invalid_argument("composed-service requires --request-schema and --result");
        if(plan.value("services",Json::object()).contains("flow"))throw std::invalid_argument("service name flow is reserved by composed-service template");
        plan["services"]["flow"]={{"request_schema",d.flow_schema},{"steps",plan.value("steps",Json::array())},{"result",d.flow_result}};
        plan["steps"]=Json::array({{{"step_id","invoke"},{"service","flow"},{"request",{{"from","input"}}}}});
        plan.erase("roles");
    }
    if(preset=="arbitration" && !plan.contains("arbitration") && !plan.contains("arbitrators")) {
        plan["arbitrators"]["main"]={{"primitive","R2R.Core.ConversationalArbiter@0.1.0"},
            {"params",{{"model",{{"endpoint","http://127.0.0.1:8000/v1/chat/completions"},{"model","your-model"},{"api_key_env","ROBOT_MODEL_API_KEY"},{"stream",true}}}}}};
    }
    auto steps=plan.value("steps",Json::array());
    for(auto& step:steps) {
        auto id=step.at("step_id").get<std::string>();
        auto target=d.intent_bindings.find(id);
        if(target!=d.intent_bindings.end() || (preset=="arbitration" && d.base_plan.empty() && !step.contains("arbiter") && !step.contains("on_intent"))) {
            std::string arbiter;
            if(target!=d.intent_bindings.end())arbiter=target->second;
            else {
                const auto peers=plan.value("arbitrators",Json::object());
                if(peers.size()!=1)throw std::invalid_argument("multiple arbitrators require --intent STEP:ARBITER for every entry");
                arbiter=peers.begin().key();
            }
            step["arbiter"]=arbiter;step.erase("role");
            // Empty authored calls must remain compact so the compiler can infer the contract.
            auto authored=std::find_if(d.steps.begin(),d.steps.end(),[&](const auto& s){return s.step_id==id;});
            if(authored!=d.steps.end() && !authored->service.empty() && authored->request.empty())step.erase("request");
        }
        if(auto dep=d.dependencies.find(id);dep!=d.dependencies.end())step["depends_on"]=dep->second;
    }
    plan["steps"]=steps;
    if(plan.contains("arbitrators") || plan.contains("arbitration")) {
        plan.erase("roles");
        if(preset=="arbitration" && d.base_plan.empty()) {
            auto& sources=plan["data_sources"];if(sources.is_null())sources=Json::object();
            auto add_input=[&](const std::string& port,const std::string& target) {
                for(const auto& source:sources)if(source.value("target",std::string())==target && source.value("external",std::string())!="output")return;
                if(sources.contains(port))throw std::invalid_argument("default arbitration port conflicts with data source: "+port+"; declare its target explicitly");
                sources[port]={{"type","r2r_msgs/msg/Prompt"},{"external","input"},{"target",target}};
            };
            if(plan.contains("arbitrators")) {
                const auto& peers=plan["arbitrators"];
                for(const auto& peer:peers.items())add_input(peers.size()==1?"dialogue":peer.key()+"_dialogue","arbitrators."+peer.key());
            } else add_input("dialogue","arbitration");
            bool output=false;
            for(const auto& source:sources)output|=source.value("target",std::string())=="arbitration" && source.value("external",std::string())!="input";
            if(!output) {
                if(sources.contains("reply"))throw std::invalid_argument("default arbitration output conflicts with data source reply");
                sources["reply"]={{"type","r2r_msgs/msg/Json"},{"external","output"},{"target","arbitration"}};
            }
        }
    }
    return plan;
}

std::string generate_task_yaml(const TaskDraft& d) {
    YAML::Emitter emitter;
    emitter.SetIndent(2);
    std::function<void(const nlohmann::json&)> emit=[&](const nlohmann::json& value) {
        if(value.is_object()) {
            emitter << YAML::BeginMap;
            for(const auto& item:value.items()){emitter << YAML::Key << item.key() << YAML::Value;emit(item.value());}
            emitter << YAML::EndMap;
        } else if(value.is_array()) {
            emitter << YAML::BeginSeq;for(const auto& item:value)emit(item);emitter << YAML::EndSeq;
        } else if(value.is_string())emitter << YAML::DoubleQuoted << value.get<std::string>() << YAML::Auto;
        else if(value.is_null())emitter << YAML::Null;
        else if(value.is_boolean())emitter << value.get<bool>();
        else if(value.is_number_unsigned())emitter << value.get<uint64_t>();
        else if(value.is_number_integer())emitter << value.get<int64_t>();
        else emitter << value.get<double>();
    };
    emit(nlohmann::json{{"tasks",nlohmann::json::array({task_draft_plan(d)})}});
    if(!emitter.good())throw std::runtime_error("cannot render task YAML");
    return std::string(emitter.c_str())+"\n";
}

std::vector<std::string> validate_task_draft(const TaskDraft& d) {
    std::vector<std::string> errs;
    if (d.id.empty()) errs.push_back(r2r::cli::tr("任务 ID 不能为空"));
    else {
        // File name security: Alphanumeric underlined only allowed
        for (char c : d.id)
            if (!(std::isalnum((unsigned char)c) || c == '_' || c == '-')) {
                errs.push_back(r2r::cli::tr("任务 ID 只能含字母/数字/下划线/中划线（用作文件名）"));
                break;
            }
    }
    const bool unified = !d.arbitrators.empty() || !d.service_definitions.empty() || d.task_template!="dag" || std::any_of(d.steps.begin(), d.steps.end(), [](const auto& s) { return s.service_owner || !s.service.empty() || r2r::collab::is_task_control(s.action); });
    if (d.operations && unified) errs.push_back(r2r::cli::tr("Task service 调用与 operations 线性入口分别配置"));
    if (d.steps.empty() && !d.base_plan.contains("steps")) errs.push_back(r2r::cli::tr("至少要有一个步骤"));
    if (d.operations && d.steps.size() > 32) errs.push_back(r2r::cli::tr("operations 最多 32 个操作"));

    std::set<std::string> seen;
    for (size_t i = 0; i < d.steps.size(); ++i) {
        const auto& s = d.steps[i];
        if (s.step_id.empty()) { errs.push_back(r2r::cli::tr("有步骤缺 step_id")); continue; }
        if(s.step_id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos)
            errs.push_back(r2r::cli::tr("非法 step_id: ")+s.step_id);
        if (!seen.insert(s.step_id).second)
            errs.push_back(r2r::cli::tr("step_id 重复: ") + s.step_id);
        if(!s.scheduling.is_object() || (!s.scheduling.empty() &&
           (!s.service_owner || s.scheduling.size()!=1 || !s.scheduling.contains("enabled") || s.scheduling["enabled"]!=true)))
            errs.push_back("service scheduling requires a service declaration and {\"enabled\": true}");
        if (s.action.empty() && s.service.empty())
            errs.push_back(r2r::cli::tr("步骤 ") + s.step_id + r2r::cli::tr(" 未选原语(action)"));
        // role must be in roles[ ]
        bool role_ok = false;
        for (const auto& r : d.roles) if (r.id == s.role) { role_ok = true; break; }
        if (!role_ok && !d.operations && !unified)
            errs.push_back(r2r::cli::tr("步骤 ") + s.step_id + r2r::cli::tr(" 的 role '") + s.role + r2r::cli::tr("' 未在 roles 里定义"));
        if (d.operations) {
            if (!s.waits.empty() || s.params.count("channel") || s.role != "node" || s.background || d.dependencies.count(s.step_id))
                errs.push_back(r2r::cli::tr("operations 模式不接受 waits/channel/自定义 role，请仅配置业务操作与参数"));
            if (s.step_id == "r2r_task_service" || s.step_id.size() > 128 ||
                !std::all_of(s.step_id.begin(), s.step_id.end(), [](unsigned char c) {
                    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '_' || c == '-';
                })) errs.push_back(r2r::cli::tr("operations step_id 非法或为内部保留 ID"));
        }
        // waits every upstream can only refer to earlier step (no forward reference/ring)
        for (const auto& [wkey, dep] : s.waits) {
            if(wkey.empty() || dep.upstreams.empty())errs.push_back("wait requires a key and upstream steps");
            for (const auto& upstream : dep.upstreams) {
                if (seen.find(upstream.substr(0,upstream.find('.'))) == seen.end() || upstream.substr(0,upstream.find('.')) == s.step_id)
                    errs.push_back(r2r::cli::tr("步骤 ") + s.step_id + r2r::cli::tr(" 的 waits『") + wkey +
                                   r2r::cli::tr("』引用了不存在或非更早的步骤: ") + upstream);
            }
        }
    }
    if(errs.empty())try {
        auto plan=task_draft_plan(d);
        if(d.operations && (d.task_template!="dag" || plan.contains("arbitrators") || !d.service_definitions.empty()))
            throw std::invalid_argument("operations cannot be combined with service/arbitration templates");
        if(!d.arbitrators.is_object() || !d.service_definitions.is_object() || !d.data_sources.is_object())
            throw std::invalid_argument("arbitrators/services/data_sources require objects");
        if(!plan.value("steps",nlohmann::json::array()).is_array() || plan["steps"].empty())
            throw std::invalid_argument("task requires executable steps, not only service declarations");
        std::set<std::string> executable;
        for(const auto& step:plan["steps"])executable.insert(step.at("step_id").get<std::string>());
        for(const auto& binding:d.intent_bindings)if(!executable.count(binding.first))throw std::invalid_argument("unknown intent step: "+binding.first);
        for(const auto& dependency:d.dependencies) {
            if(d.task_template=="composed-service") {
                executable.clear();for(const auto& step:plan["services"]["flow"]["steps"])executable.insert(step.at("step_id").get<std::string>());
            }
            if(!executable.count(dependency.first))throw std::invalid_argument("unknown dependency step: "+dependency.first);
            if(dependency.second.is_string()) {
                auto upstream=dependency.second.get<std::string>();upstream=upstream.substr(0,upstream.find('.'));
                if(upstream==dependency.first || !executable.count(upstream))throw std::invalid_argument("invalid dependency: "+upstream);
            }
        }
        std::function<void(const nlohmann::json&,int)> validate_graph;
        validate_graph=[&](const nlohmann::json& scope,int depth) {
            if(depth>16)throw std::invalid_argument("step groups exceed depth 16");
            const auto steps=scope.value("steps",nlohmann::json::array());
            if(!steps.is_array())throw std::invalid_argument("steps must be an array");
            std::map<std::string,std::set<std::string>> edges;
            for(const auto& step:steps) {
                const auto id=step.value("step_id",std::string());
                if(id.empty() || id.size()>80 || id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos || !edges.emplace(id,std::set<std::string>()).second)
                    throw std::invalid_argument("missing/invalid/duplicate step_id: "+id);
            }
            for(const auto& step:steps) {
                const auto id=step.at("step_id").get<std::string>();
                auto params=step.value("params",nlohmann::json::object());
                if(!params.is_object())throw std::invalid_argument("params must be an object");
                if(step.contains("request"))params["request"]=step["request"];
                if(step.contains("context"))params["context"]=step["context"];
                edges[id]=r2r::collab::task_result_dependencies(params);
                std::function<void(const nlohmann::json&)> dependencies=[&](const nlohmann::json& value) {
                    if(value.is_string()) {
                        auto ref=value.get<std::string>();edges[id].insert(ref.substr(0,ref.find('.')));
                    } else if(value.is_array()) {
                        if(value.empty())throw std::invalid_argument("dependency list must not be empty");
                        for(const auto& item:value)dependencies(item);
                    } else if(value.is_object() && value.size()==1 &&
                        (value.contains("and") || value.contains("or") || value.contains("not")))dependencies(value.begin().value());
                    else throw std::invalid_argument("invalid dependency expression");
                };
                if(step.contains("depends_on"))dependencies(step["depends_on"]);
                for(const auto& wait:step.value("waits",nlohmann::json::object()))dependencies(wait);
                if(step.contains("steps"))validate_graph(step,depth+1);
            }
            std::set<std::string> visiting,done;
            std::function<void(const std::string&)> visit=[&](const std::string& id) {
                if(!edges.count(id))throw std::invalid_argument("unknown dependency step: "+id);
                if(done.count(id))return;
                if(!visiting.insert(id).second)throw std::invalid_argument("dependency cycle at "+id);
                for(const auto& upstream:edges.at(id))visit(upstream);
                visiting.erase(id);done.insert(id);
            };
            for(const auto& item:edges)visit(item.first);
        };
        validate_graph(plan,0);
        for(const auto& service:plan.value("services",nlohmann::json::object()))if(service.contains("steps"))validate_graph(service,0);
        auto normalized=r2r::collab::normalize_task_data(plan);
        r2r::collab::validate_task_compositions(normalized);
        if(r2r::collab::has_arbitration(normalized)) {
            std::function<void(const nlohmann::json&,const nlohmann::json&)> check_scope;
            check_scope=[&](const nlohmann::json& scope,const nlohmann::json& inherited) {
                if(scope.contains("arbitration") && scope.contains("arbitrators"))throw std::invalid_argument("arbitration and arbitrators are mutually exclusive");
                const auto peers=scope.value("arbitrators",inherited);
                if(scope.contains("slots"))r2r::collab::arbitration_slots_schema(scope["slots"]);
                for(const auto& step:scope.value("steps",nlohmann::json::array())) {
                    if(step.contains("arbiter") && step["arbiter"].is_string() && !peers.contains(step["arbiter"].get<std::string>()))
                        throw std::invalid_argument("unknown arbiter: "+step["arbiter"].get<std::string>());
                    if((step.contains("arbiter") || step.contains("on_intent")) && (step.contains("depends_on") || step.contains("waits")))
                        throw std::invalid_argument("intent entries activate through arbitration, not sibling dependencies");
                    if(step.contains("service") && !normalized.value("services",nlohmann::json::object()).contains(step["service"].get<std::string>()))
                        throw std::invalid_argument("unknown service: "+step["service"].get<std::string>());
                    check_scope(step,peers);
                }
            };
            check_scope(plan,nlohmann::json::object());
        } else (void)r2r::collab::expand_task_control(normalized);
    } catch(const std::exception& e) {errs.push_back(e.what());}
    return errs;
}

// Regulate spec(json) → PrimitiveDraft (converse of generate) for edit primitive prefilling.
bool spec_json_to_draft(const nlohmann::json& spec, PrimitiveDraft& out) {
    if (!spec.is_object()) return false;
    out.id = spec.value("id", out.id);
    out.summary = spec.value("summary", std::string());
    out.interface_spec = nlohmann::json::object();
    for (const char* key : {"config_schema", "request_schema", "result_channels", "arbitration_protocol", "arbitration", "resumption", "execution", "extensions", "scheduling"})
        if (spec.contains(key)) out.interface_spec[key] = spec[key];
    out.cost = spec.value("cost", 0.5);
    out.resident = spec.value("resident", false);
    out.operation_protocol = spec.value("operation_protocol", std::string());
    out.version = spec.value("version", std::string());
    out.author = spec.value("author", std::string());
    out.compatible.clear();
    if (spec.contains("compatible"))
        for (const auto& model : r2r::core::robot_models_from_json(spec["compatible"]))
            out.compatible.push_back(model.to_string());
    out.editing_spec = true;
    out.environment = spec.value("environment", std::string());

    // stream_inputs/outputs: The port name is in it method=stream, otherwise the port belt method is used.
    std::set<std::string> stream_in, stream_out;
    if (spec.contains("stream_inputs") && spec["stream_inputs"].is_array())
        for (const auto& n : spec["stream_inputs"]) stream_in.insert(n.get<std::string>());
    if (spec.contains("stream_outputs") && spec["stream_outputs"].is_array())
        for (const auto& n : spec["stream_outputs"]) stream_out.insert(n.get<std::string>());

    // args: default returns the text volume from json (string to quote, remaining dump).
    auto json_to_literal = [](const nlohmann::json& v, std::string& type_hint) -> std::string {
        if (v.is_string()) { type_hint = "string"; return v.dump(); }
        if (v.is_boolean()) { type_hint = "bool"; return v.get<bool>() ? "true" : "false"; }
        if (v.is_number_integer()) { type_hint = "int"; return std::to_string(v.get<long long>()); }
        if (v.is_number_float()) { type_hint = "float"; return v.dump(); }
        if (v.is_array()) { type_hint = "array"; return v.dump(); }
        if (v.is_object()) { type_hint = "object"; return v.dump(); }
        return "";
    };
    out.args.clear();
    if (spec.contains("args") && spec["args"].is_array()) {
        for (const auto& a : spec["args"]) {
            if (!a.is_object()) continue;
            ArgDraft ad;
            if(a.contains("extensions"))ad.extensions=a["extensions"];
            ad.name = a.value("name", std::string());
            ad.type = a.value("type", std::string("string"));
            ad.summary = a.value("summary", std::string());
            ad.required = a.value("required", false);
            if (a.contains("enum") && a["enum"].is_array())
                for (const auto& e : a["enum"]) ad.enum_values.push_back(e.dump());
            if (a.contains("default")) {
                std::string th;
                ad.default_literal = json_to_literal(a["default"], th);
                // If type defaults and default can deduce, use extrapolations as a base
                if (a.value("type", std::string()).empty() && !th.empty()) ad.type = th;
            }
            out.args.push_back(ad);
        }
    }

    auto load_ports = [&](const char* key, std::vector<PortDraft>& dst,
                          const std::set<std::string>& stream_set) {
        dst.clear();
        if (!spec.contains(key) || !spec[key].is_array()) return;
        for (const auto& p : spec[key]) {
            if (!p.is_object()) continue;
            PortDraft pd;
            if(p.contains("extensions"))pd.extensions=p["extensions"];
            if(p.contains("semantic"))pd.semantic=p["semantic"];
            pd.name = p.value("name", std::string());
            pd.data_type = p.value("type", std::string());
            pd.summary = p.value("summary", std::string());
            pd.required = p.value("required", true);
            // method: spec has written it in graphic form; otherwise the port name is stream in stream_set, not stream.
            std::string m = p.value("method", std::string());
            if (m == "rpc") pd.method = "rpc";
            else pd.method = stream_set.count(pd.name) ? "stream" : "stream";
            dst.push_back(pd);
        }
    };
    load_ports("inputs", out.inputs, stream_in);
    load_ports("outputs", out.outputs, stream_out);

    auto load_sigs = [&](const char* key, std::vector<SignalDraft>& dst) {
        dst.clear();
        if (!spec.contains(key) || !spec[key].is_array()) return;
        for (const auto& s : spec[key]) {
            if (!s.is_object()) continue;
            SignalDraft sd;
            sd.name = s.value("name", std::string());
            sd.summary = s.value("summary", std::string());
            dst.push_back(sd);
        }
    };
    load_sigs("waits", out.waits);
    load_sigs("emits", out.emits);

    out.node_requirements.clear();
    if (spec.contains("node_requirements") && spec["node_requirements"].is_object())
        for (auto it = spec["node_requirements"].begin();
             it != spec["node_requirements"].end(); ++it)
            out.node_requirements[it.key()] =
                it.value().is_string() ? it.value().get<std::string>() : it.value().dump();
    return true;
}

// ---------------------------------------------------------------------------
// Self-validation after Generation
// ---------------------------------------------------------------------------
// Select an interpreter matching the PYTHONHOME / distribution package with the default ABI. If the system is python3
// Different versions, directly inheriting PYTHONHOME execution will fail before importing encodings.
// r2r::scaffold (in the cli_scaffold.hpp declaration) has been mentioned by anonymous namespace for
// cli_env_pkg.cpp's install-primitive reuses the same syntax verification.
std::string find_python() {
    if (const char* home = std::getenv("PYTHONHOME"); home && *home) {
        fs::path p = fs::path(home) / "bin/python3";
        if (::access(p.c_str(), X_OK) == 0) return p.string();
    }
    std::error_code ec;
    fs::path self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        fs::path pkg = self.parent_path().parent_path();  // bin/ . = root
        std::ifstream info(pkg / "VERSION");
        std::string line;
        while (std::getline(info, line)) {
            constexpr const char* key = "default_python=";
            if (line.rfind(key, 0) != 0) continue;
            const auto ver = line.substr(std::char_traits<char>::length(key));
            if (!ver.empty() && std::all_of(ver.begin(), ver.end(), [](unsigned char c) {
                    return std::isdigit(c) || c == '.';
                })) {
                fs::path p = pkg / "python" / ver / "bin/python3";
                if (::access(p.c_str(), X_OK) == 0) return p.string();
            }
            break;
        }
        // The old distribution package still uses flat python/ layout.
        for (const char* cand : {"python/bin/python3", "python/bin/python3.8"}) {
            fs::path p = pkg / cand;
            if (::access(p.c_str(), X_OK) == 0) return p.string();
        }
    }
    if (std::system("command -v python3 >/dev/null 2>&1") == 0) return "python3";
    return "";
}

// Validate syntax with py_compile. Return empty string = passes; non-empty = error statement; "skip"= without interpreter skips.
std::string py_compile_check(const std::string& py, const std::string& file_path) {
    std::string python = find_python();
    if (python.empty()) return "skip";
    try {
        r2r::cli::TempDirectory temp;
        const auto input = temp.path / "source.py";
        r2r::cli::atomic_write(input, py);
        const auto rc = r2r::cli::run_process({python, "-c",
            "import pathlib,sys; compile(pathlib.Path(sys.argv[1]).read_bytes(), sys.argv[2], 'exec')",
            input.string(), file_path}, temp.path/"stdout", temp.path/"stderr");
        if (rc == 0) return "";
        auto error = r2r::cli::read_text(temp.path/"stderr");
        return error.empty() ? "Python syntax validation failed" : error;
    } catch (const std::exception& e) { return e.what(); }
}

// python_runtime (including r2r SDK packages) in the positioning package for the extractor to allow `import r2r` to interpret.
// Priority for R2R_PYTHON_RUNTIME_DIR environmental variables; /proc/self/exe extrapolation root /python_runtime;
// Last detected source tree layout. No return of empty string (import r2r may still be successful with system installation).
static std::string find_python_runtime_dir() {
    if (const char* env = std::getenv("R2R_PYTHON_RUNTIME_DIR"); env && *env)
        return env;
    std::error_code ec;
    fs::path self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        fs::path pkg = self.parent_path().parent_path();  // bin/ . = root
        for (const fs::path cand : {pkg / "python_runtime",
                                    pkg / "r2r_core" / "python_runtime"}) {
            if (fs::exists(cand / "r2r")) return cand.string();
        }
    }
    for (const char* cand : {"python_runtime", "r2r_core/python_runtime",
                             "../r2r_core/python_runtime"}) {
        if (fs::exists(fs::path(cand) / "r2r")) return fs::absolute(cand).string();
    }
    return "";
}

// Offline to extract a standardised .py language spec: use a package interpreter import file, read class properties
// __r2r_spec_(mounted on decorator _normalize_spec), json.dumps to stdout.
// ** does do not instantiate the original ** language (__init__ may connect hardware). Returns spec JSON text; uninterpreters returns empty strings;
// Extraction failed to return the "ERROR:" prefix reference string.
std::string extract_primitive_spec_json(const std::string& py_file_path) {
    std::string python = find_python();
    if (python.empty()) return "";  // Caller downgraded on demand (new task only id) / reporting error (edit)

    std::string runtime_dir = find_python_runtime_dir();

    // Pass paths as argv entries; never interpolate them into shell or Python source.
    const char* script =
        "import importlib.util, json, sys, os\n"
        "rd = sys.argv[2]\n"
        "if rd: sys.path.insert(0, rd)\n"
        "p = sys.argv[1]\n"
        "try:\n"
        "    _s = importlib.util.spec_from_file_location(\"_r2r_probe\", p)\n"
        "    _m = importlib.util.module_from_spec(_s)\n"
        "    sys.modules[_s.name] = _m\n"
        "    _s.loader.exec_module(_m)\n"
        "    up = getattr(_m, \"UserPrimitive\", None)\n"
        "    spec = getattr(up, \"__r2r_spec__\", None) if up is not None else None\n"
        "    if spec is None:\n"
        "        print(\"__R2R_NO_SPEC__\"); sys.exit(3)\n"
        "    print(json.dumps(spec))\n"
        "except SystemExit:\n"
        "    raise\n"
        "except Exception as e:\n"
        "    sys.stderr.write(str(e)); sys.exit(4)\n";

    r2r::cli::TempDirectory temp;
    const int rc = r2r::cli::run_process({python, "-c", script, py_file_path, runtime_dir},
                                        temp.path/"stdout", temp.path/"stderr");
    std::string json_text = r2r::cli::read_text(temp.path/"stdout");
    // Go to the end of the line.
    while (!json_text.empty() && (json_text.back() == '\n' || json_text.back() == '\r'))
        json_text.pop_back();

    if (rc == 0 && !json_text.empty() && json_text != "__R2R_NO_SPEC__")
        return json_text;

    if (json_text == "__R2R_NO_SPEC__")
        return r2r::cli::tr("ERROR:该文件未声明 spec（无 @r2r.primitive 或未挂 __r2r_spec__）");

    std::ifstream err(temp.path/"stderr");
    std::stringstream serr; serr << err.rdbuf();
    std::string emsg = serr.str();
    return "ERROR:" + (emsg.empty() ? r2r::cli::tr("spec 提取失败（import 报错，无详细信息）") : emsg);
}

// ---------------------------------------------------------------------------
// + autocheck + hints
// ---------------------------------------------------------------------------
namespace {

const char* kReset = "\033[0m";
const char* kRed = "\033[1;31m";
const char* kGreen = "\033[1;32m";
const char* kCyan = "\033[1;36m";
const char* kYellow = "\033[1;33m";

}  // namespace

// Generate package form original: out_dir/R2R_A_B/{__init__.py, primitive.py, r2r_package.yaml,
// README.md, assets/.gitkeep}. primitive.py returns generate_primitive_py (same as single file)
// __init__.py will export UserPrimitive from .primitive and loader will recognize this only.
// Name. Resources are placed in assets/, where self.asset_path('assets', ...) is located in the primitive.
static int write_primitive_package_staged(const PrimitiveDraft& d, const std::string& out_dir) {
    const std::string module = id_to_module(d.id);   // R2R_A_B
    const fs::path pkg_dir = fs::path(out_dir) / module;
    std::error_code ec;

    fs::create_directories(pkg_dir / "assets", ec);
    if (ec) {
        std::cerr << kRed << r2r::cli::tr("创建包目录失败: ") << pkg_dir.string() << " (" << ec.message()
                  << ")" << kReset << "\n";
        return 2;
    }

    // primitive.py: Primary language (repeated single file generator, including `UserPrimitive = < class name >`).
    const std::string prim_src = generate_primitive_py(d);
    if (prim_src.find("UserPrimitive =") == std::string::npos ||
        prim_src.find("@r2r.primitive(") == std::string::npos) {
        std::cerr << kRed << r2r::cli::tr("内部错误：生成文本缺少必要结构，已中止未写盘。") << kReset << "\n";
        return 3;
    }
    {
        std::ofstream ofs(pkg_dir / "primitive.py");
        if (!ofs) { std::cerr << kRed << r2r::cli::tr("写入 primitive.py 失败") << kReset << "\n"; return 2; }
        ofs << prim_src;
    }

    // __init__.py: Package entrance, then export UserPrimitive (read here during loader import R2R_A_B).
    {
        std::ofstream ofs(pkg_dir / "__init__.py");
        if (!ofs) { std::cerr << kRed << r2r::cli::tr("写入 __init__.py 失败") << kReset << "\n"; return 2; }
        ofs << r2r::cli::tr("\"\"\"R2R 原语包: ") << d.id << "\n\n"
            << r2r::cli::tr("包入口：loader 按 `import ") << module << r2r::cli::tr("` 载入本文件，只认 UserPrimitive。\n")
            << r2r::cli::tr("主类在 primitive.py；内部模块用相对导入 `from .xxx import ...`；\n")
            << r2r::cli::tr("随包资源放 assets/，运行时用 self.asset_path('assets', ...) 定位。\n")
            << "\"\"\"\n"
            << "from .primitive import UserPrimitive\n\n"
            << "__all__ = [\"UserPrimitive\"]\n";
    }

    // r2r_package.yaml: List of packages (human reading + pack/install verification; non-catalog spec source).
    {
        std::ofstream ofs(pkg_dir / "r2r_package.yaml");
        if (!ofs) { std::cerr << kRed << r2r::cli::tr("写入 r2r_package.yaml 失败") << kReset << "\n"; return 2; }
        ofs << r2r::cli::tr("# R2R 原语包清单。供 `r2r pack` / `r2r install` 校验与人读；\n")
            << r2r::cli::tr("# 运行时 spec 仍由 daemon import 原语后读 __r2r_spec__ 得到，不以此为准。\n")
            << r2r::cli::tr("# version/author 是 spec 元数据的镜像——权威在 primitive.py 的 @r2r.primitive。\n")
            << "id: " << d.id << "\n"
            << "version: " << yaml_str(d.version.empty() ? "0.1.0" : d.version) << "\n"
            << "author: " << yaml_str(d.author) << "\n"
            << "entry: __init__.py\n"
            << r2r::cli::tr("# assets: 随包分发的资源文件（相对包目录），pack 会校验其存在：\n")
            << "assets: []\n"
            << r2r::cli::tr("# 第三方依赖仅作提示，install 不自动装——请在目标机 venv 里 pip install：\n")
            << "dependencies: []\n";
    }

    // README.md: Document skeleton.
    {
        std::ofstream ofs(pkg_dir / "README.md");
        if (!ofs) { std::cerr << kRed << r2r::cli::tr("写入 README.md 失败") << kReset << "\n"; return 2; }
        ofs << "# " << d.id << "\n\n"
            << (d.summary.empty() ? r2r::cli::tr("（补充功能描述）") : d.summary) << "\n\n"
            << r2r::cli::tr("## 结构\n\n")
            << r2r::cli::tr("- `primitive.py`：主原语类\n")
            << r2r::cli::tr("- `assets/`：随包资源，用 `self.asset_path('assets', <name>)` 定位\n")
            << r2r::cli::tr("- `r2r_package.yaml`：包清单\n\n")
            << r2r::cli::tr("## 资源生命周期\n\n")
            << r2r::cli::tr("模型、配置、设备和连接使用 `r2r.resources`：在 `init()` 中通过 ")
            << r2r::cli::tr("`self.create_resource_manager()` 创建管理器并注册加载器，执行时用 ")
            << r2r::cli::tr("`with manager.acquire(descriptor) as lease` 持有资源。完整流程见开发手册 ")
            << "`docs/developer-guide/primitives/resources.md`。\n\n"
            << r2r::cli::tr("创建随包资源：`r2r new resource NAME --source PATH --loader NAME --package-dir .`。")
            << r2r::cli::tr("命令会生成资源描述、内容摘要和接入说明，并登记 assets。\n\n")
            << r2r::cli::tr("## 依赖\n\n")
            << r2r::cli::tr("如需第三方库（numpy/opencv 等），在目标机 venv 安装：`./venv/bin/pip install <pkg>`。\n");
        if(d.task_service) {
            ofs << r2r::cli::tr("\n## 调用接口\n\n")
                << r2r::cli::tr("实现 `serve(payload, context)`，以及 `setup()`、`teardown()`。")
                << r2r::cli::tr("普通 action 执行一次，共享 service 复用模型并串行处理请求。")
                << r2r::cli::tr("加载配置读 `self.params`，每次请求读 `payload`；取消与设备授权读 `context`。")
                << r2r::cli::tr("初始化部分失败也会进入 teardown，按已创建的资源清理。")
                << r2r::cli::tr("普通字典作为业务结果，显式失败使用 `context.result(success=False)`。\n");
        }
    }

    // Assets/.gitkeep: take positions, secure empty assets catalogues distributed with packages.
    { std::ofstream ofs(pkg_dir / "assets" / ".gitkeep"); }

    // py_compile validates primitive.py (grammatical), reuses the single file set.
    std::string pc = py_compile_check(prim_src, (pkg_dir / "primitive.py").string());
    if (pc == "skip") {
        std::cout << kYellow << r2r::cli::tr("  ⚠ 未找到 Python 解释器，跳过 py_compile 语法校验。") << kReset << "\n";
    } else if (!pc.empty()) {
        std::cerr << kRed << r2r::cli::tr("  ✗ primitive.py py_compile 校验失败：") << kReset << "\n" << pc << "\n";
        return 3;
    } else {
        std::cout << kGreen << r2r::cli::tr("  ✓ primitive.py py_compile 语法校验通过") << kReset << "\n";
    }

    return 0;
}

static int write_primitive_package(const PrimitiveDraft& d, const std::string& out_dir, bool force) {
    const auto destination = fs::path(out_dir) / id_to_module(d.id);
    if (fs::is_symlink(destination)) throw std::runtime_error("refusing package symlink: " + destination.string());
    if (fs::exists(destination) && !force) {
        std::cerr << r2r::cli::tr("包目录已存在: ") << destination << "\n";
        return 1;
    }
    r2r::cli::TempDirectory staging(out_dir);
    const auto candidate = staging.path / id_to_module(d.id);
    r2r::cli::reject_tree_links(destination);
    if (fs::exists(destination)) fs::copy(destination, candidate, fs::copy_options::recursive);
    if (fs::exists(candidate)) {
        for (const auto& item : fs::recursive_directory_iterator(candidate))
            if (item.is_symlink()) throw std::runtime_error("package links are not supported");
        // The generator owns only these files; preserve user modules and resources.
        for (const auto* name : {"primitive.py", "__init__.py", "r2r_package.yaml", "README.md"}) fs::remove(candidate/name);
    }
    YAML::Node original_manifest;
    if(fs::exists(destination/"r2r_package.yaml"))original_manifest=YAML::LoadFile((destination/"r2r_package.yaml").string());
    const auto rc = write_primitive_package_staged(d, staging.path.string());
    if (rc != 0) return rc;
    if(original_manifest && original_manifest.IsMap()) {
        const auto generated=YAML::LoadFile((candidate/"r2r_package.yaml").string());
        for(const auto* key:{"id","version","author","entry"})original_manifest[key]=generated[key];
        r2r::cli::atomic_write(candidate/"r2r_package.yaml",YAML::Dump(original_manifest)+"\n");
    }
    const auto backup = staging.path/"previous";
    const bool existed = fs::exists(destination);
    if(existed && !force)throw std::runtime_error("package already exists: "+destination.string());
    if (existed) fs::rename(destination, backup);
    bool published=false;
    try {
        r2r::cli::publish_directory(candidate,destination);published=true;
        r2r::project::register_generated_primitive(destination.string(),d.id,"python");
    } catch (...) {
        if(published)fs::remove_all(destination);
        if (existed) fs::rename(backup, destination);
        throw;
    }
    std::cout << r2r::cli::tr("原语包已保存: ") << destination << "\n"
              << r2r::cli::tr("下一步：编辑 ") << (destination/"primitive.py") << r2r::cli::tr("，实现业务处理；启动或重载工程后使用。\n")
              << r2r::cli::tr("分发：r2r pack ") << destination << "\n";
    return 0;
}

// Write_primitive has an external link (cli_saffold.hpp declaration) for reuse in the Project Wizard.
// The color constant is still anonymous namespace above, which is visible in this TU.
int write_primitive(const PrimitiveDraft& draft, const std::string& out_dir, bool force) {
    auto d = draft;
    if (auto error = prepare_primitive_identity(d); !error.empty()) {
        std::cerr << r2r::cli::tr("原语标识无效: ") << error << "\n";
        return 1;
    }
    auto errs = validate_draft(d);
    if (!errs.empty()) {
        std::cerr << kRed << r2r::cli::tr("草稿校验未通过：") << kReset << "\n";
        for (const auto& e : errs) std::cerr << "  - " << e << "\n";
        return 1;
    }

    if (out_dir.empty()) {
        std::cerr << kRed << r2r::cli::tr("无法确定原语目录。") << kReset
                  << r2r::cli::tr(" 用 --dir DIR 或 --config CONFIG 指定。\n");
        return 2;
    }
    std::error_code ec;
    if (!fs::exists(out_dir)) {
        fs::create_directories(out_dir, ec);
        if (ec) {
            std::cerr << kRed << r2r::cli::tr("创建目录失败: ") << out_dir << " (" << ec.message()
                      << ")" << kReset << "\n";
            return 2;
        }
    }

    // One ID must resolve to one Python module, including when --force is used.
    const fs::path opposite = fs::path(out_dir) / (id_to_module(d.id) + (d.package ? ".py" : ""));
    if (fs::exists(opposite) || fs::is_symlink(opposite)) {
        std::cerr << r2r::cli::tr("同一原语已存在另一种源码形态: ") << opposite.string()
                  << r2r::cli::tr("\n请先迁移原有源码，保留原语 ID；--force 不会删除另一种源码形态。\n");
        return 1;
    }

    // Package form: Production directory R2R_A_B/ (__init__.py + primitive.py + r2r_package.yaml +)
    // README.md + assets/, after taking the independent branch, return. The single file pattern continues down.
    if (d.package) {
        const auto rc = write_primitive_package(d, out_dir, force);
        return rc;
    }

    const std::string fname = id_to_module(d.id) + ".py";
    const fs::path fpath = fs::path(out_dir) / fname;

    if (fs::exists(fpath) && !force) {
        std::cerr << kYellow << r2r::cli::tr("文件已存在: ") << fpath.string() << kReset << "\n"
                  << r2r::cli::tr("  加 --force 覆盖，或换一个 ID。\n");
        return 1;
    }

    const std::string src = generate_primitive_py(d);

    // Self-check text before setting down (without relying on an interpreter, permanently)
    if (src.find("UserPrimitive =") == std::string::npos ||
        src.find("@r2r.primitive(") == std::string::npos) {
        std::cerr << kRed << r2r::cli::tr("内部错误：生成文本缺少必要结构，已中止未写盘。") << kReset << "\n";
        return 3;
    }
    // Filename Reverts id (Play Map Self-Communication)
    std::string stem = fname.substr(0, fname.size() - 3);
    std::string back = r2r::core::PrimitiveCatalog::module_to_id(stem);
    if (back != d.id) {
        // It only happens when the id section itself is underlined -- it's legal (R2R.My_Thing.Do).
        // Loader replace('.','_') can still be import after that. So don't block it, just hint.
        std::cerr << kYellow << r2r::cli::tr("提示：ID 含下划线，文件名与 ID 的点/下划线映射不是双射，")
                  << r2r::cli::tr("但加载器按 '.'→'_' 单向映射仍可正确 import。") << kReset << "\n";
    }

    const auto pc = py_compile_check(src, fpath.string());
    if (pc != "skip" && !pc.empty()) {
        std::cerr << "Python syntax validation failed; original file unchanged:\n" << pc << "\n";
        return 3;
    }
    const bool existed=fs::exists(fpath);
    const auto previous=existed?r2r::cli::read_text(fpath):std::string();
    r2r::cli::atomic_write(fpath, src, force);
    bool integrated=false;
    try { integrated=r2r::project::register_generated_primitive(fpath.string(),d.id,"python"); }
    catch(...) { if(existed)r2r::cli::atomic_write(fpath,previous);else fs::remove(fpath);throw; }
    std::cout << kGreen << r2r::cli::tr("✓ 已生成 ") << kReset << fpath.string() << "\n";
    if (pc == "skip") std::cout << r2r::cli::tr("  未找到 Python，已跳过语法校验。\n");
    else std::cout << r2r::cli::tr("  ✓ py_compile 语法校验通过\n");

    // Next hint
    std::cout << r2r::cli::tr("\n下一步：\n")
              << r2r::cli::tr("  1. 编辑 ") << fpath.string()
              << (d.kind == "replica-stage"
                  ? r2r::cli::tr("，实现 load_compute()、compute() 和 close_compute()。\n")
                  : (d.kind=="arbiter" || d.kind=="model-arbiter") ? r2r::cli::tr("，填写仲裁策略；在 arbitrators.<名称>.primitive 中绑定。\n") : d.task_service ? r2r::cli::tr("，填好 setup()/serve()/teardown() 里的 TODO。\n") : src.find("def serve(") != std::string::npos ? r2r::cli::tr("，填好 serve() 里的 TODO。\n") : r2r::cli::tr("，填好 execute() 里的 TODO。\n"))
              << r2r::cli::tr("  2. 在 manifest 的 capabilities 下用 ") << kCyan << "id: "
              << py_str(d.id) << kReset << (integrated ? r2r::cli::tr(" 已自动登记，无需重复修改。\n") : r2r::cli::tr(" 声明它。\n"))
              << (d.kind == "replica-stage"
                  ? r2r::cli::tr("  3. 在 services 中绑定 ") + py_str(d.id) + r2r::cli::tr("，连接流端口并设置 scheduling.enabled: true。\n")
                  : (d.kind=="arbiter" || d.kind=="model-arbiter")
                  ? r2r::cli::tr("  3. 在任务 arbitrators.<名称>.primitive 绑定 ") + py_str(d.id) + r2r::cli::tr("，入口填写 arbiter: <名称>。\n")
                  : r2r::cli::tr("  3. 在 tasks.yaml 里用 action: ") + py_str(d.id) + r2r::cli::tr(" 引用。\n"))
              << r2r::cli::tr("  4. 提交前跑 ") << kCyan << r2r::cli::tr("r2r lint --config <你的配置>") << kReset
              << r2r::cli::tr(" 复检对齐。\n")
              << r2r::cli::tr("  5. 分发：r2r pack ") << fpath.string() << r2r::cli::tr("；目标机 r2r install <归档>.tar.gz。\n")
              << r2r::cli::tr("     本机安装也可使用 r2r install ") << fpath.string() << r2r::cli::tr(" --dir <目标原语目录>。\n");
    if(d.kind=="arbiter" || d.kind=="model-arbiter") {
        std::cout << r2r::cli::tr("  仲裁器绑定：arbitrators.main.primitive: ") << d.id << "\n"
                  << r2r::cli::tr("  意图入口使用 arbiter: main；模型参数使用 arbitrators.main.params.model。\n");
    } else if (d.task_service) {
        std::cout << r2r::cli::tr("  直接调用使用 action/params；共享模型使用 services.<id>.primitive 与调用者 service/request。\n")
                  << r2r::cli::tr("  可生成共享任务：r2r new task --id my_task --service model:") << d.id
                  << " --call infer:model --request infer:prompt=hello\n";
    } else if (!d.operation_protocol.empty()) {
        std::cout << r2r::cli::tr("  操作模板未实现时只报告失败；填好动作与资源清理后，使用 task.operations.steps 接入。\n")
                  << r2r::cli::tr("  可生成任务：r2r new task --operations --id my_task --step action:") << d.id << "\n";
    }
    if (!d.environment.empty()) {
        std::cout << r2r::cli::tr("  5. 该原语属命名环境 '") << d.environment
                  << r2r::cli::tr("'，daemon 需重启才会重新扫描发现它。\n");
    }
    return 0;
}

// ---------------------------------------------------------------------------
// flag Parsing
// ---------------------------------------------------------------------------
namespace {

void print_primitive_usage() {
    std::cout <<
        r2r::cli::tr("用法: r2r new primitive [ID] [选项]\n"
        "\n"
        "  生成 Python 文件/目录包或 C++ SDK 工程，校验声明后保存。\n"
        "  不带 ID 且在终端里运行时进入 menuconfig 式向导。\n"
        "\n"
        "选项:\n"
        "  --kind auto|execute|handler|stream|arbiter|model-arbiter|replica-stage  选择接口模板（默认 auto）\n"
        "  --monitor                           为 Python 仲裁器生成主动监测方法\n"
        "  --request-schema JSON|@FILE          本次请求的对象契约\n"
        "  --result-channels JSON|@FILE         命名返回通道列表\n"
        "  --config-schema JSON|@FILE           可修改实例配置契约\n"
        "  --lang python|cpp                   默认 python；cpp 使用独立 SDK 生成精简包及开发说明\n"
        "  --cost FLOAT                        估计成本 0.0~1.0（默认 0.5）\n"
        "  --summary TEXT                      一行能力说明\n"
        "  --arg NAME:TYPE[=DEFAULT][:SUMMARY] 声明参数（可多次）\n"
        "                                      TYPE ∈ string|int|float|bool|array|object|any\n"
        "                                      NAME 后加 '!' 表示必填（如 target!:string）\n"
        "  --enum NAME=v1,v2,...               给已声明的参数 NAME 附枚举取值\n"
        "  --input NAME[:TYPE][:SUMMARY]       声明输入流端口（可多次）；TYPE 为 ROS2 消息类型\n"
        "                                      （如 sensor_msgs/msg/Image），省略 = r2r_msgs/msg/Bytes\n"
        "  --output NAME[:TYPE][:SUMMARY]      声明输出流端口（可多次）\n"
        "  --rpc-input NAME[:TYPE][:SUMMARY]   声明 rpc/blob 输入端口（可多次）；\n"
        "                                      骨架生成 get_blob(port=) 示例\n"
        "  --rpc-output NAME[:TYPE][:SUMMARY]  声明 rpc/blob 输出端口（可多次）；\n"
        "                                      骨架生成 add_return_blob(port=) 示例\n"
        "  --emit NAME[:SUMMARY]               声明发出的信号（可多次）\n"
        "  --wait NAME[:SUMMARY]               声明等待的信号（可多次）\n"
        "  --node-req KEY=VALUE                节点要求（可多次，如 type=VisionSensor）\n"
        "  --compatible VENDOR[/PRODUCT]       适配机型（可多次/逗号分隔）；只写厂商=该厂商全系，\n"
        "                                      不写=不限机型。调度只派给 manifest robot 匹配的节点\n"
        "  --resident                          持续采集/发布：保留普通 while 循环\n"
        "  --service                           可选 serve 接口：同一原语可普通执行或作为共享服务\n"
        "  --operation                         常驻操作：初始化/READY/取请求/报告单次结果\n"
        "                                      默认不加选项为一次性原语；以上三种模式互斥\n"
        "  --version VER                       原语版本（必填，缺省 0.1.0）；写进 spec，\n"
        "                                      list/describe 可见\n"
        "  --author NAME                       原语作者（缺省取已有 ID 后缀、git user.name、$USER）；\n"
        "                                      新建时只含 ASCII 字母数字，自动拼接 ID__author\n"
        "  --official                          创建无作者后缀的官方原语；author 为展示名称\n"
        "  --package                           生成包形态（目录 R2R_A_B/，含 __init__.py +\n"
        "                                      primitive.py + r2r_package.yaml + README + assets/），\n"
        "                                      用于带内部模块/资源/文档的复杂原语；缺省为单文件\n"
        "  --environment ENV                   命名环境：写 spec.environment 并落盘到\n"
        "                                      venvs/ENV/primitives/（须先 r2r env create ENV）\n"
        "  --dir DIR                           落盘目录（最高优先，覆盖 --environment/config）\n"
        "  --config PATH                       从 daemon 配置推导原语目录\n"
        "  --force                             校验通过后替换；失败保留原内容\n"
        "\n"
        "  生成的 spec 恒含 inputs/outputs/waits/emits 四字段（未声明则为空 []）。\n"
        "\n"
        "示例:\n"
        "  r2r new primitive                       # 进入向导（推荐）\n"
        "  r2r new primitive R2R.Demo.Hello \\\n"
        "      --summary \"打招呼\" --arg who:string=world --dir primitives/python\n"
        "  r2r new primitive R2R.Vision.Detect --arg conf:float=0.5:\"置信度阈值\" \\\n"
        "      --arg mode!:string --enum mode=fast,accurate --node-req type=VisionSensor\n"
        "  r2r new primitive R2R.Sig.Ping \\\n"
        "      --emit done:\"完成\" --wait start:\"启动\" --config config/r2r_config.yaml\n"
        "  r2r new primitive R2R.Vision.Track --package \\\n"
        "      --summary \"多目标跟踪\" --dir primitives/python   # 生成包目录，资源放 assets/\n");
}

// Simplicity: does not support transposition,
// If you want to use a colon in the summary, please use the guide (where you enter by field, no separator).
std::vector<std::string> split_colon(const std::string& s, size_t max_parts) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (parts.size() + 1 < max_parts) {
        auto pos = s.find(':', start);
        if (pos == std::string::npos) break;
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    parts.push_back(s.substr(start));
    return parts;
}

// Parsing --arg Name[!]: TYPE[=DFAULT][:SUMMARY]
bool parse_arg_spec(const std::string& s, ArgDraft& out, std::string& err) {
    auto colon = s.find(':');
    if (colon == std::string::npos) {
        err = r2r::cli::tr("参数格式应为 NAME:TYPE[=DEFAULT][:SUMMARY]，缺 ':' —— ") + s;
        return false;
    }
    out.name = s.substr(0, colon);
    // End '! ' means mandatory
    if (!out.name.empty() && out.name.back() == '!') {
        out.required = true;
        out.name.pop_back();
    }
    std::string rest = s.substr(colon + 1);
    // rest = TYPE[=DEFAULT][:SUMMARY]
    std::string type_default = rest;
    size_t sc=std::string::npos; int depth=0; char quote=0; bool escaped=false;
    for(size_t index=0;index<rest.size();++index) {
        char ch=rest[index];
        if(quote) { if(escaped)escaped=false; else if(ch=='\\')escaped=true; else if(ch==quote)quote=0; continue; }
        if(ch=='\'' || ch=='"')quote=ch;
        else if(ch=='[' || ch=='{' || ch=='(')++depth;
        else if(ch==']' || ch=='}' || ch==')')--depth;
        else if(ch==':' && depth==0 && rest.compare(index,3,"://")!=0){sc=index;break;}
    }
    if (sc != std::string::npos) {
        type_default = rest.substr(0, sc);
        out.summary = rest.substr(sc + 1);
    }
    auto eq = type_default.find('=');
    if (eq == std::string::npos) {
        out.type = type_default;
    } else {
        out.type = type_default.substr(0, eq);
        out.default_literal = type_default.substr(eq + 1);
    }
    if (out.name.empty()) { err = r2r::cli::tr("参数名为空: ") + s; return false; }
    if (out.type.empty()) { err = r2r::cli::tr("参数类型为空: ") + s; return false; }
    return true;
}

// Parsing --input/-outputNAME[:TYPE][:SUMMARY]. method is separated by flag port
// --rpc-input/--rpc-output, do not occupy the slot and avoid SUMMARY.
// Port type: 0.6.0 mandatory declaration (undeclared port subtask refused under strict). Do not write = r2r_msgs/msg/Bytes (non-binding structure);
// The old short name (Image/bytes/JSON...) and the pkg/Name are standardized into full names, and the resulting spec can directly pass the lint.
std::string scaffold_port_type(const std::string& t) {
    if (t.empty()) return "r2r_msgs/msg/Bytes";
    return r2r::core::normalize_type_name(t).full;
}

PortDraft parse_port_spec(const std::string& s, const std::string& method = "stream") {
    PortDraft p;
    auto parts = split_colon(s, 3);
    p.name = parts.size() > 0 ? parts[0] : "";
    p.data_type = scaffold_port_type(parts.size() > 1 ? parts[1] : "");
    if (parts.size() > 2) p.summary = parts[2];
    p.method = method;
    return p;
}

// Parsing --emit/-waitNAME [:SUMMARY]
SignalDraft parse_signal_spec(const std::string& s) {
    SignalDraft sig;
    auto parts = split_colon(s, 2);
    sig.name = parts.size() > 0 ? parts[0] : "";
    if (parts.size() > 1) sig.summary = parts[1];
    return sig;
}

}  // namespace

// ---------------------------------------------------------------------------
// new primitive sub-command
// ---------------------------------------------------------------------------
static int cmd_new_primitive(const std::vector<std::string>& args) {
    PrimitiveDraft d;
    std::string lang="python";
    std::string requested_kind;
    int mode_flags=0;
    std::string dir_override;
    std::string config_path;
    bool force = false;
    bool have_id = false;
    bool requested_resident = false, requested_operation = false, requested_service = false, explicit_operation = false;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto need = [&](const char* opt) -> std::string {
            if (i + 1 >= args.size()) {
                std::cerr << r2r::cli::tr("选项 ") << opt << r2r::cli::tr(" 需要一个值\n");
                std::exit(2);
            }
            return args[++i];
        };
        if (a == "-h" || a == "--help") { print_primitive_usage(); return 0; }
        else if (a == "--cost") {
            const auto raw=need("--cost"); size_t used=0;
            d.cost=std::stod(raw,&used);
            if(used!=raw.size() || !std::isfinite(d.cost)) throw std::invalid_argument("--cost requires a finite number");
        }
        else if (a == "--lang") {
            lang=need("--lang");
            if(lang!="python" && lang!="cpp"){std::cerr<<"--lang must be python or cpp\n";return 2;}
        }
        else if (a == "--kind") requested_kind=need("--kind");
        else if(a=="--monitor")d.monitor=true;
        else if(a=="--request-schema" || a=="--result-channels" || a=="--config-schema") {
            const auto key=a=="--request-schema"?"request_schema":a=="--result-channels"?"result_channels":"config_schema";
            d.interface_spec[key]=scaffold_json(need(a.c_str()));
        }
        else if (a == "--summary") d.summary = need("--summary");
        else if (a == "--arg") {
            ArgDraft ad; std::string err;
            if (!parse_arg_spec(need("--arg"), ad, err)) { std::cerr << err << "\n"; return 2; }
            d.args.push_back(ad);
        }
        else if (a == "--input") d.inputs.push_back(parse_port_spec(need("--input")));
        else if (a == "--output") d.outputs.push_back(parse_port_spec(need("--output")));
        else if (a == "--rpc-input") d.inputs.push_back(parse_port_spec(need("--rpc-input"), "rpc"));
        else if (a == "--rpc-output") d.outputs.push_back(parse_port_spec(need("--rpc-output"), "rpc"));
        else if (a == "--emit") d.emits.push_back(parse_signal_spec(need("--emit")));
        else if (a == "--wait") d.waits.push_back(parse_signal_spec(need("--wait")));
        else if (a == "--enum") {
            // --enum NAME =v1, v2, attached to the declared parameter of the same name
            std::string spec = need("--enum");
            auto eq = spec.find('=');
            if (eq == std::string::npos) {
                std::cerr << r2r::cli::tr("--enum 格式应为 NAME=v1,v2,...\n"); return 2;
            }
            std::string aname = spec.substr(0, eq);
            std::string vals = spec.substr(eq + 1);
            ArgDraft* target = nullptr;
            for (auto& ad : d.args) if (ad.name == aname) target = &ad;
            if (!target) {
                std::cerr << r2r::cli::tr("--enum 指向的参数未声明（请先 --arg ") << aname << ":...）\n";
                return 2;
            }
            size_t start = 0;
            while (start <= vals.size()) {
                auto comma = vals.find(',', start);
                std::string v = vals.substr(start, comma == std::string::npos
                                                        ? std::string::npos : comma - start);
                if (!v.empty()) target->enum_values.push_back(v);
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        }
        else if (a == "--node-req") {
            std::string kv = need("--node-req");
            auto eq = kv.find('=');
            if (eq == std::string::npos) {
                std::cerr << r2r::cli::tr("--node-req 格式应为 KEY=VALUE\n"); return 2;
            }
            d.node_requirements[kv.substr(0, eq)] = kv.substr(eq + 1);
        }
        else if (a == "--compatible") {
            std::string v = need("--compatible");
            size_t start = 0;
            while (start <= v.size()) {
                size_t comma = v.find(',', start);
                std::string seg = v.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (seg.empty()) { std::cerr << r2r::cli::tr("--compatible 包含空的型号条目") << "\n"; return 2; }
                if (seg[0] == '/') { std::cerr << r2r::cli::tr("--compatible 缺厂商: ") << seg << "\n"; return 2; }
                d.compatible.push_back(seg);
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        }
        else if (a == "--resident") { ++mode_flags;d.resident = true; requested_resident = true; }
        else if (a == "--service") { ++mode_flags;requested_service=true; d.task_service = true; d.resident = false; d.operation_protocol = "r2r.operation.v1"; requested_operation = true; }
        else if (a == "--operation") { ++mode_flags;explicit_operation=true; d.resident = true; d.operation_protocol = "r2r.operation.v1"; requested_operation = true; }
        else if (a == "--version") d.version = need("--version");
        else if (a == "--author") {
            d.author = need("--author");
            if (d.author.empty()) { std::cerr << r2r::cli::tr("--author 不能为空\n"); return 2; }
        }
        else if (a == "--official") d.official = true;
        else if (a == "--package") d.package = true;
        else if (a == "--environment") d.environment = need("--environment");
        else if (a == "--dir") dir_override = need("--dir");
        else if (a == "--config") config_path = need("--config");
        else if (a == "--force") force = true;
        else if (!a.empty() && a[0] == '-') {
            std::cerr << r2r::cli::tr("未知选项: ") << a << r2r::cli::tr("（用 --help）\n");
            return 2;
        }
        else { if(have_id)throw std::invalid_argument("unexpected argument: "+a);d.id = a; have_id = true; }  // Location Parameter = ID
    }

    if(!requested_kind.empty()) {
        if(mode_flags)throw std::invalid_argument("--kind cannot be combined with --resident/--service/--operation");
        select_primitive_kind(d,requested_kind);
    }
    if(lang=="cpp" && d.monitor)throw std::invalid_argument("--monitor uses the Python monitoring adapter");
    if(lang=="cpp" && d.kind=="model-arbiter")
        throw std::invalid_argument("model-arbiter uses the Python model adapter; C++ supports --kind arbiter for custom policies");
    if (requested_resident && requested_operation) {
        std::cerr << r2r::cli::tr("--resident（持续采集/发布）与 --operation（请求式操作）不能同时使用\n");
        return 2;
    }

    // Use default values for metadata defaults: flag does not give them (prefills in the wizard, with modifications).
    fill_default_metadata(d);

    // No ID and TTY → Insert Wizard
    bool tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    if (!have_id) {
        if (!tty) {
            std::cerr << r2r::cli::tr("未提供原语 ID，且当前非终端（无法进入向导）。\n"
                         "请用 flag 形式，例如:\n"
                         "  r2r new primitive R2R.Demo.Hello --summary \"...\" --dir primitives/python\n");
            return 2;
        }
        if (!run_primitive_wizard(d)) {
            std::cout << r2r::cli::tr("已取消。\n");
            return 0;
        }
    }

    if(requested_service && explicit_operation)throw std::invalid_argument("--service and --operation are mutually exclusive");
    if(lang=="cpp" && (d.monitor || d.kind=="model-arbiter"))throw std::invalid_argument("Python-only model/monitor template; C++ supports custom --kind arbiter");
    // Deciding to set a directory: --dir first, second --config extrapolation, lastly default relative path.
    // Droptable directory priority: --dir > --environment > --config > detect.
    if(lang=="cpp" && d.kind=="replica-stage")throw std::invalid_argument("replica-stage generates a Python decorator template; C++ whole-primitive replicas use scheduling contracts");
    if(lang=="cpp" && !d.environment.empty())throw std::invalid_argument("C++ primitives cannot select a Python environment");
    std::string out_dir = dir_override;
    // Named Environment (3b): environment is not empty venvs/<env>/primitives/ (the directory is the environment)
    // The directory must already exist. The list does not triggerCONFLICT_ENV_DIR
    // (constructed by r2r env create), otherwise misdirection to avoid spilling the primitive into an uninitiated environment.
    if (out_dir.empty() && !d.environment.empty()) {
        fs::path env_prim = fs::path("venvs") / d.environment / "primitives";
        r2r::project::ProjectManifest project;std::string project_root;
        std::string selected_config=config_path;
        if(r2r::project::load_project(fs::current_path().string(),project,project_root)) {
            env_prim=fs::path(project_root)/"venvs"/d.environment/"primitives";
            if(selected_config.empty())selected_config=(fs::path(project_root)/project.config_rel).string();
        }
        if(!selected_config.empty()) {
            const auto config=r2r::core::RuntimeConfig::load(selected_config);
            for(const auto& env:config.extensions.environments)if(env.name==d.environment)env_prim=env.primitive_dir;
        }
        if (!fs::exists(env_prim)) {
            std::cerr << r2r::cli::tr("环境 '") << d.environment << r2r::cli::tr("' 的目录不存在: ") << env_prim.string()
                      << r2r::cli::tr("\n先跑 `r2r env create ") << d.environment
                      << r2r::cli::tr("`，或用 --dir 手动指定目录。\n");
            return 2;
        }
        out_dir = env_prim.string();
    }
    if (out_dir.empty() && !config_path.empty()) {
        try {
            auto rc = r2r::core::RuntimeConfig::load(config_path);
            out_dir = lang=="cpp" ? rc.extensions.cpp_primitive_dir : rc.extensions.python_primitive_dir;
        } catch (const std::exception& e) {
            std::cerr << r2r::cli::tr("加载配置失败: ") << e.what() << "\n";
            return 2;
        }
    }
    if (out_dir.empty()) out_dir = r2r::project::default_primitive_directory(lang);
    if (out_dir.empty()) {
        // Common layout: search for current directories
        for (const auto& cand : lang=="cpp" ? std::vector<std::string>{"primitives/cpp","../primitives/cpp"} : std::vector<std::string>{"primitives/python","../primitives/python"}) {
            if (fs::exists(cand)) { out_dir = cand; break; }
        }
    }

    if(out_dir.empty())out_dir=lang=="cpp"?"primitives/cpp":"primitives/python";
    return lang=="cpp" ? write_cpp_primitive(d,out_dir,force) : write_primitive(d, out_dir, force);
}

// ---------------------------------------------------------------------------
// Directory Parsing: Scanning directories of existing primitives (for new task to select primitive / edit primitive to find files by id)
// Priority: Visible --primitives-dir > --config extrapolates > detection of common layouts.
// ---------------------------------------------------------------------------
static std::string resolve_primitives_dir(const std::string& explicit_dir,
                                          const std::string& config_path) {
    if (!explicit_dir.empty()) return explicit_dir;
    if (!config_path.empty()) {
        try {
            auto rc = r2r::core::RuntimeConfig::load(config_path);
            if (!rc.extensions.python_primitive_dir.empty())
                return rc.extensions.python_primitive_dir;
        } catch (const std::exception& e) {
            std::cerr << r2r::cli::tr("加载配置失败: ") << e.what() << "\n";
        }
    }
    const auto project_directory=r2r::project::default_primitive_directory("python");
    if(!project_directory.empty())return project_directory;
    for (const char* cand : {"primitives/python", "../primitives/python"})
        if (fs::exists(cand)) return cand;
    return "";
}

// Common: Write text to a document, and bring conflict /--force processing and build directory. Returns 0 successfully.
static int write_text_file(const fs::path& fpath, const std::string& content, bool force) {
    std::error_code ec;
    if (fpath.has_parent_path() && !fs::exists(fpath.parent_path())) {
        fs::create_directories(fpath.parent_path(), ec);
        if (ec) { std::cerr << kRed << r2r::cli::tr("创建目录失败: ") << fpath.parent_path().string()
                            << " (" << ec.message() << ")" << kReset << "\n"; return 2; }
    }
    if (fs::exists(fpath) && !force) {
        std::cerr << kYellow << r2r::cli::tr("文件已存在: ") << fpath.string() << kReset << "\n"
                  << r2r::cli::tr("  加 --force 覆盖，或换一个 ID/路径。\n");
        return 1;
    }
    r2r::cli::atomic_write(fpath, content, force);
    return 0;
}

// ---------------------------------------------------------------------------
// new task sub-command
// ---------------------------------------------------------------------------
static void print_task_usage() {
    std::cout <<
        r2r::cli::tr("用法: r2r new task [选项]\n"
        "\n"
        "  生成任务文件 <task_id>_tasks.yaml，支持原语、共享服务、组合服务和具名仲裁。\n"
        "  数据引用自动建立依赖；depends_on 控制完成顺序，waits 表达信号条件。\n"
        "  不带步骤且在终端里运行时进入向导（推荐）。\n"
        "\n"
        "选项:\n"
        "  --service ID:PRIMITIVE      声明 task.services 共享实例；原语须实现 serve\n"
        "  --service-scheduling ID:JSON   Shared service scheduling: {\"enabled\":true}\n"
        "  --call STEP:SERVICE        添加共享服务调用步骤，引用服务 ID（兼容原 step_id）\n"
        "  --request STEP:KEY=JSON     设置单次调用参数（字符串可直接输入）\n"
        "  --operations                        简洁常驻操作序列；不生成 roles/waits/channel/入口原语\n"
        "  --template dag|service|composed-service|arbitration  任务模板\n"
        "  --from FILE                从已有单任务 YAML/JSON 生成新任务\n"
        "  --arbiter ID:PRIMITIVE     声明具名仲裁器\n"
        "  --arbiter-param ID:KEY=JSON|@FILE  仲裁器初始化参数\n"
        "  --intent STEP:ARBITER      将步骤绑定到具名仲裁器\n"
        "  --composed-service ID:JSON|@FILE  导入组合服务定义\n"
        "  --data-source NAME:JSON|@FILE  声明标准输入输出或数据源\n"
        "  --bind-input STEP:PORT=VARIABLE   输入端口绑定\n"
        "  --bind-output STEP:PORT=VARIABLE  输出端口绑定\n"
        "  --background STEP          后台执行持续采集步骤\n"
        "  --depends-on STEP:UPSTREAM  控制依赖，数据引用自动建依赖\n"
        "  --request-schema JSON|@FILE  composed-service 的公共请求契约\n"
        "  --result JSON|@FILE        composed-service 的公开结果映射\n"
        "  --input JSON|@FILE         任务输入（组合模板转为调用请求）\n"
        "  --id ID                    任务 ID（文件名 <ID>_tasks.yaml）\n"
        "  --name TEXT                任务展示名\n"
        "  --step ID:ACTION[:ROLE]    新增步骤（可多次）；ACTION=原语 id\n"
        "  --param STEP:KEY=VALUE     给步骤 STEP 设参数（可多次）\n"
        "  --wait STEP:WKEY=UP[,UP2...]  步骤 STEP 的 waits[WKEY] 连上游（可多次）\n"
        "                             多上游逗号分隔=AND；前缀 or: 表示 OR\n"
        "                             例：--wait c:start=a,b  或  --wait c:start=or:a,b\n"
        "  --primitives-dir DIR       扫描已有原语的目录（供向导选原语）\n"
        "  --out-dir DIR              输出目录（默认工程配置目录，独立运行按当前目录推导）\n"
        "  --config PATH              从 daemon 配置推导原语目录\n"
        "  --force                    已存在时覆盖\n"
        "\n"
        "示例:\n"
        "  r2r new task                                  # 进入向导（推荐）\n"
        "  r2r new task --id t1 --step s1:R2R.Math.Add --param s1:a=2 --param s1:b=3 --out-dir /tmp\n");
}

static int cmd_new_task(const std::vector<std::string>& args) {
    TaskDraft d;
    std::string primitives_dir_override, out_dir_override, config_path;
    bool force = false;
    bool have_steps_from_flags = false;

    auto find_step = [&](const std::string& id) -> TaskStepDraft* {
        for (auto& s : d.steps) if (s.step_id == id) return &s;
        return nullptr;
    };

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto need = [&](const char* opt) -> std::string {
            if (i + 1 >= args.size()) { std::cerr << r2r::cli::tr("选项 ") << opt << r2r::cli::tr(" 需要一个值\n"); std::exit(2); }
            return args[++i];
        };
        if (a == "-h" || a == "--help") { print_task_usage(); return 0; }
        else if (a == "--id") d.id = need("--id");
        else if (a == "--name") d.name = need("--name");
        else if (a=="--template") d.task_template=need("--template");
        else if(a=="--from") {
            const auto path=need("--from");
            if(fs::file_size(path)>1024*1024)throw std::invalid_argument("task template exceeds 1 MiB");
            const auto document=YAML::LoadFile(path);
            d.base_plan=task_yaml_value(document);
            if(d.base_plan.contains("tasks")) {
                if(!d.base_plan["tasks"].is_array() || d.base_plan["tasks"].size()!=1)throw std::invalid_argument("--from requires exactly one task");
                d.base_plan=d.base_plan["tasks"][0].get<nlohmann::json>();
            }
            if(!d.base_plan.is_object())throw std::invalid_argument("--from requires a task mapping");
            if(d.id.empty())d.id=d.base_plan.value("id",std::string());
            have_steps_from_flags=true;
        }
        else if(a=="--arbiter") {
            const auto parts=split_colon(need("--arbiter"),2);
            if(parts.size()!=2 || parts[0].empty() || parts[1].empty())throw std::invalid_argument("--arbiter requires ID:PRIMITIVE");
            if(d.arbitrators.contains(parts[0]))throw std::invalid_argument("duplicate arbiter: "+parts[0]);
            d.arbitrators[parts[0]]={{"primitive",parts[1]}};
        }
        else if(a=="--arbiter-param") {
            const auto raw=need("--arbiter-param");const auto colon=raw.find(':'),eq=raw.find('=');
            if(colon==std::string::npos || eq==std::string::npos || eq<=colon+1 || !d.arbitrators.contains(raw.substr(0,colon)))throw std::invalid_argument("--arbiter-param requires declared ID:KEY=JSON");
            d.arbitrators[raw.substr(0,colon)]["params"][raw.substr(colon+1,eq-colon-1)]=scaffold_json(raw.substr(eq+1));
        }
        else if(a=="--intent" || a=="--depends-on") {
            const auto parts=split_colon(need(a.c_str()),2);
            if(parts.size()!=2 || parts[0].empty() || parts[1].empty())throw std::invalid_argument(a+" requires STEP:TARGET");
            if(a=="--intent")d.intent_bindings[parts[0]]=parts[1];
            else d.dependencies[parts[0]]=parts[1];
        }
        else if(a=="--composed-service") {
            const auto parts=split_colon(need("--composed-service"),2);
            if(parts.size()!=2 || parts[0].empty())throw std::invalid_argument("--composed-service requires ID:JSON|@FILE");
            if(d.service_definitions.contains(parts[0]))throw std::invalid_argument("duplicate service: "+parts[0]);
            d.service_definitions[parts[0]]=scaffold_json(parts[1]);
            if(!d.service_definitions[parts[0]].contains("steps"))throw std::invalid_argument("composed service requires steps");
        }
        else if(a=="--data-source") {
            const auto parts=split_colon(need("--data-source"),2);
            if(parts.size()!=2 || parts[0].empty())throw std::invalid_argument("--data-source requires NAME:JSON|@FILE");
            if(d.data_sources.contains(parts[0]))throw std::invalid_argument("duplicate data source: "+parts[0]);
            d.data_sources[parts[0]]=scaffold_json(parts[1]);
        }
        else if(a=="--request-schema")d.flow_schema=scaffold_json(need("--request-schema"));
        else if(a=="--result")d.flow_result=scaffold_json(need("--result"));
        else if(a=="--input")d.input=scaffold_json(need("--input"));
        else if (a == "--operations") d.operations = true;
        else if (a == "--primitives-dir") primitives_dir_override = need("--primitives-dir");
        else if (a == "--out-dir") out_dir_override = need("--out-dir");
        else if (a == "--config") config_path = need("--config");
        else if (a == "--force") force = true;
        else if (a == "--step") {
            // STEP_ID:ACTION[:ROLE]
            std::string v = need("--step");
            auto parts = split_colon(v, 3);
            if (parts.size() < 2 || parts[0].empty() || parts[1].empty()) {
                std::cerr << r2r::cli::tr("--step 格式应为 STEP_ID:ACTION[:ROLE]\n"); return 2;
            }
            TaskStepDraft s;
            s.step_id = parts[0]; s.action = parts[1];
            if (parts.size() > 2 && !parts[2].empty()) s.role = parts[2];
            d.steps.push_back(s);
            have_steps_from_flags = true;
        }
        else if (a == "--service") {
            const auto parts = split_colon(need("--service"), 2);
            if (parts.size()!=2 || parts[0].empty() || parts[1].empty()) { std::cerr << "--service requires ID:PRIMITIVE\n"; return 2; }
            TaskStepDraft step; step.step_id=parts[0]; step.action=parts[1]; step.service_owner=true;
            d.steps.push_back(step); have_steps_from_flags=true;
        }
        else if (a == "--call") {
            const auto value = need("--call"); const auto parts = split_colon(value, 2);
            if (parts.size()!=2 || parts[0].empty() || parts[1].empty()) { std::cerr << "--call requires STEP:SERVICE\n"; return 2; }
            TaskStepDraft step; step.step_id=parts[0]; step.service=parts[1]; d.steps.push_back(step); have_steps_from_flags=true;
        }
        else if(a=="--service-scheduling") {
            const auto parts=split_colon(need("--service-scheduling"),2);
            auto step=parts.size()==2?find_step(parts[0]):nullptr;
            if(!step || !step->service_owner)throw std::invalid_argument("--service-scheduling requires declared SERVICE:JSON");
            step->scheduling=scaffold_json(parts[1]);
        }
        else if(a=="--bind-input" || a=="--bind-output") {
            const auto raw=need(a.c_str());const auto colon=raw.find(':'),eq=raw.find('=');
            if(colon==std::string::npos || eq==std::string::npos || eq<=colon+1 || eq+1>=raw.size())throw std::invalid_argument(a+" requires STEP:PORT=VARIABLE");
            auto step=find_step(raw.substr(0,colon));
            if(!step)throw std::invalid_argument("port binding requires a declared step or service");
            auto& ports=a=="--bind-input"?step->inputs:step->outputs;
            ports[raw.substr(colon+1,eq-colon-1)]=raw.substr(eq+1);
        }
        else if(a=="--background") {
            auto step=find_step(need("--background"));
            if(!step || step->service_owner)throw std::invalid_argument("--background requires an executable step");
            step->background=true;
        }
        else if (a == "--request") {
            const auto value=need("--request"); const auto colon=value.find(':'), eq=value.find('=');
            if (colon==std::string::npos || eq==std::string::npos || eq<=colon+1) { std::cerr << "--request requires STEP:KEY=JSON\n"; return 2; }
            auto step=find_step(value.substr(0,colon));
            if (!step || step->service.empty()) { std::cerr << "--request requires a declared --call step\n"; return 2; }
            auto raw=value.substr(eq+1); auto parsed=nlohmann::json::parse(raw,nullptr,false);
            step->request[value.substr(colon+1,eq-colon-1)]=parsed.is_discarded()?nlohmann::json(raw):parsed;
        }
        else if (a == "--param") {
            // STEP:KEY=VALUE
            std::string v = need("--param");
            auto colon = v.find(':'); auto eq = v.find('=');
            if (colon == std::string::npos || eq == std::string::npos || eq <= colon+1) {
                std::cerr << r2r::cli::tr("--param 格式应为 STEP:KEY=VALUE\n"); return 2;
            }
            std::string sid = v.substr(0, colon);
            std::string key = v.substr(colon + 1, eq - colon - 1);
            std::string val = v.substr(eq + 1);
            TaskStepDraft* s = find_step(sid);
            if (!s) { std::cerr << r2r::cli::tr("--param 指向未声明的步骤: ") << sid << "\n"; return 2; }
            s->params[key] = val;
        }
        else if (a == "--wait") {
            // STEP:WKEY=UPSTREAM
            std::string v = need("--wait");
            auto colon = v.find(':'); auto eq = v.find('=');
            if (colon == std::string::npos || eq == std::string::npos || eq <= colon+1) {
                std::cerr << r2r::cli::tr("--wait 格式应为 STEP:WKEY=UPSTREAM\n"); return 2;
            }
            std::string sid = v.substr(0, colon);
            std::string wkey = v.substr(colon + 1, eq - colon - 1);
            std::string up = v.substr(eq + 1);
            TaskStepDraft* s = find_step(sid);
            if (!s) { std::cerr << r2r::cli::tr("--wait 指向未声明的步骤: ") << sid << "\n"; return 2; }
            // UPSTREAM supports multi-upstream: comma-separated =AND; prefixed "or:" for OR.
            // Repeats that --wait the same wkey adds upstream (using the existing combination model).
            if(up.empty()) { std::cerr << "--wait requires an upstream step\n"; return 2; }
            WaitDep& dep = s->waits[wkey];
            if (up.rfind("or:", 0) == 0) { dep.use_or = true; up = up.substr(3); }
            size_t start = 0;
            while (start <= up.size()) {
                auto comma = up.find(',', start);
                std::string one = up.substr(start, comma == std::string::npos
                                                        ? std::string::npos : comma - start);
                if(one.empty())throw std::invalid_argument("--wait contains an empty upstream");
                dep.upstreams.push_back(one);
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        }
        else if (!a.empty() && a[0] == '-') {
            std::cerr << r2r::cli::tr("未知选项: ") << a << r2r::cli::tr("（用 --help）\n"); return 2;
        }
        else if (d.id.empty()) d.id = a;  // Position Parameter = Task ID
        else { std::cerr << r2r::cli::tr("多余的位置参数: ") << a << "\n"; return 2; }
    }

    std::string primitives_dir = resolve_primitives_dir(primitives_dir_override, config_path);

    // No step and TTY → Wizard
    bool tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    if (!have_steps_from_flags && d.steps.empty() && !d.base_plan.contains("steps")) {
        if (!tty) {
            std::cerr << r2r::cli::tr("未提供步骤，且当前非终端（无法进入向导）。\n"
                         "请用 flag 形式，例如:\n"
                         "  r2r new task --id t1 --step s1:R2R.Math.Add --param s1:a=2\n");
            return 2;
        }
        if (!run_task_wizard(d, primitives_dir)) { std::cout << r2r::cli::tr("已取消。\n"); return 0; }
    }

    auto errs = validate_task_draft(d);
    if (!errs.empty()) {
        std::cerr << kRed << r2r::cli::tr("任务草稿校验未通过：") << kReset << "\n";
        for (const auto& e : errs) std::cerr << "  - " << e << "\n";
        return 1;
    }

    std::string out_dir = out_dir_override;
    if(out_dir.empty() && !config_path.empty())out_dir=fs::absolute(config_path).parent_path().string();
    if (out_dir.empty()) out_dir = r2r::project::default_task_directory();
    if (out_dir.empty()) out_dir = fs::exists("config") ? "config" : ".";
    fs::path fpath = fs::path(out_dir) / (d.id + "_tasks.yaml");

    std::string yaml = generate_task_yaml(d);
    const bool existed=fs::exists(fpath);
    const auto previous=existed?r2r::cli::read_text(fpath):std::string();
    int wc = write_text_file(fpath, yaml, force);
    if (wc != 0) return wc;
    bool integrated=false;
    try { integrated=r2r::project::register_generated_task(fpath.string(),d.id); }
    catch(...) { if(existed)r2r::cli::atomic_write(fpath,previous);else fs::remove(fpath);throw; }

    std::cout << kGreen << r2r::cli::tr("✓ 已生成 ") << kReset << fpath.string() << "\n";
    std::cout << r2r::cli::tr("\n下一步：\n")
              << r2r::cli::tr("  1. 检查 ") << fpath.string() << r2r::cli::tr("（步骤/依赖/参数）。\n")
              << (d.operations
                  ? r2r::cli::tr("  2. 加载 tasks 配置并启动 daemon；应用使用 client.start_task(任务ID)、wait_ready()、submit_goal(payload)。\n")
                  : integrated ? r2r::cli::tr("  2. 启动或重载此工程后运行：r2r run ") + d.id + "\n"
                               : r2r::cli::tr("  2. 将该文件加入 daemon 的 tasks.config_path/config_paths，启动或重载后运行：r2r run ") + d.id + "\n");
    return 0;
}

// ---------------------------------------------------------------------------
// edit primitive sub-command: rewrite only @r2r.primitive(...) decorators and retain execute() text
// ---------------------------------------------------------------------------

// Positions the byte [start,end) in the source code for the @r2r.primitive(...) decoration block.
// Start with the line that starts with `@r2r.primitive`, look for the first '(', do the parenthesis depth scan.
// Skips the string font volume (`and three quotation marks ' ) and # Comment, depth to zero ' ) 'end.
// Could not close temporary folder: %s
static bool find_decorator_span(const std::string& src, size_t& start, size_t& end) {
    // Find @r2r.primitive (require that lead blanks be allowed at the beginning of the line)
    size_t pos = 0;
    size_t deco = std::string::npos;
    while (pos < src.size()) {
        size_t line_end = src.find('\n', pos);
        std::string line = src.substr(pos, (line_end == std::string::npos ? src.size() : line_end) - pos);
        size_t nb = line.find_first_not_of(" \t\r\n\v\f");
        if (nb != std::string::npos && line.compare(nb, 14, "@r2r.primitive") == 0) {
            deco = pos + nb;
            break;
        }
        if (line_end == std::string::npos) break;
        pos = line_end + 1;
    }
    if (deco == std::string::npos) return false;

    size_t open = src.find('(', deco);
    if (open == std::string::npos) return false;

    int depth = 0;
    size_t i = open;
    enum { CODE, S_SQ, S_DQ, S_TSQ, S_TDQ } st = CODE;
    for (; i < src.size(); ++i) {
        char c = src[i];
        if (st == CODE) {
            if (c == '#') {  // Line Comment: Go to End of Line
                size_t nl = src.find('\n', i);
                if (nl == std::string::npos) { i = src.size(); break; }
                i = nl; continue;
            }
            if (c == '\'' ) {
                if (src.compare(i, 3, "'''") == 0) { st = S_TSQ; i += 2; }
                else st = S_SQ;
            } else if (c == '"') {
                if (src.compare(i, 3, "\"\"\"") == 0) { st = S_TDQ; i += 2; }
                else st = S_DQ;
            } else if (c == '(') depth++;
            else if (c == ')') { depth--; if (depth == 0) { break; } }
        } else if (st == S_SQ) {
            if (c == '\\') i++;
            else if (c == '\'') st = CODE;
        } else if (st == S_DQ) {
            if (c == '\\') i++;
            else if (c == '"') st = CODE;
        } else if (st == S_TSQ) {
            if (src.compare(i, 3, "'''") == 0) { st = CODE; i += 2; }
        } else if (st == S_TDQ) {
            if (src.compare(i, 3, "\"\"\"") == 0) { st = CODE; i += 2; }
        }
    }
    if (depth != 0 || i >= src.size()) return false;  // Unclosed
    // i points to a matching ')'. Include a subsequent line change.
    size_t e = i + 1;
    if (e < src.size() && src[e] == '\n') e++;
    start = deco; end = e;
    return true;
}

static void print_edit_usage() {
    std::cout <<
        r2r::cli::tr("用法: r2r edit primitive <文件或ID> [选项]\n"
        "\n"
        "  编辑已有原语的 spec（装饰器），保留 execute() 正文不变。\n"
        "  进向导预填当前 spec，改完只重写 @r2r.primitive(...) 块。\n"
        "  执行模式只读：保留 resident / operation_protocol（含未知版本），不自动改写循环。\n"
        "\n"
        "选项:\n"
        "  --primitives-dir DIR   按 ID 查找时的原语目录\n"
        "  --config PATH          从 daemon 配置推导原语目录\n"
        "\n"
        "示例:\n"
        "  r2r edit primitive primitives/python/R2R_Vision_Detect.py\n"
        "  r2r edit primitive R2R.Vision.Detect --primitives-dir primitives/python\n");
}

static int cmd_edit_primitive(const std::vector<std::string>& args) {
    std::string target, primitives_dir_override, config_path;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto need = [&](const char* opt) -> std::string {
            if (i + 1 >= args.size()) { std::cerr << r2r::cli::tr("选项 ") << opt << r2r::cli::tr(" 需要一个值\n"); std::exit(2); }
            return args[++i];
        };
        if (a == "-h" || a == "--help") { print_edit_usage(); return 0; }
        else if (a == "--primitives-dir") primitives_dir_override = need("--primitives-dir");
        else if (a == "--config") config_path = need("--config");
        else if (!a.empty() && a[0] == '-') { std::cerr << r2r::cli::tr("未知选项: ") << a << "\n"; return 2; }
        else if (target.empty()) target = a;
        else { std::cerr << r2r::cli::tr("多余的位置参数: ") << a << "\n"; return 2; }
    }
    if (target.empty()) { std::cerr << r2r::cli::tr("缺少目标（原语文件路径或 ID）。\n"); print_edit_usage(); return 2; }

    // Parsing Target File
    fs::path fpath;
    bool is_py = target.size() > 3 && target.substr(target.size() - 3) == ".py";
    if (is_py && fs::exists(target)) {
        fpath = target;
    } else {
        std::string pdir = resolve_primitives_dir(primitives_dir_override, config_path);
        if (pdir.empty()) { std::cerr << r2r::cli::tr("无法定位原语目录（用 --primitives-dir 或 --config）。\n"); return 2; }
        fpath = fs::path(pdir) / (id_to_module(target) + ".py");
        if (!fs::exists(fpath)) { std::cerr << r2r::cli::tr("找不到原语文件: ") << fpath.string() << "\n"; return 2; }
    }

    // Extract the current spec
    std::string sj = extract_primitive_spec_json(fpath.string());
    if (sj.empty()) {
        std::cerr << kRed << r2r::cli::tr("没有可用的 Python 解释器，无法读取 spec（编辑需要它）。") << kReset << "\n";
        return 3;
    }
    if (sj.rfind("ERROR:", 0) == 0) {
        std::cerr << kRed << r2r::cli::tr("读取 spec 失败：") << kReset << sj.substr(6) << "\n"
                  << r2r::cli::tr("（该文件可能不是 @r2r.primitive 原语，未改动任何内容。）\n");
        return 3;
    }
    PrimitiveDraft d;
    try {
        auto spec = nlohmann::json::parse(sj);
        if (!spec_json_to_draft(spec, d)) throw std::runtime_error(r2r::cli::tr("spec 结构异常"));
    } catch (const std::exception& e) {
        std::cerr << kRed << r2r::cli::tr("解析 spec 失败：") << kReset << e.what() << r2r::cli::tr("（未改动文件）\n");
        return 3;
    }
    const std::string original_id = d.id;
    const bool original_resident = d.resident;
    const auto original_protocol = d.operation_protocol;

    bool tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    if (!tty) { std::cerr << r2r::cli::tr("编辑需要终端（进向导预填 spec）。\n"); return 2; }
    // The old language does not write version/author: Prefill the default value, save or complete the required fields.
    fill_default_metadata(d);

    if (!run_primitive_wizard(d)) { std::cout << r2r::cli::tr("未改动。\n"); return 0; }

    // Spec-only Editors do not allow changes to id (involving category/file name)
    if (d.id != original_id) {
        std::cerr << kRed << r2r::cli::tr("编辑模式不支持修改原语 ID（") << original_id << " → " << d.id
                  << "）。" << kReset << r2r::cli::tr("\n  改 ID 请用 `r2r new primitive` 新建。未改动文件。\n");
        return 2;
    }

    if (d.resident != original_resident || d.operation_protocol != original_protocol) {
        std::cerr << r2r::cli::tr("编辑仅修改 spec，不能变更执行模式而保留旧 execute()。请新建对应模板后显式迁移。\n");
        return 2;
    }

    // Read the original file, locate the decorator, replace it only.
    std::ifstream ifs(fpath);
    std::stringstream buf; buf << ifs.rdbuf();
    std::string src = buf.str();
    ifs.close();

    size_t start = 0, end = 0;
    if (!find_decorator_span(src, start, end)) {
        std::cerr << kRed << r2r::cli::tr("未找到 @r2r.primitive(...) 装饰器块，未改动文件。") << kReset << "\n";
        return 3;
    }

    std::ostringstream deco;
    render_decorator(deco, d);
    std::string new_src = src.substr(0, start) + deco.str() + src.substr(end);

    // Atom writing: The same directory temporary file + rename; py_compile failure rolls back (no rename).
    const auto pc = py_compile_check(new_src, fpath.string());
    if (pc != "skip" && !pc.empty()) {
        std::cerr << r2r::cli::tr("重写后的文件校验失败，原文件未改动:\n") << pc << "\n";
        return 3;
    }
    r2r::cli::atomic_write(fpath, new_src);

    std::cout << kGreen << r2r::cli::tr("✓ 已更新 spec ") << kReset << fpath.string()
              << r2r::cli::tr("（execute() 正文保留不变）\n");
    if (pc == "skip")
        std::cout << kYellow << r2r::cli::tr("  ⚠ 未找到 Python 解释器，跳过 py_compile 校验。") << kReset << "\n";
    else
        std::cout << kGreen << r2r::cli::tr("  ✓ py_compile 语法校验通过") << kReset << "\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Top entrance: r2r new <what>...
// ---------------------------------------------------------------------------
static int cmd_new_managed_action(const std::vector<std::string>& args) {
    PrimitiveDraft d;
    std::string dir = "managed-actions";
    bool force = false;
    try {
        for (size_t i = 0; i < args.size(); ++i) {
            const auto& arg = args[i];
            auto value = [&]() { if (i + 1 >= args.size()) throw std::runtime_error("missing value: " + arg); return args[++i]; };
            if (arg == "--help" || arg == "-h") {
                std::cout << "new managed-action R2R.Name [--author acme] [--version 0.1.0] [--dir managed-actions] [--official] [--force]\n";
                return 0;
            }
            if (arg == "--author") d.author = value();
            else if (arg == "--version") d.version = value();
            else if (arg == "--dir") dir = value();
            else if (arg == "--official") d.official = true;
            else if (arg == "--force") force = true;
            else if (!arg.empty() && arg[0] == '-') throw std::runtime_error("unknown option: " + arg);
            else if (d.id.empty()) d.id = arg;
            else throw std::runtime_error("unexpected argument: " + arg);
        }
        fill_default_metadata(d);
        if (auto error = prepare_primitive_identity(d); !error.empty()) throw std::runtime_error(error);
        if (!r2r::core::primitive_metadata_has_text(d.version)) throw std::runtime_error("version is required");
        fs::path root = fs::path(dir) / id_to_module(d.id);
        if (fs::exists(root) && !force) throw std::runtime_error("directory already exists: " + root.string());
        fs::create_directories(root);
        using json = nlohmann::json;
        json schema = {{"type", "object"}, {"properties", {{"value", {{"type", "string"}}}}}, {"required", {"value"}}, {"additionalProperties", false}};
        json contract = {{"input_schema", schema}, {"output_schema", schema}};
        json target = contract;
        target["factory"] = {{"module", "primitive.py"}, {"factory", "create"}};
        target["version"] = d.version;
        target["author"] = d.author;
        target["devices"] = json::array();
        target["resources"] = json::array();
        json deployment = {{"schema_version", "r2r.workflow.deployment.v1"}, {"state_dir", "state"},
            {"targets", {{d.id, target}}}, {"workflows", {{"example", {{"workflow", "workflow.json"}, {"capabilities", "capabilities.json"}, {"bindings", "bindings.json"}}}}}};
        json workflow = {{"schema_version", "r2r.workflow.v1"}, {"id", "managed_example"}, {"input_schema", schema}, {"output_schema", schema},
            {"steps", json::array({{{"id", "action"}, {"type", "call"}, {"capability", "action"}, {"inputs", {{"$ref", "input"}}}}})},
            {"outputs", {{"$ref", "steps.action"}}}};
        json binding = {{"adapter", "managed_action"}, {"config", {{"target", d.id}, {"version", d.version}}}};
        std::map<std::string, std::string> files = {
            {"deployment.json", deployment.dump(2) + "\n"}, {"workflow.json", workflow.dump(2) + "\n"},
            {"capabilities.json", json({{"schema_version", "r2r.capabilities.v1"}, {"capabilities", {{"action", contract}}}}).dump(2) + "\n"},
            {"bindings.json", json({{"schema_version", "r2r.workflow.bindings.v1"}, {"capabilities", {{"action", binding}}}}).dump(2) + "\n"},
            {"input.json", "{\"value\": \"hello\"}\n"},
            {"primitive.py", R"PY("""Managed action starter: pure computation, no device commands."""
from workflow import receipt


class ManagedPrimitive:
    def __init__(self, options):
        self.results = {}

    async def execute(self, context, inputs):
        context.verify_authority()
        # Replace with your action. Submit using context.invocation_id and check
        # context.verify_authority() at every actual device command entrance.
        # Resource objects are available through context.resource('alias').
        result = receipt(context.invocation_id, 'COMPLETED', output=inputs, stopped=True)
        self.results[context.invocation_id] = result
        return result

    async def query(self, invocation_id):
        # For physical actions, query the actual device, including after restart.
        return self.results.get(invocation_id, receipt(invocation_id, 'UNKNOWN'))

    async def cancel(self, invocation_id):
        # Return CANCELLED/stopped=True only after the device confirms quiescence.
        return await self.query(invocation_id)


def create(options):
    return ManagedPrimitive(options)
)PY"},
            {"README.md", "# " + d.id + r2r::cli::tr("\n\nPython 受管动作模板。默认实现仅回传字符串，可直接运行。\n\n"
                "启动：`r2r_daemon [节点配置] --workflow-config \"") + fs::absolute(root / "deployment.json").string() + r2r::cli::tr("\"`\n\n"
                "执行：`r2r_cli workflow run example --input \"") + fs::absolute(root / "input.json").string() + r2r::cli::tr("\" --request-key example_001 --wait --json`\n\n"
                "在 deployment.json 中声明设备、资源别名与资源描述文件，在 bindings.json 中为能力绑定资源版本和指纹。"
                "同一设备的声明必须与绑定一致，目标版本独立于作者后缀。\n\n"
                "execute/query/cancel 必须返回相同 invocation_id 的标准回执。接入物理设备时，将动作 ID 传给驱动，"
                "每次发送设备命令前校验 authority；收到停止确认后才能返回 stopped=true。"
                "重启后的 query 应查询驱动，不能只查询进程内字典。\n\n"
                "此模板由独立的受管 Worker 加载，通过 deployment 注册，不放入旧 Task 原语扫描目录。"
                "完整协议见 workflow/SERVICE.md。\n")}
        };
        for (const auto& [name, content] : files) {
            std::ofstream out(root / name);
            if (!out || !(out << content)) throw std::runtime_error("cannot write " + (root / name).string());
        }
        std::cout << "Created managed action " << d.id << " at " << root << "\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << "\n"; return 2; }
}

int run_scaffold(const std::vector<std::string>& args) {
    spdlog::set_level(spdlog::level::warn);

    if (args.empty() || args[0] == "-h" || args[0] == "--help") {
        std::cout <<
            r2r::cli::tr("用法: r2r new <对象> [选项]\n"
            "\n"
            "  primitive   生成 Python/C++ 原语骨架\n"
            "  managed-action  生成 Python 受管动作及可运行的 Workflow 部署配置\n"
            "  task        生成任务文件\n"
            "  resource    生成带版本、摘要和加载器声明的资源包\n"
            "\n"
            "跑 `r2r new primitive --help`、`r2r new task --help` 或 `r2r new resource --help` 看选项。\n");
        return args.empty() ? 2 : 0;
    }

    const std::string& what = args[0];
    std::vector<std::string> rest(args.begin() + 1, args.end());

    if (what == "primitive") return cmd_new_primitive(rest);
    if (what == "task") return cmd_new_task(rest);
    if (what == "resource") return run_new_resource(rest);
    if (what == "managed-action") return cmd_new_managed_action(rest);

    std::cerr << r2r::cli::tr("未知的新建对象: ") << what << r2r::cli::tr("（目前支持: primitive, task, resource, managed-action）\n");
    return 2;
}

// ---------------------------------------------------------------------------
// Top entrance: r2r edit <what>...
// ---------------------------------------------------------------------------
int run_edit(const std::vector<std::string>& args) {
    spdlog::set_level(spdlog::level::warn);

    if (args.empty() || args[0] == "-h" || args[0] == "--help") {
        std::cout <<
            r2r::cli::tr("用法: r2r edit <对象> [选项]\n"
            "\n"
            "  primitive   编辑已有原语的 spec（保留 execute() 正文）\n"
            "\n"
            "跑 `r2r edit primitive --help` 看完整选项。\n");
        return args.empty() ? 2 : 0;
    }

    const std::string& what = args[0];
    std::vector<std::string> rest(args.begin() + 1, args.end());

    if (what == "primitive") return cmd_edit_primitive(rest);

    std::cerr << r2r::cli::tr("未知的编辑对象: ") << what << r2r::cli::tr("（目前支持: primitive）\n");
    return 2;
}

}  // namespace r2r::scaffold

// Top level entrance for cli_main.cpp extern call (unnamed space).
int run_scaffold(const std::vector<std::string>& args) {
    try { return r2r::scaffold::run_scaffold(args); }
    catch (const std::exception& e) { std::cerr << e.what() << "\n"; return 1; }
}

int run_edit(const std::vector<std::string>& args) {
    try { return r2r::scaffold::run_edit(args); }
    catch (const std::exception& e) { std::cerr << e.what() << "\n"; return 1; }
}
