#include "cli_i18n.hpp"
#include "cli_plan_review.hpp"
// Offline alignment checks for primitive contracts, manifests and task plans.
#include "r2r/core/native_primitive.hpp"
#include "cli_files.hpp"
#include <yaml-cpp/yaml.h>
#include "r2r/core/config_loader.hpp"
#include "r2r/core/manifest_parser.hpp"
#include "r2r/core/msg_types.hpp"
#include "r2r/core/plugin_loader.hpp"
#include "r2r/core/primitive_catalog.hpp"
#include "r2r/core/primitive_factory.hpp"
#include "r2r/collab/plan_validator.hpp"
#include "r2r/collab/task_registry.hpp"

#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>
#include <spdlog/spdlog.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

// In cli_main.cpp definition, common structured issue printing.
void print_issues(const json& issues);

namespace {

struct LintOptions {
    std::string config_path;         // daemon Configuration (one with all paths, recommended)
    std::string primitives_dir;      // Overwrite python_primitive_dir
    std::string cpp_primitive_dir;   // Overwritecpp_primitive_dir
    std::string manifest_path;       // Overwrite Manifest
    std::string tasks_path;          // Overwrite Tasks
    std::string contracts_path;
    bool json_mode = false;
    bool strict = false;
    bool review = false;
};

void print_usage() {
    std::cout <<
        r2r::cli::tr("用法: r2r_cli lint [选项]\n"
        "\n"
        "  离线静态检查原语/manifest/任务配置的对齐问题（不连 daemon）。\n"
        "\n"
        "选项:\n"
        "  --config PATH           daemon 配置文件（推荐：一把带出全部路径，\n"
        "                          与 daemon 用同一套解析规则）\n"
        "  --primitives-dir DIR    Python 原语目录（覆盖 config）\n"
        "  --cpp-primitive-dir DIR C++ 原语 .so 目录（覆盖 config）\n"
        "  --manifest PATH         节点 manifest（覆盖 config）\n"
        "  --tasks PATH            任务定义 yaml（覆盖 config）\n"
        "  --contracts PATH        导出的能力快照，离线检查完整契约和消息类型\n"
        "  --strict                要求图版本 2、稳定 ID 和完整契约\n"
        "  --review                在输出中加入审核步骤与内容摘要\n"
        "  --json                  输出 JSON（供脚本消费）\n"
        "\n"
        "示例:\n"
        "  r2r_cli lint --config config/r2r_config.yaml\n"
        "  r2r_cli lint --tasks tasks.yaml --manifest node.yaml \\\n"
        "               --primitives-dir primitives/python\n");
}

// Collects all issue, and then uses severity to calculate and render them. Fields and validate_plan
// PlanIssue::to_json is a concoction, so humans can re-advertise print_issues.
struct IssueSink {
    json issues = json::array();
    std::string scope;  // Current sources, e.g. "manifest" / "task:cpp_echo_test"

    void add(const std::string& severity, const std::string& code,
             const std::string& step_id, const std::string& field,
             const std::string& message, const std::string& hint = "") {
        json it;
        it["severity"] = severity;
        it["code"] = code;
        it["step_id"] = step_id;
        it["field"] = field;
        it["message"] = message;
        it["hint"] = hint;
        if (!scope.empty()) it["scope"] = scope;
        issues.push_back(std::move(it));
    }
    void err(const std::string& code, const std::string& field, const std::string& msg,
             const std::string& hint = "") {
        add("error", code, "", field, msg, hint);
    }
    void warn(const std::string& code, const std::string& field, const std::string& msg,
              const std::string& hint = "") {
        add("warning", code, "", field, msg, hint);
    }

    size_t error_count() const {
        size_t n = 0;
        for (const auto& i : issues)
            if (i.value("severity", "error") == "error") ++n;
        return n;
    }
    size_t warning_count() const { return issues.size() - error_count(); }
};

LintOptions parse_options(const std::vector<std::string>& args, bool& want_help) {
    LintOptions o;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto next = [&](const char* name) -> std::string {
            if (i + 1 >= args.size()) {
                std::cerr << r2r::cli::tr("选项 ") << name << r2r::cli::tr(" 需要一个参数\n");
                return "";
            }
            return args[++i];
        };
        if (a == "-h" || a == "--help") want_help = true;
        else if (a == "--json") o.json_mode = true;
        else if (a == "--strict") o.strict = true;
        else if (a == "--review") o.review = true;
        else if (a == "--config") o.config_path = next("--config");
        else if (a == "--primitives-dir") o.primitives_dir = next("--primitives-dir");
        else if (a == "--cpp-primitive-dir") o.cpp_primitive_dir = next("--cpp-primitive-dir");
        else if (a == "--manifest") o.manifest_path = next("--manifest");
        else if (a == "--contracts") o.contracts_path = next("--contracts");
        else if (a == "--tasks") o.tasks_path = next("--tasks");
        else std::cerr << r2r::cli::tr("未知选项: ") << a << r2r::cli::tr("（用 --help 看用法）\n");
    }
    return o;
}

// Collect Capability identifiers from original YamL. Authorised fields are id (manifest_parser.cpp:72)
// stsa_bidder.cpp:270, which also detects the silent failure trap of name: without id:.
// Returns the declared Capability id collection.
std::set<std::string> collect_manifest_caps(const std::string& manifest_path,
                                            IssueSink& sink) {
    std::set<std::string> caps;
    YAML::Node root;
    try {
        root = YAML::LoadFile(manifest_path);
    } catch (const std::exception& e) {
        sink.err("manifest-parse-error", "", std::string(r2r::cli::tr("manifest 解析失败: ")) + e.what(),
                 r2r::cli::tr("检查 YAML 语法"));
        return caps;
    }
    if (!root["capabilities"] || !root["capabilities"].IsSequence()) {
        sink.warn("manifest-no-capabilities", "capabilities",
                  r2r::cli::tr("manifest 未声明任何 capabilities"),
                  r2r::cli::tr("没有 capability 的节点不会中标任何任务"));
        return caps;
    }
    int idx = 0;
    for (const auto& cap : root["capabilities"]) {
        std::string where = "capabilities[" + std::to_string(idx++) + "]";
        bool has_id = cap["id"] && cap["id"].IsScalar();
        bool has_name = cap["name"] && cap["name"].IsScalar();
        if (has_id) {
            caps.insert(cap["id"].as<std::string>());
        } else if (has_name) {
            // Trap: Authority field is id. Name-based Cap.id is empty,
            // action will never match the silent failure of the bid. It's the fault of this linter.
            std::string nm = cap["name"].as<std::string>();
            sink.err("capability-uses-name-not-id", where,
                     r2r::cli::tr("capability 用了 `name:` 而非 `id:`（'") + nm + "'）",
                     r2r::cli::tr("权威字段是 id。改成 `- id: \"") + nm + r2r::cli::tr("\"`，否则该能力的 id 为空，"
                     "STSA 竞价会静默失败（没人中标、任务卡住）。"));
            // The collection is still in place (as intended by the user) so that subsequent action alignment checks do not repeat the same office.
            caps.insert(nm);
        } else {
            sink.err("capability-missing-id", where,
                     r2r::cli::tr("capability 既无 id 也无 name"), r2r::cli::tr("每个 capability 必须有 `id:`"));
        }
    }
    return caps;
}

}  // namespace

// ---------------------------------------------------------------------------
// lint portal. Returning process exit code: error→1, only warning or clean 0, using / to load error 2.
// ---------------------------------------------------------------------------
int run_lint(const std::vector<std::string>& args) {
    // lint will crush info noise (config/catalog will hit a lot of info) and keep only warn+.
    spdlog::set_level(spdlog::level::warn);

    bool want_help = false;
    LintOptions o = parse_options(args, want_help);
    if (want_help) {
        print_usage();
        return 0;
    }

    // --- Parsing Path: Prioritize --config to bring out and overwrite --- with a visible option
    std::string python_dir = o.primitives_dir;
    std::string cpp_dir = o.cpp_primitive_dir;
    std::string manifest_path = o.manifest_path;
    std::string tasks_path = o.tasks_path;
    std::vector<std::string> task_paths;
    if(!tasks_path.empty())task_paths.push_back(tasks_path);
    // Named Environment Directory (name → primitive_dir) for cross-checking multiple directories of build +.
    std::vector<std::pair<std::string, std::string>> env_dirs;
    std::vector<std::string> msg_dirs;  // Project Custom .msg Root Directory (with daemon)

    if (!o.config_path.empty()) {
        if (!fs::exists(o.config_path)) {
            std::cerr << r2r::cli::tr("配置文件不存在: ") << o.config_path << "\n";
            return 2;
        }
        try {
            auto rc = r2r::core::RuntimeConfig::load(o.config_path);
            if (python_dir.empty()) python_dir = rc.extensions.python_primitive_dir;
            if (cpp_dir.empty()) cpp_dir = rc.extensions.cpp_primitive_dir;
            if (manifest_path.empty()) manifest_path = rc.node.manifest_path;
            if (task_paths.empty()) {task_paths=rc.tasks.config_paths;tasks_path=rc.tasks.config_path;}
            msg_dirs = rc.extensions.msg_dirs;
            r2r::core::set_type_check_mode(
                r2r::core::type_check_mode_from_string(rc.extensions.type_check));
            for (const auto& e : rc.extensions.environments) {
                if (!e.primitive_dir.empty()) env_dirs.emplace_back(e.name, e.primitive_dir);
            }
        } catch (const std::exception& e) {
            std::cerr << r2r::cli::tr("加载配置失败: ") << e.what() << "\n";
            return 2;
        }
    }

    if (tasks_path.empty() && manifest_path.empty()) {
        std::cerr << r2r::cli::tr("没有可检查的对象。至少给 --config，或 --tasks / --manifest。\n\n");
        print_usage();
        return 2;
    }

    IssueSink sink;

    r2r::core::PrimitiveCatalog catalog;
    if (!o.contracts_path.empty()) {
        try {
            std::ifstream input(o.contracts_path);
            if (!input) throw std::invalid_argument("cannot open contracts snapshot");
            const auto snapshot = json::parse(input);
            if (snapshot.value("schema_version", std::string()) != "r2r.developer-context.v1")
                throw std::invalid_argument("unsupported contracts snapshot version");
            catalog.load_offline_contracts(snapshot.at("primitives"));
            auto& registry = r2r::core::MsgTypeRegistry::global();
            const auto messages = snapshot.value("message_types", json::array());
            if (!messages.is_array()) throw std::invalid_argument("message_types must be an array");
            std::set<std::string> seen;
            for (const auto& message : messages) {
                const auto name = message.at("type").get<std::string>();
                const auto split = name.find("/msg/");
                if (split == std::string::npos || !seen.insert(name).second)
                    throw std::invalid_argument("invalid or duplicate message type: " + name);
                registry.add_text(name.substr(0, split), name.substr(split + 5), message.at("definition"), o.contracts_path);
            }
            for (const auto& message : messages)
                if (registry.type_hash(message.at("type")) != message.at("hash"))
                    throw std::invalid_argument("message type hash mismatch: " + message.at("type").get<std::string>());
        } catch (const std::exception& error) {
            sink.err("invalid-contracts-snapshot", "contracts", error.what());
        }
    } else {
        try {
            std::map<std::string,r2r::core::NativePackage> packages;
            auto add=[&](const fs::path& root) {
                if(!fs::is_regular_file(root/"r2r_package.yaml"))return;
                if(YAML::LoadFile((root/"r2r_package.yaml").string())["lang"].as<std::string>("")!="cpp")return;
                auto package=r2r::core::read_native_package(root);
                if(fs::is_regular_file(package.library))package.spec=r2r::core::probe_native_package(package);
                else if(fs::is_regular_file(root/"CMakeLists.txt") && fs::is_regular_file(root/"primitive.cpp"))
                    sink.warn("native-source-unbuilt",package.spec.id,r2r::cli::tr("源码契约检查通过；运行前须执行 r2r build ")+root.string());
                else throw std::runtime_error("C++ package is not built: "+root.string());
                if(!packages.emplace(package.reference,package).second)throw std::runtime_error("duplicate C++ primitive id: "+package.spec.id);
            };
            if(!cpp_dir.empty() && fs::is_directory(cpp_dir)) {
                if(fs::exists(fs::path(cpp_dir)/"r2r_package.yaml"))add(cpp_dir);
                else for(const auto& entry:fs::directory_iterator(cpp_dir))
                    if(entry.is_directory() && entry.path().filename().string().rfind("R2R_",0)==0)add(entry.path());
            }
            r2r::core::set_native_packages(std::move(packages));
        } catch (const std::exception& e) {
            std::cerr << "C++ primitive validation failed: " << e.what() << "\n";
            return 1;
        }

        // --- 1. Offline tectonic capability catalog ---
        // dlopen external .so C++ original (the built-in C++ is static into this binary), then build.
        if (!cpp_dir.empty() && fs::exists(cpp_dir) && fs::is_directory(cpp_dir)) {
            std::vector<std::string> sos;
            for (const auto& de : fs::directory_iterator(cpp_dir)) {
                if (de.is_regular_file() && de.path().extension() == ".so")
                    sos.push_back(de.path().string());
            }
            r2r::core::PluginLoader::load_plugins(sos);
        }

        {
            std::vector<r2r::core::EnvironmentScan> scans;
            if (!python_dir.empty()) scans.push_back({"", python_dir});
            for (const auto& [name, dir] : env_dirs) scans.push_back({name, dir});
            catalog.build(scans);
        }
    }

    for (const auto& entry : catalog.list()) {
        if (auto error = r2r::core::validate_primitive_id(entry.spec.id); !error.empty())
            sink.err("primitive-invalid-id", entry.spec.id, error);
    }

    // --- Cross-check: spec's static environment is not consistent with the directory in which it is located and --- is misreported
    // lint offline, no workker, cannot read runtime spec, therefore text regular static sweep. py
    // The environment value in spec. This is a check for consistency between "spec declaration" and "dir location":
    // CONFLICT_ENV_DIR (error); spec does not write or agree to release.
    // Accepts false matches in the notes (lint would rather kill); multiple lines of rare writing can be omitted and documented.
    {
        static const std::regex kEnvRe(R"~("environment"\s*:\s*"([^"]*)")~");
        for (const auto& entry : catalog.list()) {
            if (entry.script_path.empty()) continue;  // Python Only
            fs::path metadata_source = entry.script_path;
            if (metadata_source.filename() == "__init__.py" && fs::is_regular_file(metadata_source.parent_path()/"primitive.py") &&
                r2r::cli::read_text(metadata_source).find("from .primitive import UserPrimitive")!=std::string::npos)
                metadata_source = metadata_source.parent_path()/"primitive.py";
            std::ifstream ifs(metadata_source);
            if (!ifs) continue;
            std::string text((std::istreambuf_iterator<char>(ifs)),
                             std::istreambuf_iterator<char>());
            std::smatch m;
            if (std::regex_search(text, m, kEnvRe)) {
                std::string spec_env = m[1].str();
                if (!spec_env.empty() && spec_env != entry.environment) {
                    sink.err("CONFLICT_ENV_DIR", entry.spec.id,
                             r2r::cli::tr("原语 spec 声明 environment='") + spec_env +
                                 r2r::cli::tr("' 与所在目录环境='") +
                                 (entry.environment.empty() ? "(default)" : entry.environment) +
                                 r2r::cli::tr("' 冲突: ") + entry.script_path,
                             r2r::cli::tr("把原语移到 venvs/") + spec_env +
                                 r2r::cli::tr("/primitives/，或改正 spec 里的 environment 使其与所在目录一致。"));
                }
            }
        }
    }

    // --- 1.5 has to fill in metadata: Python must declare version/author (execute_wrapper at running time)
    // The same applies to the failure of the original execution; this is captured in lint earlier. Check by source text: Decorator
    // kwarg `version="..."` or spec Key `"version": "..."`, value shall not be empty.
    if (!python_dir.empty() || !env_dirs.empty()) {
        static const std::regex kVerRe(R"~((\bversion\s*=|"version"\s*:)\s*["']\s*[^"'\s])~");
        static const std::regex kAuthRe(R"~((\bauthor\s*=|"author"\s*:)\s*["']\s*[^"'\s])~");
        for (const auto& entry : catalog.list()) {
            if (entry.script_path.empty()) continue;
            fs::path source = entry.script_path;
            if (source.filename() == "__init__.py" && fs::is_regular_file(source.parent_path()/"primitive.py") &&
                r2r::cli::read_text(source).find("from .primitive import UserPrimitive")!=std::string::npos)
                source = source.parent_path()/"primitive.py";
            std::ifstream ifs(source);
            if (!ifs) continue;
            std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            const std::string hint = r2r::cli::tr("在 @r2r.primitive(...) 里补上 version=\"0.1.0\", author=\"你的名字\"");
            if (!std::regex_search(text, kVerRe))
                sink.err("primitive-missing-version", entry.spec.id,
                         r2r::cli::tr("原语缺必填字段 version（运行时会拒绝执行）: ") + entry.script_path, hint);
            if (!std::regex_search(text, kAuthRe))
                sink.err("primitive-missing-author", entry.spec.id,
                         r2r::cli::tr("原语缺必填字段 author（运行时会拒绝执行）: ") + entry.script_path, hint);
        }
    }

    // ---1.6 Port data type: Offline can only find full name type by source text
    // (The type value with '/' may only be the port type, the args type does not ' / ' ) check that they are in the register.
    // No in-depth check of /'s old aliases was declared completed by validate_plan (daemon side import for spec).
    {
        auto& reg = r2r::core::MsgTypeRegistry::global();
        for (const auto& d : msg_dirs) reg.add_root(d);
        for (const auto& e : reg.load_errors()) sink.err("msg-load-error", "msgs", e);
        for (const auto& e : reg.check_resolved()) sink.err("msg-unresolved", "msgs", e);
        static const std::regex kTypeRe(R"~("type"\s*:\s*"([a-z][a-z0-9_]*/(?:msg/)?[A-Z][A-Za-z0-9]*)")~");
        for (const auto& entry : catalog.list()) {
            if (entry.script_path.empty()) continue;
            fs::path source = entry.script_path;
            if (source.filename() == "__init__.py" && fs::is_regular_file(source.parent_path()/"primitive.py") &&
                r2r::cli::read_text(source).find("from .primitive import UserPrimitive")!=std::string::npos)
                source = source.parent_path()/"primitive.py";
            std::ifstream ifs(source);
            if (!ifs) continue;
            std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            for (std::sregex_iterator it(text.begin(), text.end(), kTypeRe), end; it != end; ++it) {
                const std::string t = (*it)[1].str();
                if (!reg.contains(t))
                    sink.err("unknown-port-type", entry.spec.id,
                             r2r::cli::tr("端口类型 '") + t + r2r::cli::tr("' 不在类型注册表中: ") + entry.script_path,
                             r2r::cli::tr("`r2r_cli msg list` 查看可用类型；自定义类型放到工程 msgs/<pkg>/msg/*.msg"));
            }
        }
    }

    // --- 2. Original Textile Examination: R2R_*.py in the subdirectories will not be found ---
    if (!python_dir.empty() && fs::exists(python_dir) && fs::is_directory(python_dir)) {
        std::error_code ec;
        for (const auto& de : fs::recursive_directory_iterator(python_dir, ec)) {
            if (ec) break;
            if (!de.is_regular_file()) continue;
            const auto& p = de.path();
            if (p.extension() != ".py") continue;
            if (p.stem().string().rfind("R2R_", 0) != 0) continue;
            // Only when it's in the subdirectories (father's directory is not python_dir per se).
            if (fs::weakly_canonical(p.parent_path()) != fs::weakly_canonical(python_dir)) {
                sink.warn("primitive-not-flat", "",
                          r2r::cli::tr("原语位于子目录，不会被发现: ") + p.string(),
                          r2r::cli::tr("调度器只做平铺查找（不递归子目录）。把它移到 ") + python_dir + r2r::cli::tr(" 根目录下。"));
            }
        }
    }

    // --- 3. manifest: Collect the declared capability and detect the name/id trap ---
    std::set<std::string> manifest_caps;
    bool have_manifest = !manifest_path.empty() && fs::exists(manifest_path);
    if (!manifest_path.empty() && !have_manifest) {
        sink.err("manifest-not-found", "manifest", r2r::cli::tr("manifest 文件不存在: ") + manifest_path);
    }
    if (have_manifest) {
        sink.scope = "manifest";
        manifest_caps = collect_manifest_caps(manifest_path, sink);
        sink.scope.clear();
    }

    json task_reports = json::object();
    // --- 4. Task: yaml→json, by task Go validate_plan + manifest Alignment ---
    std::set<std::string> all_actions;  // For reverse inspection (manifest declared but no task / fulfilled)
    if (!task_paths.empty()) {
        auto missing=std::find_if(task_paths.begin(),task_paths.end(),[](const auto& path){return !fs::exists(path);});
        if (missing!=task_paths.end()) {
            sink.err("tasks-not-found", "tasks", r2r::cli::tr("任务来源不存在: ") + *missing);
        } else {
            r2r::collab::TaskRegistry registry;
            bool loaded=false;
            try {registry.load_sources(task_paths,true);loaded=true;}
            catch(const std::exception& error) {sink.err("tasks-parse-error","tasks",error.what());}
            if (loaded) {
                for (const auto& task_id : registry.list_tasks()) {
                    auto plan = registry.get_plan(task_id);
                    if (!plan) continue;

                    // 4a. Re-approver: task→catalog Depth verification
                    auto vr = r2r::collab::validate_plan(*plan, catalog, o.strict, o.review);
                    task_reports[task_id] = vr.to_json();
                    for (const auto& iss : vr.issues) {
                        json j = iss.to_json();
                        j["scope"] = "task:" + task_id;
                        sink.issues.push_back(std::move(j));
                    }

                    // 4b. lint New: step.action → manifest capability Alignment
                    if (plan->contains("steps") && (*plan)["steps"].is_array()) {
                        for (const auto& step : (*plan)["steps"]) {
                            if (!step.is_object() || !step.contains("action")) continue;
                            std::string action = step.value("action", "");
                            if (action.empty()) continue;
                            all_actions.insert(r2r::core::primitive_base_id(action));
                            std::string sid = step.value("step_id", "");
                            if (have_manifest && !manifest_caps.count(r2r::core::primitive_base_id(action))) {
                                sink.scope = "task:" + task_id;
                                sink.add("error", "action-not-in-manifest", sid, "action",
                                         "action '" + action + r2r::cli::tr("' 未在 manifest 声明为 capability"),
                                         r2r::cli::tr("STSA 竞价按 capability id 匹配 action，未声明则无人中标、"
                                         "任务静默卡住。在 manifest.capabilities 加 `- id: \"") +
                                         action + "\"`。");
                                sink.scope.clear();
                            }
                        }
                    }
                }
            }
        }
    }

    // --- 5. Inverted Check: manifest states that --- has not been achieved in its primitive (misspelled / zombie capability)
    if (have_manifest) {
        for (const auto& cap : manifest_caps) {
            if (!catalog.contains(cap)) {
                sink.scope = "manifest";
                sink.warn("capability-no-implementation", cap,
                          r2r::cli::tr("manifest 声明的 capability '") + cap + r2r::cli::tr("' 没有对应原语实现"),
                          r2r::cli::tr("既没有同名 C++ 原语，也没有同名 Python 脚本。检查拼写，"
                          "或确认该原语目录/.so 已就位。"));
                sink.scope.clear();
            }
        }
    }

    // ---output--
    size_t errs = sink.error_count();
    size_t warns = sink.warning_count();

    if (o.json_mode) {
        json out;
        out["valid"] = (errs == 0);
        out["error_count"] = errs;
        out["warning_count"] = warns;
        out["issues"] = sink.issues;
        out["tasks"] = task_reports;
        out["contract_source"] = o.contracts_path.empty() ? "local-discovery" : "snapshot";
        std::cout << out.dump(2) << std::endl;
        return errs == 0 ? 0 : 1;
    }

    std::cout << "\n=== r2r lint ===\n";
    if (!manifest_path.empty()) std::cout << "  manifest : " << manifest_path << "\n";
    for(const auto& path:task_paths)std::cout<<"  tasks    : "<<path<<"\n";
    if (!python_dir.empty())    std::cout << r2r::cli::tr("  py 原语  : ") << python_dir << "\n";
    if (!cpp_dir.empty())       std::cout << r2r::cli::tr("  cpp 原语 : ") << cpp_dir << "\n";

    if (sink.issues.empty()) {
        std::cout << r2r::cli::tr("\n\033[1;32m✓ 未发现问题\033[0m\n\n");
    } else {
        // Reuse cli_main 's structured rendering.
        print_issues(sink.issues);
        std::cout << (errs ? "\033[1;31m" : "\033[1;33m")
                  << errs << r2r::cli::tr(" 个错误, ") << warns << r2r::cli::tr(" 个警告\033[0m\n\n");
    }

    if (o.review) for (const auto& task : task_reports.items())
        if (task.value().contains("review")) r2r::cli::print_plan_review(task.value()["review"]);

    if (o.contracts_path.empty()) {
        std::cout << r2r::cli::tr("离线 Python 深度校验可使用 --contracts 能力快照，或通过 daemon 执行 validate。\n");
    } else {
        std::cout << r2r::cli::tr("已按能力快照检查契约；部署前由执行节点复核实际声明。\n");
    }

    return errs == 0 ? 0 : 1;
}
