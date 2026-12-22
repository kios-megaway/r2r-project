#include "cli_i18n.hpp"
/**
 * @file cli_env.cpp
 * @brief `r2r env` Commandation Group: venv Named Environmental Management
 *
 * Pure local file operation, not even daemon (like lint/new, before socket in cli_main.cpp).
 *
 *   r2r env create <name> [--python < path version>] [-force]
 *       venvs/<name>/ (python -m venv) + venvs/<name>/primitives/ (an empty source list),
 *       Calculating site-packages, you need to manually fill in the config clip for printing.
 *   r2r env install <name> <pkgs...> | -r <req.txt>
 *       In venvs/<name>/'s venv the pip assembly is dependent.
 *   r2r env list [--venvs-dir <dir>] [--config <cfg>]
 *       Lists the environment under venvs/: whether venv is ready, whether worker is built, the number of original words, and whether it is stated at config.
 *
 * Hard constraint (see 3b plan):
 *   - Worker Executable (r2r_worker_py3XX) is built by CMake pre-form, env create not compile,
 *     Shows the user in the hint which worker is built.
 *   - config_loader read-only, env create cannot automatically write back config, so print clips allow the user to fill them manually.
 *
 * Re-use: cli_scaffold.cpp 's catalogue +→ etc.; packaging/templates/setup.sh
 * `python-m venv ';site-packages algorithm for run.sh (with venv's own interpreter asking sysconfig).
 */

#include "r2r/core/config_loader.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>    // std::remove
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unistd.h>     // access, X_OK, readlink
#include <sys/wait.h>   // WIFEXITED, WEXITSTATUS
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

// venvs root directory. Default anchor in run_env to < bag root>/venvs. The "venvs" here is just
// discover_pkg_root() retreats when it fails (relative to CWD). You can overwrite it with --venvs-dir.
std::string g_venvs_dir = "venvs";

// The ENVIRONMENTS log package contains the Python version and the interpreter, the Worker path; the development tree logic is used when there is no list.
struct BundledEnv {
    std::string version;         // "3.8"
    std::string mode;            // "full" (interpreters) | "link" (worker only)
    std::string interpreter;     // absolute path in package interpreter; link mode is empty
    std::string worker_bin;      // worker absolute path in the package
};

std::map<std::string, BundledEnv> load_bundled_envs();
std::string bundled_versions_str(const std::map<std::string, BundledEnv>& envs);
std::string bundled_versions_annotated(const std::map<std::string, BundledEnv>& envs);
std::string default_python_version();

void print_usage() {
    std::cout <<
        r2r::cli::tr("用法: r2r env <子命令> [参数]\n"
        "\n"
        "  create <name> [--python <版本|路径>] [--force]\n"
        "      建命名环境 venvs/<name>/（新 venv + 空 primitives/ 目录）。\n"
        "      --python: 版本号（如 3.11）或解释器路径；默认包内默认版本。\n"
        "                版本必须已打进本包（见下方可用版本），否则拒绝。\n"
        "      --force:  已存在则清空重建。\n"
        "\n"
        "  create <name> --link <path> [--force]\n"
        "      不建新 venv，改为链接到已有环境（venv/conda/uv 目录，或解释器路径）。\n"
        "      其 Python 小版本必须有对应的已打包 worker，否则拒绝。\n"
        "\n"
        "  install <name> <pkg...> | -r <requirements.txt>\n"
        "      在 venvs/<name>/ 的 venv 里 pip 安装依赖。\n"
        "\n"
        "  list [--venvs-dir <dir>] [--config <cfg>]\n"
        "      列出各命名环境状态（venv/worker/原语数/是否在 config 声明）。\n"
        "\n"
        "全局: --venvs-dir <dir>  覆盖 venvs 根目录（默认 <包根>/venvs）\n");

    auto envs = load_bundled_envs();
    if (!envs.empty()) {
        std::cout << r2r::cli::tr("\n可用 Python 版本（本包已打包）: ") << bundled_versions_annotated(envs) << "\n"
                  << r2r::cli::tr("  标「仅链接」的版本包内不含解释器，只能用 create --link 指向你自己的 Python。\n");
    }
}

// Execute the order and pass over the stdout/stderr; abnormally terminated or failed to start back to -1.
int run_cmd(const std::string& cmd) {
    spdlog::debug(r2r::cli::tr("[env] 执行: {}"), cmd);
    int rc = std::system(cmd.c_str());
    if (rc == -1) return -1;
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
}

// Capture stdout and remove the end line break.
std::string run_cmd_capture(const std::string& cmd) {
    std::array<char, 4096> buf{};
    std::string out;
    std::unique_ptr<FILE, decltype(&pclose)> pipe(popen(cmd.c_str(), "r"), pclose);
    if (!pipe) return "";
    while (fgets(buf.data(), static_cast<int>(buf.size()), pipe.get())) out += buf.data();
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

// ------------------------------------------------------------ package version list
//
// Positioning package root: /proc/self/exe → removes both bin/r2r_cli layers. No return empty.
std::string discover_pkg_root() {
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return "";
    buf[n] = '\0';
    fs::path exe(buf);                       // <root>/bin/r2r_cli
    std::error_code ec;
    fs::path root = exe.parent_path().parent_path();   // <root>
    if (root.empty()) return "";
    return fs::weakly_canonical(root, ec).string();
}

// Finds Worker from a CLI equivalent directory when no ENVIRONMENTS; returns empty string if not found.
std::string discover_dev_worker_bin(const std::string& minor) {
    const std::string root = discover_pkg_root();   // Develop the = <...>/build tree.
    if (root.empty() || minor.empty()) return "";
    std::string name = "r2r_worker";
    if (minor != "3.8") {
        std::string tag = minor;                    // "3.11" → "311"
        tag.erase(std::remove(tag.begin(), tag.end(), '.'), tag.end());
        name = "r2r_worker_py" + tag;
    }
    fs::path cand = fs::path(root) / "bin" / name;
    if (::access(cand.c_str(), X_OK) == 0) {
        std::error_code ec;
        return fs::weakly_canonical(cand, ec).string();
    }
    return "";
}

// Read <pkg_root>/ENVIRONMENTS version BundledEnv (Interpreter /worker conversion path).
// The list does not exist (development tree) to return to empty map, and the caller determines that "non-distributor package, skips version validation".
std::map<std::string, BundledEnv> load_bundled_envs() {
    std::map<std::string, BundledEnv> out;
    const std::string root = discover_pkg_root();
    if (root.empty()) return out;
    const fs::path manifest = fs::path(root) / "ENVIRONMENTS";
    std::error_code ec;
    if (!fs::exists(manifest, ec)) return out;

    std::ifstream in(manifest);
    std::string line;
    while (std::getline(in, line)) {
        size_t s = line.find_first_not_of(" \t");
        if (s == std::string::npos || line[s] == '#') continue;
        std::istringstream iss(line);
        std::string ver, mode, interp_rel, worker_rel;
        if (!(iss >> ver >> mode >> interp_rel >> worker_rel)) continue;  // TAB/Blank Separation
        BundledEnv be;
        be.version = ver;
        be.mode = mode;
        // The link mode interpretor column is '-' (without an interpreter in the package), interpreter leaves blank.
        be.interpreter = (interp_rel == "-") ? "" : (fs::path(root) / interp_rel).string();
        be.worker_bin = (fs::path(root) / worker_rel).string();
        out[ver] = std::move(be);
    }
    return out;
}

// Packaged version used for error reporting tips, e.g. " 3.8 3.11 " .
std::string bundled_versions_str(const std::map<std::string, BundledEnv>& envs) {
    std::string s;
    for (const auto& [ver, _] : envs) { if (!s.empty()) s += " "; s += ver; }
    return s;
}

// with mode labels for usage tips, such as " 3.8, 3.11 (link only). The link version can only be --link.
std::string bundled_versions_annotated(const std::map<std::string, BundledEnv>& envs) {
    std::string s;
    for (const auto& [ver, be] : envs) {
        if (!s.empty()) s += ", ";
        s += ver;
        if (be.mode == "link") s += r2r::cli::tr("(仅链接)");
    }
    return s;
}

// Default version: Read default_python of <pkg_root>/VERSION. No return empty.
// "3.11" < "3.8" (character '1'<8') cannot be used for the first entry of the map dictionary.
std::string default_python_version() {
    const std::string root = discover_pkg_root();
    if (root.empty()) return "";
    std::ifstream in((fs::path(root) / "VERSION").string());
    std::string line;
    while (std::getline(in, line)) {
        const std::string key = "default_python=";
        if (line.rfind(key, 0) == 0) return line.substr(key.size());
    }
    return "";
}

// Use the --python parameter as a version number to check the list:
//   "3.11" / "python3.11" "3.11"; contains '/''s path empty (exit, no list).
std::string normalize_version(const std::string& spec) {
    if (spec.empty() || spec.find('/') != std::string::npos) return "";
    std::string v = spec;
    if (v.rfind("python", 0) == 0) v = v.substr(6);   // "python3.11" → "3.11"
    for (char c : v) if (!std::isdigit((unsigned char)c) && c != '.') return "";
    return v;
}

// Parsing --python parameters to the interpreter command (back path when no list exists):
//   python3 empty
//   Include '/' → as a path, as it is (e. g. /usr/bin/python3.11)
//   "3.11" python3.11 ("3.x" version) pythonX.Y
//   Other (e.g. "python3.11")
std::string resolve_python(const std::string& spec) {
    if (spec.empty()) return "python3";
    if (spec.find('/') != std::string::npos) return spec;
    bool version_like = !spec.empty();
    for (char c : spec) if (!std::isdigit((unsigned char)c) && c != '.') { version_like = false; break; }
    if (version_like) return "python" + spec;   // "3.11" → "python3.11"
    return spec;                                 // "python3.11", just like it is.
}

// Prints a environments clip (config_loader read-only, cannot be written back automatically) that is manually completed by config.
// worker_bin/python_home plays a placeholder for space, so that the user knows what to fill.
void print_config_snippet(const std::string& name, const std::string& abs_site,
                          const std::string& worker_bin, const std::string& python_home,
                          bool is_link) {
    std::cout << r2r::cli::tr("\n\033[1;33m下一步（必需，手动）：\033[0m\n")
              << r2r::cli::tr("  把以下片段加入 config 的 extensions.environments，然后重启 daemon：\n\n")
              << "    environments:\n"
              << "      - name: " << name << "\n"
              << "        python_worker_bin: "
              << (worker_bin.empty() ? r2r::cli::tr("<已构建的 r2r_worker_py3XX 路径>") : worker_bin) << "\n"
              << "        venv_site: " << (abs_site.empty() ? r2r::cli::tr("<site-packages 路径>") : abs_site) << "\n";
    if (!python_home.empty())
        std::cout << "        python_home: " << python_home << "\n";
    std::cout << "        pool_size: 1\n"
              << r2r::cli::tr("        # primitive_dir 可省略：默认按约定推导 ../venvs/") << name << "/primitives\n";
    if (is_link) {
        std::cout << r2r::cli::tr("        # 注：venv_site 指向你链接的外部环境（第三方包从那里来）；\n")
                  << r2r::cli::tr("        #     python_home 提供同小版本 stdlib（full 包用包内、link-only 包用\n")
                  << r2r::cli::tr("        #     你链接环境的 base），与 worker 的 libpython ABI 一致即安全。\n");
    }
    std::cout << r2r::cli::tr("\n  之后把声明 environment=\"") << name << r2r::cli::tr("\" 的原语放进上面的原语目录即可。\n");
}

// link mode: resolve <path> to (interpreter path). The directory contains bin/python as venv/conda/uv;
// An enforceable document is a direct interpreter; otherwise, it is empty.
std::string link_interpreter(const std::string& path) {
    std::error_code ec;
    fs::path p(path);
    if (fs::is_directory(p, ec)) {
        for (const char* cand : {"bin/python", "bin/python3"}) {
            fs::path py = p / cand;
            if (::access(py.c_str(), X_OK) == 0) return fs::weakly_canonical(py, ec).string();
        }
        return "";
    }
    if (::access(path.c_str(), X_OK) == 0) return fs::weakly_canonical(p, ec).string();
    return "";
}

// Skip pip when no ensurepip wheel is built; after providing wheels_dir, you can install it offline.
int make_venv(const std::string& py, const fs::path& env_root, const std::string& wheels_dir) {
    std::string stdlib = run_cmd_capture(
        "\"" + py + "\" -c 'import sysconfig;print(sysconfig.get_paths()[\"stdlib\"])'");
    bool has_bundled = false;
    if (!stdlib.empty()) {
        std::error_code ec;
        fs::path bd = fs::path(stdlib) / "ensurepip" / "_bundled";
        if (fs::exists(bd, ec) && fs::is_directory(bd, ec)) {
            for (const auto& f : fs::directory_iterator(bd, ec)) {
                if (ec) break;
                if (f.path().filename().string().rfind("pip-", 0) == 0) { has_bundled = true; break; }
            }
        }
    }

    // Keeps the $ORIGIN of the interpreter in the package with a symbol link so that the custom --venvs-dir can also find the libpython.
    const std::string venv_cmd = has_bundled ? " -m venv --symlinks \""
                                             : " -m venv --without-pip --symlinks \"";
    int rc = run_cmd("\"" + py + "\"" + venv_cmd + env_root.string() + "\"");
    const fs::path venv_cfg = env_root / "pyvenv.cfg";
    if (rc != 0 || !fs::exists(venv_cfg)) {
        std::cerr << r2r::cli::tr("venv 创建失败（解释器 '") << py << r2r::cli::tr("' 是否存在？退出码 ") << rc << "）\n";
        return 1;
    }

    if (!has_bundled) {
        // Load pip off-line from a package (--there's no pip in venv after --without-pip).
        const fs::path venv_py = env_root / "bin" / "python";
        std::error_code ec;
        std::string pip_whl;
        if (!wheels_dir.empty() && fs::exists(wheels_dir, ec)) {
            for (const auto& f : fs::directory_iterator(wheels_dir, ec)) {
                if (ec) break;
                if (f.path().filename().string().rfind("pip-", 0) == 0 &&
                    f.path().extension() == ".whl") { pip_whl = f.path().string(); break; }
            }
        }
        if (pip_whl.empty()) {
            std::cerr << r2r::cli::tr("该 Python 无自带 pip 轮子，且包内 wheels 里也没有 pip")
                      << (wheels_dir.empty() ? "" : "（" + wheels_dir + "）") << "\n";
            return 1;
        }
        // Use the pip in the wheel to install itself (get-pip standard practice, no network).
        int prc = run_cmd("\"" + venv_py.string() + "\" \"" + pip_whl +
                          "/pip\" install --quiet --no-index --find-links=\"" + wheels_dir +
                          "\" pip setuptools wheel");
        if (prc != 0) { std::cerr << r2r::cli::tr("离线安装 pip 失败（退出码 ") << prc << "）\n"; return 1; }
    }
    return 0;
}

// create --link: No venv, linked to an existing environment. A minor version of ABI does not correspond to worker 's hard refusal.
int cmd_create_link(const std::string& name, const std::string& link_path, bool force) {
    const std::string interp = link_interpreter(link_path);
    if (interp.empty()) {
        std::cerr << r2r::cli::tr("--link 路径无效: ") << link_path
                  << r2r::cli::tr("（应是 venv/conda/uv 目录，或解释器可执行文件）\n");
        return 1;
    }

    // Ask for a minor version of it,site-packages, and base_prefix (venv stdlib in base).
    std::string minor = run_cmd_capture(
        "\"" + interp + "\" -c 'import sys;print(\"%d.%d\"%sys.version_info[:2])'");
    std::string site = run_cmd_capture(
        "\"" + interp + "\" -c 'import sysconfig;print(sysconfig.get_paths()[\"purelib\"])'");
    std::string base_prefix = run_cmd_capture(
        "\"" + interp + "\" -c 'import sys;print(sys.base_prefix)'");
    if (minor.empty() || site.empty()) {
        std::cerr << r2r::cli::tr("无法查询链接环境的版本/site-packages（解释器: ") << interp << "）\n";
        return 1;
    }

    // Packed worker by minor version - no matching hard refusal (list for empty = tree development, downgrade release).
    auto envs = load_bundled_envs();
    std::string worker_bin, python_home;
    if (!envs.empty()) {
        auto it = envs.find(minor);
        if (it == envs.end()) {
            std::cerr << r2r::cli::tr("\033[1;31m拒绝：\033[0m本包没有 Python ") << minor
                      << r2r::cli::tr(" 的 worker，无法链接该环境。\n")
                      << r2r::cli::tr("  可用版本: ") << bundled_versions_str(envs) << "\n"
                      << r2r::cli::tr("  （worker 与 libpython ABI 绑定，小版本必须匹配）\n");
            return 1;
        }
        worker_bin = it->second.worker_bin;
        if (!it->second.interpreter.empty()) {
            // full version: stdlib uses the same minor version of the package to circumvent the patch level differences in the linked environment
            // (ABI minor version agreed to be safe).
            python_home = fs::path(it->second.interpreter).parent_path().parent_path().string();
        } else {
            // link-only Version: No stdlib, PYTHONHOME link environment to its own base_prefix
            // (evenv's stdlib's in his base interpreter). The libpython's worker's in the bag.
            // The minor version corresponds to base, which is ABI safe.
            python_home = base_prefix;
        }
    } else {
        std::cout << r2r::cli::tr("[env] 非分发包（无 ENVIRONMENTS 清单），跳过版本校验\n");
    }

    std::error_code ec;
    const fs::path env_root = fs::path(g_venvs_dir) / name;
    const fs::path prim_dir = env_root / "primitives";
    if (fs::exists(env_root, ec)) {
        if (!force) { std::cerr << r2r::cli::tr("环境已存在: ") << env_root.string() << r2r::cli::tr("（用 --force 重建）\n"); return 1; }
        // --force only rebuilds the links and retains the original primitives language (same as cmd_create).
        for (const auto& de : fs::directory_iterator(env_root, ec)) {
            if (de.path().filename() == "primitives") continue;
            fs::remove_all(de.path(), ec);
        }
        if (ec) { std::cerr << r2r::cli::tr("清空失败: ") << ec.message() << "\n"; return 1; }
    }
    fs::create_directories(prim_dir, ec);
    if (ec) { std::cerr << r2r::cli::tr("建目录失败: ") << ec.message() << "\n"; return 1; }

    std::string abs_site = fs::weakly_canonical(site, ec).string();

    // Writes information about links to .r2r_link records (for env list displaying, avoiding errors in normal venv).
    {
        std::ofstream f((env_root / ".r2r_link").string());
        f << "linked_env=" << link_path << "\n"
          << "interpreter=" << interp << "\n"
          << "python_minor=" << minor << "\n"
          << "site=" << abs_site << "\n";
    }

    std::cout << r2r::cli::tr("\n\033[1;32m✓ 环境 '") << name << r2r::cli::tr("' 已链接（Python ") << minor << "）\033[0m\n"
              << r2r::cli::tr("  链接自:     ") << link_path << "\n"
              << r2r::cli::tr("  原语目录:   ") << fs::weakly_canonical(prim_dir, ec).string()
              << r2r::cli::tr("  （把该环境的原语放这里）\n")
              << "  site:       " << abs_site << "\n";
    print_config_snippet(name, abs_site, worker_bin, python_home, /*is_link=*/true);
    return 0;
}

int cmd_create(const std::vector<std::string>& args) {
    std::string name, python_spec, link_path;
    bool force = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--python") { if (i + 1 < args.size()) python_spec = args[++i]; }
        else if (a == "--link") { if (i + 1 < args.size()) link_path = args[++i]; }
        else if (a == "--force") force = true;
        else if (a.rfind("--", 0) == 0) { std::cerr << r2r::cli::tr("未知选项: ") << a << "\n"; return 2; }
        else if (name.empty()) name = a;
        else { std::cerr << r2r::cli::tr("多余参数: ") << a << "\n"; return 2; }
    }
    if (name.empty()) { std::cerr << r2r::cli::tr("env create 需要环境名\n"); print_usage(); return 2; }

    // --link and --python (construction of new venv) are mutually exclusive.
    if (!link_path.empty()) {
        if (!python_spec.empty()) {
            std::cerr << r2r::cli::tr("--link 与 --python 互斥（link 用已有环境的解释器）\n");
            return 2;
        }
        return cmd_create_link(name, link_path, force);
    }

    // ----create branch: building new venv--
    auto envs = load_bundled_envs();
    std::string py;            // Interpreters actually used to build venv
    std::string worker_bin;    // Automatically fill config clips on hit list
    std::string python_home;

    std::string wheels_dir;    // wheels/<ver>/ in the = package (for offline pip)

    const std::string norm = normalize_version(python_spec);   // "3.11", or empty (the path / cannot resolve)
    if (!envs.empty()) {
        // The distribution package: sets a lock on the list. The default version of the = list contains default (using python_spec time).
        std::string want = norm;
        if (want.empty() && python_spec.empty()) {
            // The default version is read from VERSION (no map dictionary, "3.11"<"3.8"); take the lead in the background.
            want = default_python_version();
            if (want.empty()) want = envs.begin()->first;
        }
        if (!want.empty()) {
            auto it = envs.find(want);
            if (it == envs.end()) {
                std::cerr << r2r::cli::tr("\033[1;31m拒绝：\033[0m版本 ") << want << r2r::cli::tr(" 未打进本包。\n")
                          << r2r::cli::tr("  可用版本: ") << bundled_versions_str(envs) << "\n";
                return 1;
            }
            // The link-only version package does not contain an interpreter and cannot build a venv - only --link points to its own Python.
            if (it->second.mode == "link") {
                std::cerr << r2r::cli::tr("\033[1;31m拒绝：\033[0m版本 ") << want
                          << r2r::cli::tr(" 是仅链接（link-only）打包，包内不含解释器，无法就地建 venv。\n")
                          << r2r::cli::tr("  改用链接模式指向你机器上已有的 Python ") << want << "：\n"
                          << "    r2r env create " << name << r2r::cli::tr(" --link <你的 venv/conda/uv 路径>\n");
                return 1;
            }
            py = it->second.interpreter;
            worker_bin = it->second.worker_bin;
            python_home = fs::path(it->second.interpreter).parent_path().parent_path().string();
            wheels_dir = (fs::path(discover_pkg_root()) / "wheels" / want).string();
        } else {
            // A visible interpreter path is not restricted by the list of the contents of the package.
            py = python_spec;
        }
    } else {
        // Development of trees: No list, return of old behaviour (articulation system pythonX.Y).
        py = resolve_python(python_spec);
    }

    const fs::path env_root = fs::path(g_venvs_dir) / name;
    const fs::path prim_dir = env_root / "primitives";
    const fs::path venv_cfg = env_root / "pyvenv.cfg";  // venv readiness sign

    std::error_code ec;
    if (fs::exists(env_root, ec)) {
        if (!force) {
            std::cerr << r2r::cli::tr("环境已存在: ") << env_root.string()
                      << r2r::cli::tr("（用 --force 清空重建）\n");
            return 1;
        }
        // --force maintains the user primitives/ directory for re-establishing the environment.
        std::cout << r2r::cli::tr("[env] --force：重建 venv（保留 primitives 原语）") << env_root.string() << "\n";
        for (const auto& de : fs::directory_iterator(env_root, ec)) {
            if (de.path().filename() == "primitives") continue;
            fs::remove_all(de.path(), ec);
        }
        if (ec) { std::cerr << r2r::cli::tr("清空失败: ") << ec.message() << "\n"; return 1; }
    }

    fs::create_directories(prim_dir, ec);  // Create env_root (primitives exist without operation)
    if (ec) { std::cerr << r2r::cli::tr("建目录失败: ") << ec.message() << "\n"; return 1; }

    std::cout << r2r::cli::tr("[env] 用解释器 '") << py << r2r::cli::tr("' 建 venv: ") << env_root.string() << "\n";
    if (make_venv(py, env_root, wheels_dir) != 0) return 1;
    (void)venv_cfg;  // Validation of the prefix in make_venv

    // Ask venv for its own interpreter to have a site-packages path (non-hard code version, same as run.sh).
    const fs::path venv_py = env_root / "bin" / "python";
    std::string site = run_cmd_capture(
        "\"" + venv_py.string() + "\" -c 'import sysconfig; print(sysconfig.get_paths()[\"purelib\"])'");
    std::string abs_site = site.empty() ? "" : fs::weakly_canonical(site, ec).string();

    // Develops a tree to search for Worker using a Python minor version of venv; preserves the configuration placeholder when not constructed.
    if (worker_bin.empty()) {
        std::string minor = run_cmd_capture(
            "\"" + venv_py.string() +
            "\" -c 'import sys; print(f\"{sys.version_info.major}.{sys.version_info.minor}\")'");
        if (!minor.empty()) {
            worker_bin = discover_dev_worker_bin(minor);
            if (worker_bin.empty())
                std::cout << r2r::cli::tr("[env] 提示：未在 bin/ 找到 Python ") << minor
                          << r2r::cli::tr(" 的 worker（r2r_worker_py") << minor.substr(0, 1)
                          << minor.substr(2) << r2r::cli::tr("）。先构建它，或手填 python_worker_bin。\n");
        }
    }

    std::cout << r2r::cli::tr("\n\033[1;32m✓ 环境 '") << name << r2r::cli::tr("' 已创建\033[0m\n")
              << "  venv:       " << fs::weakly_canonical(env_root, ec).string() << "\n"
              << r2r::cli::tr("  原语目录:   ") << fs::weakly_canonical(prim_dir, ec).string()
              << r2r::cli::tr("  （把该环境的原语放这里）\n")
              << "  site:       " << (abs_site.empty() ? r2r::cli::tr("(未能确定)") : abs_site) << "\n";

    print_config_snippet(name, abs_site, worker_bin, python_home, /*is_link=*/false);
    return 0;
}

int cmd_install(const std::vector<std::string>& args) {
    if (args.empty()) { std::cerr << r2r::cli::tr("env install 需要环境名与包名\n"); return 2; }
    const std::string& name = args[0];
    std::vector<std::string> pkgs(args.begin() + 1, args.end());
    if (pkgs.empty()) { std::cerr << r2r::cli::tr("env install 需要至少一个包（或 -r requirements.txt）\n"); return 2; }

    const fs::path env_root = fs::path(g_venvs_dir) / name;
    const fs::path pip = env_root / "bin" / "pip";
    std::error_code ec;
    if (!fs::exists(pip, ec)) {
        std::cerr << r2r::cli::tr("环境 '") << name << r2r::cli::tr("' 的 pip 不存在（先 r2r env create ") << name << "）: "
                  << pip.string() << "\n";
        return 1;
    }

    std::string cmd = "\"" + pip.string() + "\" install";
    for (const auto& p : pkgs) cmd += " \"" + p + "\"";  // -r req.txt, too.
    std::cout << r2r::cli::tr("[env] 在 '") << name << r2r::cli::tr("' 安装: ");
    for (const auto& p : pkgs) std::cout << p << " ";
    std::cout << "\n";
    int rc = run_cmd(cmd);
    if (rc != 0) { std::cerr << r2r::cli::tr("pip install 失败（退出码 ") << rc << "）\n"; return 1; }
    std::cout << r2r::cli::tr("\033[1;32m✓ 安装完成\033[0m\n");
    return 0;
}

int cmd_list(const std::vector<std::string>& args) {
    std::string config_path;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--config") { if (i + 1 < args.size()) config_path = args[++i]; }
        else if (a == "--venvs-dir") { if (i + 1 < args.size()) g_venvs_dir = args[++i]; }
    }

    // The environment (name → EnvironmentDef) stated in config is used for IN_CONFIG and worker paths.
    std::vector<r2r::core::RuntimeConfig::EnvironmentDef> cfg_envs;
    if (!config_path.empty()) {
        try {
            auto rc = r2r::core::RuntimeConfig::load(config_path);
            cfg_envs = rc.extensions.environments;
        } catch (const std::exception& e) {
            std::cerr << r2r::cli::tr("加载 config 失败（IN_CONFIG 列将为空）: ") << e.what() << "\n";
        }
    }
    auto in_config = [&](const std::string& n) -> const r2r::core::RuntimeConfig::EnvironmentDef* {
        for (const auto& e : cfg_envs) if (e.name == n) return &e;
        return nullptr;
    };

    std::error_code ec;
    std::cout << r2r::cli::tr("环境列表（venvs 根: ") << g_venvs_dir << "）\n";
    std::printf("%-16s %-6s %-10s %-10s %-9s\n", "NAME", "VENV", "WORKER", "PRIMS", "IN_CONFIG");

    if (!fs::exists(g_venvs_dir, ec) || !fs::is_directory(g_venvs_dir, ec)) {
        std::cout << r2r::cli::tr("  （venvs 目录不存在，无命名环境）\n");
        return 0;
    }

    int shown = 0;
    for (const auto& de : fs::directory_iterator(g_venvs_dir, ec)) {
        if (ec) break;
        if (!de.is_directory()) continue;
        const std::string name = de.path().filename().string();
        const fs::path env_root = de.path();

        // The Link Environment (create --link) does not have pyvenv.cfg but has a .r2r_link tag.
        const bool is_link = fs::exists(env_root / ".r2r_link", ec);
        const bool venv_ok = fs::exists(env_root / "pyvenv.cfg", ec);
        const char* venv_state = is_link ? "link" : (venv_ok ? "ok" : r2r::cli::tr("缺失"));

        const auto* cfg = in_config(name);
        std::string worker_state = "-";
        if (cfg && !cfg->python_worker_bin.empty()) {
            worker_state = (::access(cfg->python_worker_bin.c_str(), X_OK) == 0) ? "ok" : r2r::cli::tr("缺失");
        }

        // No. of primitives: priority is given to the config declaration 'primitive_dir ' , otherwise env_root/primitives.
        fs::path pdir = (cfg && !cfg->primitive_dir.empty())
                            ? fs::path(cfg->primitive_dir)
                            : (env_root / "primitives");
        int prims = 0;
        if (fs::exists(pdir, ec) && fs::is_directory(pdir, ec)) {
            for (const auto& f : fs::directory_iterator(pdir, ec)) {
                if (ec) break;
                if (f.is_regular_file() && f.path().extension() == ".py" &&
                    f.path().stem().string().rfind("R2R_", 0) == 0)
                    ++prims;
            }
        }

        std::printf("%-16s %-6s %-10s %-10d %-9s\n",
                    name.c_str(),
                    venv_state,
                    worker_state.c_str(),
                    prims,
                    cfg ? "yes" : "no");
        ++shown;
    }
    if (shown == 0) std::cout << r2r::cli::tr("  （无命名环境）\n");
    return 0;
}

}  // namespace

// Primitive installation and environmental packaged migration sub-command, defined in cli_env_pkg.cpp (global domain).
// The venvs root directory is entered for parameters and does not share the file-local static g_venvs_dir of this document.
int cmd_install_primitive(const std::vector<std::string>& args, const std::string& venvs_dir);
int cmd_export(const std::vector<std::string>& args, const std::string& venvs_dir);
int cmd_import(const std::vector<std::string>& args, const std::string& venvs_dir);

// cli_main.cpp was diverted here before the company daemon.
int run_env(const std::vector<std::string>& args) {
    spdlog::set_level(spdlog::level::warn);  // info noise to crush config load

    // First, you can strip the global --venvs-dir (create/install/list may be used).
    std::vector<std::string> rest;
    bool venvs_dir_explicit = false;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--venvs-dir" && i + 1 < args.size()) {
            g_venvs_dir = args[++i];
            venvs_dir_explicit = true;
        }
        else rest.push_back(args[i]);
    }

    // <pkg_root>/venvs > ,
    // Instead of a "venvs" relative to the current working directory.
    //
    if (!venvs_dir_explicit) {
        std::string root = discover_pkg_root();
        if (!root.empty()) {
            g_venvs_dir = (fs::path(root) / "venvs").string();
        }
    }

    if (rest.empty() || rest[0] == "-h" || rest[0] == "--help") { print_usage(); return rest.empty() ? 2 : 0; }

    const std::string sub = rest[0];
    std::vector<std::string> sub_args(rest.begin() + 1, rest.end());
    if (sub == "create")  return cmd_create(sub_args);
    if (sub == "install") return cmd_install(sub_args);
    if (sub == "list")    return cmd_list(sub_args);
    // install-primitive (container, different from install=pip package) / export / import
    if (sub == "install-primitive") return cmd_install_primitive(sub_args, g_venvs_dir);
    if (sub == "export")            return cmd_export(sub_args, g_venvs_dir);
    if (sub == "import")            return cmd_import(sub_args, g_venvs_dir);

    std::cerr << r2r::cli::tr("未知 env 子命令: ") << sub << "\n";
    print_usage();
    return 2;
}
