#include "cli_i18n.hpp"
/**
 * @file cli_env_pkg.cpp
 * @brief `r2r env` primitive installation and environmental packaged migration sub-command (install-primitive / export / import)
 *
 * Remove from cli_env.cpp so that the file is not swollen by export/import + TUI 's multiple selections. All three commands
 * It is a purely local file operation, not even daemon. venvs root directory is fed by run_env as a parsing parameter (not shared)
 * cli_env.cpp's file-local static.
 *
 * Design elements (see plan):
 *   - install-primitive: Copy existing .py into venvs/<env>/primitives/, do py_compile +
 *     Validation of spec.environment for consistency with the target environment (py_compile_check for reuse of cli_scaffold).
 *   - export: TUI ticks the primitive → Pack the original { .py + wheels + requirements + metadata + SHA256SUMS}.
 *     venv is not a complete catalogue copy (pyvenv.cfg/shebang writes the absolute path to death) and therefore uses "List +wheels Offline Package".
 *   - import: Validate sha256 's integrity Reconstructs venv + offline pip with a + copy + printing config clips.
 *   - sha256 uses OpenSSL EVP (r2r_cli chained OpenSSL::Crypto) and does not depend on external sha256sum.
 *   - daemon is not run-time reload catalog and must restart the daemon - command output hint when / is imported.
 */

#include "cli_scaffold.hpp"  // find_python / py_compile_check (referenced to r2r::scaffold)
#include "cli_env_pkg.hpp"   // r2r: :envpkg Reusable Core (achievable in this document)

#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <spdlog/spdlog.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>     // isatty, access, X_OK, read
#include <sys/wait.h>   // WIFEXITED, WEXITSTATUS
#include <termios.h>    // TUI Multiple Original Mode

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

// ─ Small tool with cli_env.cpp (local rewrite, avoid sharing file-local static) -

int run_cmd(const std::string& cmd) {
    spdlog::debug(r2r::cli::tr("[env-pkg] 执行: {}"), cmd);
    int rc = std::system(cmd.c_str());
    if (rc == -1) return -1;
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
}

std::string run_cmd_capture(const std::string& cmd) {
    std::array<char, 4096> buf{};
    std::string out;
    std::unique_ptr<FILE, decltype(&pclose)> pipe(popen(cmd.c_str(), "r"), pclose);
    if (!pipe) return "";
    while (fgets(buf.data(), static_cast<int>(buf.size()), pipe.get())) out += buf.data();
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

// . py source text extracts static environment (no import) from a spec declaration. Same as cli_lint.
// Only a few lines (the decorator must be on the head of the document) are sufficient.
std::string extract_declared_env(const fs::path& py_file) {
    std::ifstream ifs(py_file);
    if (!ifs) return "";
    std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    static const std::regex kEnvRe(R"~("environment"\s*:\s*"([^"]*)")~");
    std::smatch m;
    if (std::regex_search(text, m, kEnvRe)) return m[1].str();
    return "";
}

}  // namespace

// - Reusable core (r2r::envpkg, declared in cli_env_pkg.hpp) for env and project to share -
namespace r2r::envpkg {

// OpenSSL EVP Calculator Document sha256, returns lowercase hex. Failed to return empty string.
std::string sha256_file(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return "";
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return "";
    std::string result;
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1) {
        std::array<char, 65536> buf{};
        while (ifs.good()) {
            ifs.read(buf.data(), buf.size());
            std::streamsize n = ifs.gcount();
            if (n > 0) EVP_DigestUpdate(ctx, buf.data(), static_cast<size_t>(n));
        }
        unsigned char md[EVP_MAX_MD_SIZE];
        unsigned int md_len = 0;
        if (EVP_DigestFinal_ex(ctx, md, &md_len) == 1) {
            static const char* hex = "0123456789abcdef";
            result.reserve(md_len * 2);
            for (unsigned int i = 0; i < md_len; ++i) {
                result.push_back(hex[md[i] >> 4]);
                result.push_back(hex[md[i] & 0xF]);
            }
        }
    }
    EVP_MD_CTX_free(ctx);
    return result;
}

// venv decision: pyvenv.cfg exists.
bool venv_ready(const fs::path& env_root) {
    std::error_code ec;
    return fs::exists(env_root / "pyvenv.cfg", ec);
}

}  // namespace r2r::envpkg

// Allows the existing unlimited calls (cmd_export/import, etc.) in this document to be interpreted to r2r::envpkg.
using r2r::envpkg::sha256_file;
using r2r::envpkg::venv_ready;
using r2r::envpkg::verify_sha256sums;

// ═══════════════════════════════════════════════════════════════════════════
// Install-primitive. py copy vevs/<env>/primitives/
// ═══════════════════════════════════════════════════════════════════════════
int cmd_install_primitive(const std::vector<std::string>& args, const std::string& venvs_dir) {
    std::string env_name, source;
    bool force = false;
    for (const auto& a : args) {
        if (a == "--force") force = true;
        else if (a.rfind("--", 0) == 0) { std::cerr << r2r::cli::tr("未知选项: ") << a << "\n"; return 2; }
        else if (env_name.empty()) env_name = a;
        else if (source.empty()) source = a;
        else { std::cerr << r2r::cli::tr("多余参数: ") << a << "\n"; return 2; }
    }
    if (env_name.empty() || source.empty()) {
        std::cerr << r2r::cli::tr("用法: r2r env install-primitive <环境名> <原语.py 或目录> [--force]\n");
        return 2;
    }

    const fs::path env_root = fs::path(venvs_dir) / env_name;
    if (!venv_ready(env_root)) {
        std::cerr << r2r::cli::tr("环境 '") << env_name << r2r::cli::tr("' 未就绪（缺 pyvenv.cfg）：") << env_root.string()
                  << r2r::cli::tr("\n先跑 `r2r env create ") << env_name << "`。\n";
        return 1;
    }
    const fs::path dest_dir = env_root / "primitives";
    std::error_code ec;
    fs::create_directories(dest_dir, ec);

    // Collects the file to be loaded: the source is the directory R2R_*.py; the source is the file → for direct use.
    std::vector<fs::path> files;
    if (fs::is_directory(source, ec)) {
        for (const auto& de : fs::directory_iterator(source, ec)) {
            if (de.is_regular_file() && de.path().extension() == ".py" &&
                de.path().stem().string().rfind("R2R_", 0) == 0)
                files.push_back(de.path());
        }
        if (files.empty()) { std::cerr << r2r::cli::tr("目录中无 R2R_*.py: ") << source << "\n"; return 1; }
    } else if (fs::exists(source, ec)) {
        files.push_back(source);
    } else {
        std::cerr << r2r::cli::tr("源不存在: ") << source << "\n";
        return 1;
    }

    int installed = 0, skipped = 0;
    for (const auto& src : files) {
        const std::string fname = src.filename().string();

        // 1. file name specifies a soft warning (without interruption).
        if (src.stem().string().rfind("R2R_", 0) != 0)
            std::cerr << r2r::cli::tr("  警告: ") << fname << r2r::cli::tr(" 不是 R2R_ 前缀，调度器可能不识别。\n");

        // 2. environment Consistency: spec declared and rejected the target environment (and cross-checked with lint).
        std::string decl = extract_declared_env(src);
        if (!decl.empty() && decl != env_name) {
            std::cerr << "  ✗ " << fname << r2r::cli::tr("：spec 声明 environment='") << decl
                      << r2r::cli::tr("'，与目标环境 '") << env_name << r2r::cli::tr("' 不一致，已跳过。\n");
            ++skipped;
            continue;
        }

        // Validation of the syntax of 3. py_compile (reuse of scaffolding).
        std::string cerr_msg = r2r::scaffold::py_compile_check("", src.string());
        if (!cerr_msg.empty() && cerr_msg != "skip") {
            std::cerr << "  ✗ " << fname << r2r::cli::tr("：py_compile 失败：\n") << cerr_msg << "\n";
            ++skipped;
            continue;
        }

        // 4. zirconium, etc.: Existing and non---force skipping.
        const fs::path dest = dest_dir / fname;
        if (fs::exists(dest, ec) && !force) {
            std::cerr << "  - " << fname << r2r::cli::tr(" 已存在（--force 覆盖），跳过。\n");
            ++skipped;
            continue;
        }

        // 5. copy.
        fs::copy_file(src, dest, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            std::cerr << "  ✗ " << fname << r2r::cli::tr(" 拷贝失败: ") << ec.message() << "\n";
            ++skipped;
            continue;
        }
        std::cout << "  ✓ " << fname << " → " << dest.string() << "\n";
        ++installed;
    }

    std::cout << r2r::cli::tr("\n装入 ") << installed << r2r::cli::tr(" 个，跳过 ") << skipped << r2r::cli::tr(" 个。\n");
    if (installed > 0)
        std::cout << r2r::cli::tr("注意：daemon 需重启才会重新扫描发现新原语。\n");
    return skipped > 0 && installed == 0 ? 1 : 0;
}

// ═══════════════════════════════════════════════════════════════════════════
// TUI Multiple selection (inline, termios raw mode + ANSI; anonymous namespace without cli_scaffold_tui)
// ═══════════════════════════════════════════════════════════════════════════
namespace {

struct RawMode {
    struct termios orig;
    bool ok = false;
    RawMode() {
        if (tcgetattr(STDIN_FILENO, &orig) != 0) return;
        struct termios raw = orig;
        raw.c_lflag &= ~(ICANON | ECHO);
        raw.c_iflag &= ~(IXON | ICRNL);
        raw.c_cc[VMIN] = 1; raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return;
        ok = true;
        std::fputs("\033[?25l", stdout); std::fflush(stdout);  // Hide Cursor
    }
    ~RawMode() {
        if (ok) {
            tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig);
            std::fputs("\033[?25h\033[0m", stdout); std::fflush(stdout);  // Show cursor + reverting to position
        }
    }
};

enum { K_UP = -1, K_DOWN = -2, K_ENTER = -5, K_ESC = -6, K_EOF = -11 };

int read_key() {
    unsigned char c;
    if (read(STDIN_FILENO, &c, 1) <= 0) return K_EOF;
    if (c == '\r' || c == '\n') return K_ENTER;
    if (c == 27) {
        unsigned char s[2];
        if (read(STDIN_FILENO, &s[0], 1) <= 0) return K_ESC;
        if (s[0] != '[' && s[0] != 'O') return K_ESC;
        if (read(STDIN_FILENO, &s[1], 1) <= 0) return K_ESC;
        if (s[1] == 'A') return K_UP;
        if (s[1] == 'B') return K_DOWN;
        return K_ESC;
    }
    return c;
}

// Check box list. items is equal to selected (selected enters the initial value, returns the tick result).
// returns true= user confirmation (Enter), false= cancels (q/ESC).
bool run_multiselect(const std::string& title, const std::vector<std::string>& items,
                     std::vector<bool>& selected) {
    RawMode raw;
    if (!raw.ok) return false;
    int cur = 0;
    const int n = static_cast<int>(items.size());
    for (;;) {
        std::fputs("\033[2J\033[H", stdout);  // Clear + to top left.
        std::printf("  %s\r\n", title.c_str());
        std::printf(r2r::cli::tr("  \033[2m↑↓ 移动  空格 勾选  a 全选/全不选  Enter 确认  q 取消\033[0m\r\n\r\n"));
        for (int i = 0; i < n; ++i) {
            const char* box = selected[i] ? "[x]" : "[ ]";
            if (i == cur) std::printf("  \033[7m> %s %s\033[0m\r\n", box, items[i].c_str());
            else          std::printf("    %s %s\r\n", box, items[i].c_str());
        }
        int cnt = 0; for (bool b : selected) if (b) ++cnt;
        std::printf(r2r::cli::tr("\r\n  已选 %d / %d\r\n"), cnt, n);
        std::fflush(stdout);

        int k = read_key();
        if (k == 'q' || k == K_ESC || k == K_EOF) return false;
        if (k == K_UP)   { if (cur > 0) --cur; continue; }
        if (k == K_DOWN) { if (cur < n - 1) ++cur; continue; }
        if (k == ' ')    { selected[cur] = !selected[cur]; continue; }
        if (k == 'a')    { bool all = (cnt == n); for (int i = 0; i < n; ++i) selected[i] = !all; continue; }
        if (k == K_ENTER) return true;
    }
}

}  // namespace

// ═══════════════════════════════════════════════════════════════════════════
// export: TUI Check out the primitive → Pack up the original { .py + wheels + requirements + metadata + SHA256SUMS}
// ═══════════════════════════════════════════════════════════════════════════
int cmd_export(const std::vector<std::string>& args, const std::string& venvs_dir) {
    std::string env_name, output;
    bool all = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-o" || a == "--output") { if (i + 1 < args.size()) output = args[++i]; }
        else if (a == "--all") all = true;
        else if (a.rfind("--", 0) == 0 || a[0] == '-') { std::cerr << r2r::cli::tr("未知选项: ") << a << "\n"; return 2; }
        else if (env_name.empty()) env_name = a;
        else { std::cerr << r2r::cli::tr("多余参数: ") << a << "\n"; return 2; }
    }
    if (env_name.empty()) { std::cerr << r2r::cli::tr("用法: r2r env export <环境名> [-o 包.tar.gz] [--all]\n"); return 2; }

    const fs::path env_root = fs::path(venvs_dir) / env_name;
    if (!venv_ready(env_root)) {
        std::cerr << r2r::cli::tr("环境 '") << env_name << r2r::cli::tr("' 未就绪: ") << env_root.string() << "\n";
        return 1;
    }
    const fs::path prim_dir = env_root / "primitives";

    // 1. collects candidate languages.
    std::vector<fs::path> candidates;
    std::error_code ec;
    if (fs::exists(prim_dir, ec)) {
        for (const auto& de : fs::directory_iterator(prim_dir, ec)) {
            if (de.is_regular_file() && de.path().extension() == ".py" &&
                de.path().stem().string().rfind("R2R_", 0) == 0)
                candidates.push_back(de.path());
        }
    }
    if (candidates.empty()) { std::cerr << r2r::cli::tr("环境 '") << env_name << r2r::cli::tr("' 无原语可导出。\n"); return 1; }

    // 2. selects the primitive to be exported.
    std::vector<bool> chosen(candidates.size(), true);  // Default Select All
    if (!all) {
        bool tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
        if (!tty) {
            std::cerr << r2r::cli::tr("非交互模式请加 --all 导出全部原语（无法进入勾选界面）。\n");
            return 2;
        }
        std::vector<std::string> labels;
        for (const auto& p : candidates) labels.push_back(p.filename().string());
        if (!run_multiselect(r2r::cli::tr("选择要导出的原语（环境 ") + env_name + "）", labels, chosen)) {
            std::cout << r2r::cli::tr("已取消。\n");
            return 0;
        }
    }
    std::vector<fs::path> selected;
    for (size_t i = 0; i < candidates.size(); ++i) if (chosen[i]) selected.push_back(candidates[i]);
    if (selected.empty()) { std::cerr << r2r::cli::tr("未选择任何原语。\n"); return 1; }

    // 3. Output file name.
    if (output.empty()) {
        std::time_t t = std::time(nullptr);
        char ts[32]; std::strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", std::localtime(&t));
        output = env_name + "_" + ts + ".tar.gz";
    }

    // 4. Temporary work catalogue pkg/<env>/{primitives, wheels}.
    char tmpl[] = "/tmp/r2r_export_XXXXXX";
    char* tmp_c = mkdtemp(tmpl);
    if (!tmp_c) { std::cerr << r2r::cli::tr("建临时目录失败\n"); return 1; }
    const fs::path tmp = tmp_c;
    const fs::path pkg = tmp / env_name;
    fs::create_directories(pkg / "primitives", ec);
    fs::create_directories(pkg / "wheels", ec);

    // 5. copy.
    for (const auto& src : selected)
        fs::copy_file(src, pkg / "primitives" / src.filename(), fs::copy_options::overwrite_existing, ec);

    // 6. Requirements.txt: package for venv only (ip freeze-path <site>), filtering -e rows.
    const fs::path venv_pip = env_root / "bin" / "pip";
    const fs::path venv_py = env_root / "bin" / "python";
    std::string site = run_cmd_capture(
        "\"" + venv_py.string() + "\" -c 'import sysconfig; print(sysconfig.get_paths()[\"purelib\"])'");
    std::string freeze = run_cmd_capture("\"" + venv_pip.string() + "\" freeze --path \"" + site + "\"");
    {
        std::ofstream req(pkg / "requirements.txt");
        std::istringstream iss(freeze);
        std::string line; int req_lines = 0;
        while (std::getline(iss, line)) {
            if (line.empty() || line.rfind("-e ", 0) == 0) continue;  // Skip Editable
            req << line << "\n"; ++req_lines;
        }
        spdlog::debug(r2r::cli::tr("[export] requirements 行数: {}"), req_lines);
    }

    // 7. pip download grabs the current platform wheels (failed warn, does not stop).
    const fs::path wheels_dir = pkg / "wheels";
    int dl = run_cmd("\"" + venv_pip.string() + "\" download --only-binary=:all: -r \"" +
                     (pkg / "requirements.txt").string() + "\" --dest \"" + wheels_dir.string() +
                     "\" 2>/dev/null");
    if (dl != 0)
        std::cerr << r2r::cli::tr("警告: pip download 未完全成功，wheels 可能不全（导入端或需联网补装）。\n");
    // Verify the number of wheel and the number of requirements entries.
    int wheel_cnt = 0;
    for (const auto& de : fs::directory_iterator(wheels_dir, ec))
        if (de.path().extension() == ".whl") ++wheel_cnt;
    int req_cnt = 0;
    { std::ifstream r(pkg / "requirements.txt"); std::string l; while (std::getline(r, l)) if (!l.empty()) ++req_cnt; }
    if (wheel_cnt < req_cnt)
        std::cerr << r2r::cli::tr("警告: requirements ") << req_cnt << r2r::cli::tr(" 项，仅下载到 ") << wheel_cnt
                  << r2r::cli::tr(" 个 wheel（差 ") << (req_cnt - wheel_cnt) << r2r::cli::tr(" 个，可能是 source-only 包）。\n");

    // 8. Python version + platform.
    std::string py_ver = run_cmd_capture("\"" + venv_py.string() + "\" --version 2>&1");
    std::string platform = run_cmd_capture("uname -m");

    // 9. metadata.json。
    json meta;
    meta["env_name"] = env_name;
    meta["python_version"] = py_ver;
    meta["platform"] = platform;
    { json arr = json::array(); for (const auto& p : selected) arr.push_back(p.filename().string());
      meta["primitives"] = arr; }
    { std::time_t t = std::time(nullptr); char iso[32];
      std::strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S", std::localtime(&t)); meta["exported_at"] = iso; }
    { std::ofstream mf(pkg / "metadata.json"); mf << meta.dump(2) << "\n"; }

    // 10. SHA256SUMS (relative path to pkg, compatible with sha256sum -c).
    {
        std::ofstream sums(pkg / "SHA256SUMS");
        for (const auto& de : fs::recursive_directory_iterator(pkg, ec)) {
            if (!de.is_regular_file()) continue;
            if (de.path().filename() == "SHA256SUMS") continue;
            std::string rel = fs::relative(de.path(), pkg, ec).string();
            std::string h = sha256_file(de.path());
            if (!h.empty()) sums << h << "  " << rel << "\n";
        }
    }

    // 11. hit tar.gz (-C tmp makes the package's path start with <env>/).
    fs::path out_abs = fs::absolute(output, ec);
    int tar_rc = run_cmd("tar -czf \"" + out_abs.string() + "\" -C \"" + tmp.string() + "\" \"" + env_name + "\"");
    fs::remove_all(tmp, ec);
    if (tar_rc != 0) { std::cerr << r2r::cli::tr("tar 打包失败\n"); return 1; }

    std::cout << r2r::cli::tr("\n\033[1;32m✓ 已导出: ") << out_abs.string() << "\033[0m\n"
              << r2r::cli::tr("  原语 ") << selected.size() << r2r::cli::tr(" 个，wheels ") << wheel_cnt << r2r::cli::tr(" 个，")
              << py_ver << " / " << platform << "\n"
              << r2r::cli::tr("  导入: r2r env import ") << out_abs.filename().string() << "\n";
    return 0;
}

// From metadata 's "Python 3.11.9" extracts an interpreter command from python3.11 (failed back python3).
static std::string python_from_version(const std::string& py_ver) {
    std::smatch m;
    // Identification of two types of input: `Python 3.11.9` (venv --version output) and Naked `3.11` (project)
    // metadata's python field. project import passes on the latter, and earlier it was only the former.
    // python3 (the default version of the = system) has led to wrong versions of venv, cpXY wheel not being installed.
    static const std::regex re(R"((?:Python\s+)?(\d+)\.(\d+))");
    if (std::regex_search(py_ver, m, re)) return "python" + m[1].str() + "." + m[2].str();
    return "python3";
}

// Validate SHA256SUMS: parsing the >" relative path for each line of "<hex>  <, recalculating EVP sha256 by file.
// Returns empty string = all pass; non-empty ='s first failure indicates.
std::string r2r::envpkg::verify_sha256sums(const fs::path& pkg_root) {
    std::ifstream sums(pkg_root / "SHA256SUMS");
    if (!sums) return r2r::cli::tr("缺 SHA256SUMS，无法校验完整性");
    std::string line;
    int checked = 0;
    while (std::getline(sums, line)) {
        if (line.empty()) continue;
        // Format: <64 hex>
        auto sp = line.find("  ");
        if (sp == std::string::npos) continue;
        std::string expect = line.substr(0, sp);
        std::string rel = line.substr(sp + 2);
        std::string actual = sha256_file(pkg_root / rel);
        if (actual.empty()) return r2r::cli::tr("文件缺失或不可读: ") + rel;
        if (actual != expect) return r2r::cli::tr("校验和不匹配: ") + rel;
        ++checked;
    }
    if (checked == 0) return r2r::cli::tr("SHA256SUMS 为空");
    return "";
}

// - Single environment export/import core (env export/import shared with project export/import)
//
// Export_env_into: Fill in the primitive of a named environment + relying on the list + offline wheels in place.
// No tar, non-packaged metadata/SHA256SUMS - those are unified by the caller (single environment or project).
bool r2r::envpkg::export_env_into(const fs::path& dest_dir, const fs::path& env_root,
                                  std::string& out_py_version) {
    std::error_code ec;
    fs::create_directories(dest_dir / "primitives", ec);
    fs::create_directories(dest_dir / "wheels", ec);

    // The link environment (env create --link) is in the project with only .r2r_link stakes and no bin/pip; real venv is in
    // Somewhere else. Following .r2r_link, find the real venv, take the package from its bin/pip + site -- this is how it's exported.
    // The content of requirements/wheels is consistent with the general environment, and the import is routinely re-established as a venv (does not distinguish between sources).
    fs::path linkf = env_root / ".r2r_link";
    fs::path real_venv = env_root;      // venv root (general environment = itself; link to environment =linked_env)
    std::string link_site, link_minor;
    if (fs::exists(linkf, ec)) {
        std::ifstream lf(linkf); std::string line;
        while (std::getline(lf, line)) {
            if (line.rfind("linked_env=", 0) == 0) real_venv = line.substr(11);
            else if (line.rfind("site=", 0) == 0) link_site = line.substr(5);
            else if (line.rfind("python_minor=", 0) == 0) link_minor = line.substr(13);
        }
    }

    // 1. (R2R_*.py under env_root/primitives). The primitive of the environment link is also in the project.
    const fs::path src_prim = env_root / "primitives";
    if (fs::exists(src_prim, ec)) {
        for (const auto& de : fs::directory_iterator(src_prim, ec)) {
            if (de.is_regular_file() && de.path().extension() == ".py" &&
                de.path().stem().string().rfind("R2R_", 0) == 0)
                fs::copy_file(de.path(), dest_dir / "primitives" / de.path().filename(),
                              fs::copy_options::overwrite_existing, ec);
        }
    }

    // 2. Requirements.txt: package for venv only (pip freeze-path site), filtering -e rows.
    //    bin/pip in general environmental engineering; bin/pip for linking environment to real venv.
    //    Set always ask authentic venv interpreter self-report purelib - no .r2r_link site field:
    //    cmd_create_link used to write it as a case interpreter site (/usr/local/...), instead of actual
    //    In the link to venv's own site, using the wrong path freeze will get an empty list.
    const fs::path venv_pip = real_venv / "bin" / "pip";
    const fs::path venv_py = real_venv / "bin" / "python";
    std::string site = run_cmd_capture(
        "\"" + venv_py.string() + "\" -c 'import sysconfig; print(sysconfig.get_paths()[\"purelib\"])'");
    if (site.empty()) site = link_site;   // venv returns the log value when it's impossible to reach
    std::string freeze = run_cmd_capture("\"" + venv_pip.string() + "\" freeze --path \"" + site + "\"");
    {
        std::ofstream req(dest_dir / "requirements.txt");
        std::istringstream iss(freeze);
        std::string line;
        while (std::getline(iss, line)) {
            if (line.empty() || line.rfind("-e ", 0) == 0) continue;
            req << line << "\n";
        }
    }

    // 3. pip download grabs the current platform wheels (failed warn, does not stop).
    int dl = run_cmd("\"" + venv_pip.string() + "\" download --only-binary=:all: -r \"" +
                     (dest_dir / "requirements.txt").string() + "\" --dest \"" +
                     (dest_dir / "wheels").string() + "\" 2>/dev/null");
    if (dl != 0)
        std::cerr << r2r::cli::tr("警告: [") << env_root.filename().string()
                  << r2r::cli::tr("] pip download 未完全成功，wheels 可能不全。\n");

    out_py_version = run_cmd_capture("\"" + venv_py.string() + "\" --version 2>&1");
    // When venv is not available (the link is removed from the /), use a minor version of .r2r_link to go to the bottom.
    // Allows metadata to still tell the importer which Python to rebuild.
    if (out_py_version.empty() && !link_minor.empty())
        out_py_version = "Python " + link_minor;
    return true;
}

// import_env_from: Rebuilding the environment from src_dir (including primitives/ requirements.txt wheels/) in env_root.
bool r2r::envpkg::import_env_from(const fs::path& src_dir, const fs::path& env_root,
                                  const std::string& py_version, const std::string& python_cmd,
                                  std::string& out_site) {
    std::error_code ec;
    // 1. builds venv.
    std::string py = python_cmd.empty() ? python_from_version(py_version) : python_cmd;
    if (py.find('/') == std::string::npos && py.rfind("python", 0) != 0) py = "python" + py;
    if (run_cmd("\"" + py + "\" -m venv --copies \"" + env_root.string() + "\"") != 0 ||
        !venv_ready(env_root)) {
        std::cerr << r2r::cli::tr("venv 创建失败（解释器 '") << py << r2r::cli::tr("' 是否存在？）\n");
        return false;
    }
    // 2. Offline pip install (--no-index-find-links).
    const fs::path venv_pip = env_root / "bin" / "pip";
    const fs::path req = src_dir / "requirements.txt";
    if (fs::exists(req, ec) && fs::file_size(req, ec) > 0) {
        int rc = run_cmd("\"" + venv_pip.string() + "\" install --no-index --find-links=\"" +
                         (src_dir / "wheels").string() + "\" -r \"" + req.string() + "\"");
        if (rc != 0)
            std::cerr << r2r::cli::tr("\033[1;33m警告: [") << env_root.filename().string()
                      << r2r::cli::tr("] 离线 pip install 未完全成功（wheels 可能不全）。\033[0m\n");
    }
    // 3. copy.
    const fs::path dest_prim = env_root / "primitives";
    fs::create_directories(dest_prim, ec);
    const fs::path src_prim = src_dir / "primitives";
    if (fs::exists(src_prim, ec))
        for (const auto& de : fs::directory_iterator(src_prim, ec))
            if (de.is_regular_file() && de.path().extension() == ".py")
                fs::copy_file(de.path(), dest_prim / de.path().filename(),
                              fs::copy_options::overwrite_existing, ec);
    // 4. Site-packages absolute path.
    const fs::path venv_py = env_root / "bin" / "python";
    std::string site = run_cmd_capture(
        "\"" + venv_py.string() + "\" -c 'import sysconfig; print(sysconfig.get_paths()[\"purelib\"])'");
    out_site = site.empty() ? "" : fs::weakly_canonical(site, ec).string();
    return true;
}

// ═══════════════════════════════════════════════════════════════════════════
// import: Validation of integrity Reconstruction of venv → Offline pip Load → Copy → Print config Snippets
// ═══════════════════════════════════════════════════════════════════════════
int cmd_import(const std::vector<std::string>& args, const std::string& venvs_dir) {
    std::string pkg_path, name_override, python_override;
    bool force = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--name") { if (i + 1 < args.size()) name_override = args[++i]; }
        else if (a == "--python") { if (i + 1 < args.size()) python_override = args[++i]; }
        else if (a == "--force") force = true;
        else if (a.rfind("--", 0) == 0 || a[0] == '-') { std::cerr << r2r::cli::tr("未知选项: ") << a << "\n"; return 2; }
        else if (pkg_path.empty()) pkg_path = a;
        else { std::cerr << r2r::cli::tr("多余参数: ") << a << "\n"; return 2; }
    }
    if (pkg_path.empty()) {
        std::cerr << r2r::cli::tr("用法: r2r env import <包.tar.gz> [--name 环境名] [--python 路径|版本] [--force]\n");
        return 2;
    }
    std::error_code ec;
    if (!fs::exists(pkg_path, ec)) { std::cerr << r2r::cli::tr("包不存在: ") << pkg_path << "\n"; return 1; }
    fs::path pkg_abs = fs::absolute(pkg_path, ec);

    // 1. unpacks to a temporary directory.
    char tmpl[] = "/tmp/r2r_import_XXXXXX";
    char* tmp_c = mkdtemp(tmpl);
    if (!tmp_c) { std::cerr << r2r::cli::tr("建临时目录失败\n"); return 1; }
    const fs::path tmp = tmp_c;
    if (run_cmd("tar -xzf \"" + pkg_abs.string() + "\" -C \"" + tmp.string() + "\"") != 0) {
        std::cerr << r2r::cli::tr("解包失败\n"); fs::remove_all(tmp, ec); return 1;
    }

    // 2. looks for the root (the only subdirectories under tmp).
    fs::path pkg_root;
    for (const auto& de : fs::directory_iterator(tmp, ec))
        if (de.is_directory()) { pkg_root = de.path(); break; }
    if (pkg_root.empty()) { std::cerr << r2r::cli::tr("包结构异常（无顶层目录）\n"); fs::remove_all(tmp, ec); return 1; }

    // 3. Pre-validation of completeness (core assurance of cross-device migration).
    std::string verr = verify_sha256sums(pkg_root);
    if (!verr.empty()) {
        std::cerr << r2r::cli::tr("\033[1;31m完整性校验失败: ") << verr << r2r::cli::tr("\033[0m\n拒绝导入。\n");
        fs::remove_all(tmp, ec);
        return 1;
    }
    std::cout << r2r::cli::tr("✓ SHA256 完整性校验通过\n");

    // 4. Reading metadata.
    json meta;
    { std::ifstream mf(pkg_root / "metadata.json");
      if (!mf) { std::cerr << r2r::cli::tr("缺 metadata.json\n"); fs::remove_all(tmp, ec); return 1; }
      try { mf >> meta; } catch (...) { std::cerr << r2r::cli::tr("metadata.json 解析失败\n"); fs::remove_all(tmp, ec); return 1; } }
    std::string env_name = name_override.empty() ? meta.value("env_name", "") : name_override;
    std::string py_ver = meta.value("python_version", "");
    std::string pkg_platform = meta.value("platform", "");
    if (env_name.empty()) { std::cerr << r2r::cli::tr("无法确定环境名（metadata 缺 env_name，且未给 --name）\n"); fs::remove_all(tmp, ec); return 1; }

    // Platform tip (relevant to wheels platform).
    std::string here_platform = run_cmd_capture("uname -m");
    if (!pkg_platform.empty() && !here_platform.empty() && pkg_platform != here_platform)
        std::cerr << r2r::cli::tr("\033[1;33m警告: 包为 ") << pkg_platform << r2r::cli::tr(" 构建，本机是 ") << here_platform
                  << r2r::cli::tr("，wheels 可能不兼容。\033[0m\n");

    // 5. builds venv.
    const fs::path env_root = fs::path(venvs_dir) / env_name;
    if (fs::exists(env_root, ec)) {
        if (!force) { std::cerr << r2r::cli::tr("环境已存在: ") << env_root.string() << r2r::cli::tr("（--force 覆盖）\n"); fs::remove_all(tmp, ec); return 1; }
        fs::remove_all(env_root, ec);
    }
    fs::create_directories(env_root, ec);
    std::string py = python_override.empty() ? python_from_version(py_ver) : python_override;
    if (py.find('/') == std::string::npos && py.rfind("python", 0) != 0) py = "python" + py;  // "3.11"→python3.11
    std::cout << r2r::cli::tr("用解释器 '") << py << r2r::cli::tr("' 重建 venv（包记录 ") << py_ver << "）\n";
    if (run_cmd("\"" + py + "\" -m venv --copies \"" + env_root.string() + "\"") != 0 ||
        !venv_ready(env_root)) {
        std::cerr << r2r::cli::tr("venv 创建失败（解释器 '") << py << r2r::cli::tr("' 是否存在？可用 --python 指定）\n");
        fs::remove_all(tmp, ec); return 1;
    }

    // 6. Offline pip install (--no-index-find-links).
    const fs::path venv_pip = env_root / "bin" / "pip";
    const fs::path wheels_dir = pkg_root / "wheels";
    const fs::path req = pkg_root / "requirements.txt";
    if (fs::exists(req, ec) && fs::file_size(req, ec) > 0) {
        int rc = run_cmd("\"" + venv_pip.string() + "\" install --no-index --find-links=\"" +
                         wheels_dir.string() + "\" -r \"" + req.string() + "\"");
        if (rc != 0)
            std::cerr << r2r::cli::tr("\033[1;33m警告: 离线 pip install 未完全成功（wheels 可能不全，或需联网补装）。\033[0m\n");
    }

    // 7. to copy to venvs/<env>/primitives/.
    const fs::path dest_prim = env_root / "primitives";
    fs::create_directories(dest_prim, ec);
    int prim_n = 0;
    const fs::path src_prim = pkg_root / "primitives";
    if (fs::exists(src_prim, ec)) {
        for (const auto& de : fs::directory_iterator(src_prim, ec)) {
            if (de.is_regular_file() && de.path().extension() == ".py") {
                fs::copy_file(de.path(), dest_prim / de.path().filename(),
                              fs::copy_options::overwrite_existing, ec);
                ++prim_n;
            }
        }
    }

    // 8. counts site-packages, printing config clips + tips.
    const fs::path venv_py = env_root / "bin" / "python";
    std::string site = run_cmd_capture(
        "\"" + venv_py.string() + "\" -c 'import sysconfig; print(sysconfig.get_paths()[\"purelib\"])'");
    std::string abs_site = site.empty() ? "" : fs::weakly_canonical(site, ec).string();

    fs::remove_all(tmp, ec);

    std::cout << r2r::cli::tr("\n\033[1;32m✓ 环境 '") << env_name << r2r::cli::tr("' 已导入\033[0m\n")
              << "  venv:     " << fs::weakly_canonical(env_root, ec).string() << "\n"
              << r2r::cli::tr("  原语:     ") << prim_n << r2r::cli::tr(" 个 → ") << dest_prim.string() << "\n"
              << "  site:     " << (abs_site.empty() ? r2r::cli::tr("(未确定)") : abs_site) << "\n";
    std::cout << r2r::cli::tr("\n\033[1;33m下一步（必需，手动）：\033[0m\n")
              << r2r::cli::tr("  1. 确保本机已构建对应 Python 版本的 worker（如 r2r_worker_py311）——包不含 worker。\n")
              << r2r::cli::tr("  2. 把以下片段加入 config 的 extensions.environments：\n\n")
              << "    environments:\n"
              << "      - name: " << env_name << "\n"
              << r2r::cli::tr("        python_worker_bin: <已构建的 r2r_worker_py3XX 路径>\n")
              << "        venv_site: " << (abs_site.empty() ? "<venv site-packages>" : abs_site) << "\n"
              << "        pool_size: 1\n"
              << r2r::cli::tr("  3. daemon 需重启才会扫描到导入的原语。\n");
    return 0;
}
