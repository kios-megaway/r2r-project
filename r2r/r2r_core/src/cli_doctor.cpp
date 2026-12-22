#include "cli_i18n.hpp"
/**
 * @file cli_doctor.cpp
 * @brief `r2r doctor [--config PATH]`: Pre-commencement inspection of configuration and deployment environments.
 *
 * Check the path, port occupation, venv position and Python primitive spec.
 * Use the RuntimeConfig::load parsing configuration like lint, but there is no need to connect to daemon or modify the file.
 */
#include "r2r/core/native_primitive.hpp"
#include "r2r/core/config_loader.hpp"
#include "r2r/core/plugin_loader.hpp"
#include "r2r/core/primitive_catalog.hpp"
#include "cli_scaffold.hpp"  // extract_primitive_spec_json / id_to_module

#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>
#include <spdlog/spdlog.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

// In cli_main.cpp definition, common structured issue printing (same as lint).
void print_issues(const json& issues);

namespace {

// A component of IssueSink with cli_lint.cpp (aligned fields with PlanIssue: to_json) is maintained independently.
struct IssueSink {
    json issues = json::array();
    std::string scope;

    void add(const std::string& severity, const std::string& code,
             const std::string& field, const std::string& message,
             const std::string& hint = "") {
        json it;
        it["severity"] = severity;
        it["code"] = code;
        it["step_id"] = "";
        it["field"] = field;
        it["message"] = message;
        it["hint"] = hint;
        if (!scope.empty()) it["scope"] = scope;
        issues.push_back(std::move(it));
    }
    void err(const std::string& code, const std::string& field, const std::string& msg,
             const std::string& hint = "") { add("error", code, field, msg, hint); }
    void warn(const std::string& code, const std::string& field, const std::string& msg,
              const std::string& hint = "") { add("warning", code, field, msg, hint); }
    void info(const std::string& code, const std::string& field, const std::string& msg,
              const std::string& hint = "") { add("info", code, field, msg, hint); }

    size_t error_count() const {
        size_t n = 0;
        for (const auto& i : issues) if (i.value("severity", "error") == "error") ++n;
        return n;
    }
    size_t warning_count() const {
        size_t n = 0;
        for (const auto& i : issues) if (i.value("severity", "") == "warning") ++n;
        return n;
    }
};

// --- Configure positioning: the same set of rules as that of cli_secret.cpp - - -
// Retrace project.yaml from CWD to spell the config path with its `config:` key (relative project root).
std::string locate_config_from_project() {
    std::error_code ec;
    fs::path dir = fs::current_path(ec);
    if (ec) return "";
    for (int depth = 0; depth < 30 && !dir.empty(); ++depth) {
        fs::path pj = dir / "project.yaml";
        if (fs::exists(pj, ec)) {
            std::ifstream f(pj);
            std::string line;
            std::string config_rel = "config/node.yaml";
            while (std::getline(f, line)) {
                if (line.rfind("config:", 0) == 0) {
                    std::string v = line.substr(7);
                    size_t a = v.find_first_not_of(" \t\"");
                    size_t b = v.find_last_not_of(" \t\"\r\n");
                    if (a != std::string::npos) config_rel = v.substr(a, b - a + 1);
                    break;
                }
            }
            return (dir / config_rel).string();
        }
        if (dir == dir.parent_path()) break;
        dir = dir.parent_path();
    }
    return "";
}

// Return: Read the "Current Load Project" status file recorded by daemon and take its config_path.
std::string config_from_loaded_project() {
    std::string base;
    if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg && *xdg) base = xdg;
    else if (const char* home = std::getenv("HOME"); home && *home) base = std::string(home) + "/.local/state";
    else return "";
    std::string state = base + "/r2r/current_project.json";
    std::ifstream f(state);
    if (!f) return "";
    std::stringstream ss; ss << f.rdbuf();
    std::string content = ss.str();
    auto pos = content.find("\"config_path\"");
    if (pos == std::string::npos) return "";
    pos = content.find('"', pos + 13);
    if (pos == std::string::npos) return "";
    auto start = pos + 1;
    auto end = content.find('"', start);
    if (end == std::string::npos) return "";
    return content.substr(start, end - start);
}

std::string resolve_config(const std::string& explicit_path) {
    if (!explicit_path.empty()) return explicit_path;
    std::string p = locate_config_from_project();
    if (!p.empty()) return p;
    p = config_from_loaded_project();
    if (!p.empty() && fs::exists(p)) return p;
    return "config/node.yaml";
}

std::string extract_config(std::vector<std::string>& args) {
    std::string config_path;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--config") { if (i + 1 < args.size()) config_path = args[++i]; }
        else if (args[i].rfind("--config=", 0) == 0) config_path = args[i].substr(9);
    }
    return config_path;
}

void print_usage() {
    std::cout <<
        r2r::cli::tr("用法: r2r_cli doctor [--config PATH] [--json]\n"
        "\n"
        "启动前静态体检：一次跑出历史上反复出现、但症状离原因很远的坑——\n"
        "  - manifest capability 用了 `name:` 而非 `id:`（竞价静默失败）\n"
        "  - config 里 manifest_path/tasks.config_path/原语目录指向不存在的文件\n"
        "  - Zenoh/可视化端口被占用\n"
        "  - 原语塞进子目录（不被发现）、文件名与能力 id 对不上\n"
        "  - venv 建在了错误位置（RPATH 会失效）\n"
        "  - Python 原语 spec 缺 summary/args/inputs/outputs/waits/emits 六字段之一\n"
        "\n"
        "  --config PATH   指定 config 文件（默认：上溯找工程，否则 ./config/node.yaml）\n"
        "  --json          输出 JSON（供脚本消费）\n");
}

// --- Check 2: Manifest Capability uses name instead of id - - - - - - - -
// Consistency with cli_lint.cpp::collect_manifest_caps (authority field is id, see
// manifest_parser.cpp:82 with stsa_bidder.cpp:270.
std::set<std::string> collect_manifest_caps(const std::string& manifest_path, IssueSink& sink) {
    std::set<std::string> caps;
    sink.scope = "manifest";
    YAML::Node root;
    try {
        root = YAML::LoadFile(manifest_path);
    } catch (const std::exception& e) {
        sink.err("manifest-parse-error", "", std::string(r2r::cli::tr("manifest 解析失败: ")) + e.what());
        sink.scope.clear();
        return caps;
    }
    if (!root["capabilities"] || !root["capabilities"].IsSequence()) {
        sink.warn("manifest-no-capabilities", "capabilities", r2r::cli::tr("manifest 未声明任何 capabilities"));
        sink.scope.clear();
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
            std::string nm = cap["name"].as<std::string>();
            sink.err("capability-uses-name-not-id", where,
                     r2r::cli::tr("capability 用了 `name:` 而非 `id:`（'") + nm + "'）",
                     r2r::cli::tr("权威字段是 id。改成 `- id: \"") + nm + r2r::cli::tr("\"`，否则该能力的 id 为空，"
                     "STSA 竞价会静默失败（没人中标、任务卡住）。"));
            caps.insert(nm);
        } else {
            sink.err("capability-missing-id", where, r2r::cli::tr("capability 既无 id 也无 name"),
                     r2r::cli::tr("每个 capability 必须有 `id:`"));
        }
    }
    sink.scope.clear();
    return caps;
}

// --- Inspection 3: Port occupancy detection ---------------------------------------------------
// bind() to target port to detect idleness; EADDRINUSE to determine occupancy (warn only, co-test scenario)
// The port may be intentionally reused. The binding was successful and close was released immediately, without the port.
bool port_in_use(int port, const std::string& bind_ip) {
    if (port <= 0) return false;
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;  // The detection itself fails. It doesn't miss out.
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = (bind_ip.empty() || bind_ip == "0.0.0.0" || bind_ip == "auto")
                                ? INADDR_ANY
                                : inet_addr(bind_ip.c_str());
    if (addr.sin_addr.s_addr == INADDR_NONE) addr.sin_addr.s_addr = INADDR_ANY;
    bool in_use = false;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        in_use = (errno == EADDRINUSE);
    }
    ::close(fd);
    return in_use;
}

// ---, check five: locate the /proc/self/exe and remove the bin/<exe> two floors of ---------.
// Along the same lines as cli_env.cpp::discover_pkg_root, defend one independently (ibid.).
// Return non-empty - develop tree cmake build directory only if the enforceable body does fall under <root>/bin/
// The layout does not match, returns the empty string and the caller skips the venv position check accordingly.
std::string discover_pkg_root_if_packaged() {
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return "";
    buf[n] = '\0';
    fs::path exe(buf);
    if (exe.parent_path().filename() != "bin") return "";  // Not <root>/bin/r2r_cli form
    std::error_code ec;
    fs::path root = exe.parent_path().parent_path();
    if (root.empty()) return "";
    return fs::weakly_canonical(root, ec).string();
}

}  // namespace

int run_doctor(const std::vector<std::string>& args_in) {
    spdlog::set_level(spdlog::level::warn);  // Local command. Crush the info noise.

    std::vector<std::string> args = args_in;
    bool json_mode = false;
    bool want_help = false;
    for (const auto& a : args) {
        if (a == "-h" || a == "--help") want_help = true;
        if (a == "--json") json_mode = true;
    }
    if (want_help) { print_usage(); return 0; }

    std::string config_path = resolve_config(extract_config(args));
    if (!fs::exists(config_path)) {
        std::cerr << r2r::cli::tr("找不到 config 文件: ") << config_path << r2r::cli::tr("\n"
                     "给 --config 指定，或先 `r2r project load` 一个工程。\n");
        return 2;
    }

    IssueSink sink;
    r2r::core::RuntimeConfig rc;
    try {
        rc = r2r::core::RuntimeConfig::load(config_path);
    } catch (const std::exception& e) {
        std::cerr << r2r::cli::tr("加载配置失败: ") << e.what() << "\n";
        return 2;
    }

    // --- Check 1: manifest_path / tasks.config_path / Source Directory Existence ---------
    auto check_path = [&](const std::string& field, const std::string& path, bool required) {
        if (path.empty()) return;
        if (!fs::exists(path)) {
            (required ? sink.err("config-path-not-found", field, field + r2r::cli::tr(" 指向的路径不存在: ") + path)
                      : sink.warn("config-path-not-found", field, field + r2r::cli::tr(" 指向的路径不存在: ") + path));
        }
    };
    check_path("node.manifest_path", rc.node.manifest_path, true);
    for(const auto& path:rc.tasks.config_paths)check_path("task source",path,false);
    check_path("extensions.python_primitive_dir", rc.extensions.python_primitive_dir, false);
    check_path("extensions.cpp_primitive_dir", rc.extensions.cpp_primitive_dir, false);

    try {
        auto packages = r2r::core::discover_native_packages(rc.extensions.cpp_primitive_dir);
        for (auto& item : packages) item.second.spec=r2r::core::probe_native_package(item.second);
        r2r::core::set_native_packages(std::move(packages));
    } catch (const std::exception& e) {
        sink.err("native-plugin-invalid", "extensions.cpp_primitive_dir", e.what());
    }

    // --- Inspection 2: manifest name/id Trap ---
    std::set<std::string> manifest_caps;
    bool have_manifest = fs::exists(rc.node.manifest_path);
    if (have_manifest) manifest_caps = collect_manifest_caps(rc.node.manifest_path, sink);

    // --- Check 3: Port occupation ---
    if (port_in_use(rc.network.transport.zenoh_listen_port, rc.network.interface_ip)) {
        sink.warn("port-in-use", "network.zenoh.listen_port",
                  r2r::cli::tr("Zenoh 监听端口 ") + std::to_string(rc.network.transport.zenoh_listen_port) + r2r::cli::tr(" 已被占用"),
                  r2r::cli::tr("可能是残留 daemon 或另一实例。同机多 daemon 需各自配不同端口。"));
    }
    if (rc.network.vis.port > 0 && port_in_use(rc.network.vis.port, rc.network.vis.host)) {
        sink.warn("port-in-use", "network.visualization.port",
                  r2r::cli::tr("可视化端口 ") + std::to_string(rc.network.vis.port) + r2r::cli::tr(" 已被占用"));
    }

    // --- Inspection 4: + capability catalog Reverse check ---
    if (!rc.extensions.cpp_primitive_dir.empty() && fs::exists(rc.extensions.cpp_primitive_dir)) {
        std::vector<std::string> sos;
        for (const auto& de : fs::directory_iterator(rc.extensions.cpp_primitive_dir)) {
            if (de.is_regular_file() && de.path().extension() == ".so")
                sos.push_back(de.path().string());
        }
        r2r::core::PluginLoader::load_plugins(sos);
    }
    r2r::core::PrimitiveCatalog catalog;
    {
        std::vector<r2r::core::EnvironmentScan> scans;
        if (!rc.extensions.python_primitive_dir.empty())
            scans.push_back({"", rc.extensions.python_primitive_dir});
        for (const auto& e : rc.extensions.environments)
            if (!e.primitive_dir.empty()) scans.push_back({e.name, e.primitive_dir});
        catalog.build(scans);
    }
    const std::string& python_dir = rc.extensions.python_primitive_dir;
    if (!python_dir.empty() && fs::exists(python_dir) && fs::is_directory(python_dir)) {
        std::error_code ec;
        for (const auto& de : fs::recursive_directory_iterator(python_dir, ec)) {
            if (ec) break;
            if (!de.is_regular_file()) continue;
            const auto& p = de.path();
            if (p.extension() != ".py") continue;
            if (p.stem().string().rfind("R2R_", 0) != 0) continue;
            if (fs::weakly_canonical(p.parent_path()) != fs::weakly_canonical(python_dir)) {
                sink.warn("primitive-not-flat", "",
                          r2r::cli::tr("原语位于子目录，不会被发现: ") + p.string(),
                          r2r::cli::tr("调度器只做平铺查找（不递归子目录）。把它移到 ") + python_dir + r2r::cli::tr(" 根目录下。"));
            }
        }
    }
    if (have_manifest) {
        sink.scope = "manifest";
        for (const auto& cap : manifest_caps) {
            if (!catalog.contains(cap)) {
                sink.warn("capability-no-implementation", cap,
                          r2r::cli::tr("manifest 声明的 capability '") + cap + r2r::cli::tr("' 没有对应原语实现"),
                          r2r::cli::tr("既没有同名 C++ 原语，也没有同名 Python 脚本 ") + r2r::scaffold::id_to_module(cap) + ".py。");
            }
        }
        sink.scope.clear();
    }

    sink.info("management-endpoint", "network.visualization",
              r2r::cli::tr("管理 WebSocket: ") + rc.network.vis.host + ":" + std::to_string(rc.network.vis.port) +
              "; local_auth=" + (rc.security.local_auth ? "true" : "false"));
    if (!rc.security.local_auth) {
        sink.warn("management-auth-disabled", "security.local_auth",
                  r2r::cli::tr("管理令牌鉴权已关闭"), r2r::cli::tr("设置 security.local_auth: true 启用管理鉴权。"));
    }

    // --- Check 5: venv Location ---
    bool venv_check_done = false;
    std::string pkg_root = discover_pkg_root_if_packaged();
    if (!pkg_root.empty()) {
        venv_check_done = true;
        fs::path good_venvs = fs::path(pkg_root) / "venvs";
        fs::path bad_venvs = fs::path(pkg_root) / "bin" / "venvs";
        for (const auto& e : rc.extensions.environments) {
            if (e.venv_site.empty()) continue;
            std::error_code ec;
            fs::path canon = fs::weakly_canonical(e.venv_site, ec);
            std::string canon_s = ec ? e.venv_site : canon.string();
            if (canon_s.rfind(good_venvs.string(), 0) != 0) {
                sink.err("venv-wrong-location", "environments[" + e.name + "].venv_site",
                         r2r::cli::tr("命名环境 '") + e.name + r2r::cli::tr("' 的 venv 不在包根 venvs/ 下: ") + e.venv_site,
                         r2r::cli::tr("期望位于 ") + good_venvs.string() + r2r::cli::tr("/ 下；建在别处（如 bin/venvs/）会导致 "
                         "venv 解释器的 RPATH 相对深度算错，运行时报 libpython3.X.so 加载失败。"));
            }
        }
        if (fs::exists(bad_venvs)) {
            sink.warn("venv-wrong-location", "",
                      r2r::cli::tr("发现 ") + bad_venvs.string() + r2r::cli::tr(" 目录——常见误建位置"),
                      r2r::cli::tr("venv 应建在包根 ") + good_venvs.string() + r2r::cli::tr(" 下，不是 bin/venvs/。"));
        }
    }

    // --- Inspection 6: Python/C++ use the same declaration contract. ---
    bool spec_check_skipped = false;
    if (!python_dir.empty() && fs::exists(python_dir)) {
        bool interpreter_warned = false;
        for (const auto& de : fs::directory_iterator(python_dir)) {
            if (!de.is_regular_file() || de.path().extension() != ".py") continue;
            if (de.path().stem().string().rfind("R2R_", 0) != 0) continue;
            std::string sj = r2r::scaffold::extract_primitive_spec_json(de.path().string());
            if (sj.empty()) {
                if (!interpreter_warned) {
                    sink.info("spec-check-skipped", "", r2r::cli::tr("跳过 spec 完整性检查：未找到可用 Python 解释器"));
                    interpreter_warned = true;
                    spec_check_skipped = true;
                }
                continue;
            }
            if (sj.rfind("ERROR:", 0) == 0) {
                sink.err("primitive-spec-extract-failed", de.path().filename().string(),
                         r2r::cli::tr("原语 spec 提取失败: ") + sj.substr(6));
                continue;
            }
            json spec;
            try {
                spec = json::parse(sj);
            } catch (const std::exception& e) {
                sink.err("primitive-spec-extract-failed", de.path().filename().string(),
                         std::string(r2r::cli::tr("spec JSON 解析失败: ")) + e.what());
                continue;
            }
            for (const auto& error : r2r::core::validate_primitive_spec(spec)) {
                sink.err("primitive-spec-invalid", de.path().filename().string(), error,
                         r2r::cli::tr("Python 与 C++ 使用相同的 spec 契约，详见原语开发手册。"));
            }
        }
    }

    // ---output--
    size_t errs = sink.error_count();
    size_t warns = sink.warning_count();

    if (json_mode) {
        json out;
        out["valid"] = (errs == 0);
        out["error_count"] = errs;
        out["warning_count"] = warns;
        out["venv_check_skipped"] = !venv_check_done;
        out["issues"] = sink.issues;
        std::cout << out.dump(2) << std::endl;
        return errs == 0 ? 0 : 1;
    }

    std::cout << "\n=== r2r doctor ===\n";
    std::cout << "  config   : " << config_path << "\n";
    std::cout << "  manifest : " << rc.node.manifest_path << "\n";
    for(const auto& path:rc.tasks.config_paths)std::cout<<"  tasks    : "<<path<<"\n";
    std::cout << r2r::cli::tr("  py 原语  : ") << python_dir << "\n";

    if (sink.issues.empty()) {
        std::cout << r2r::cli::tr("\n\033[1;32m✓ 未发现问题\033[0m\n\n");
    } else {
        print_issues(sink.issues);
        std::cout << (errs ? "\033[1;31m" : "\033[1;33m")
                  << errs << r2r::cli::tr(" 个错误, ") << warns << r2r::cli::tr(" 个警告\033[0m\n\n");
    }
    if (!venv_check_done) {
        std::cout << r2r::cli::tr("\033[2m注: 未定位到打包后的包根（开发树 build 目录），已跳过 venv 位置检查。\033[0m\n");
    }
    (void)spec_check_skipped;

    return errs == 0 ? 0 : 1;
}
