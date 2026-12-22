#include "cli_i18n.hpp"
/**
 * @file cli_secret.cpp
 * @brief `r2r secret getset→generate': read and write** project config file** cluster_secret.
 *
 * cluster_secret is the trust base for cluster security (which is the source of HMAC signatures and + KEK seals), and the cluster as a whole must be consistent.
 * This command group is** pure local file operation** (not even daemon): read to die at daemon start, effective next time.
 *
 *   r2r secret get      [--config PATH] reads and prints the full text (for copying to other nodes)
 *   r2r secret set < > [--config PATH] to replace cluster_secret lines in place for config
 *   r2r secret generate [--config PATH] generates random 64hex strong key writing and printing (used by CA)
 *
 * When no --config: CWD trace to project. yaml → a config file to which it points;
 * If you can't find the project, you can go back to ./config/node.yaml.
 *
 * Replace in situ only with the line `cluster_secret:` and do not rewrite the entire config - the comment / field that the user changed manually.
 */
#include "r2r/core/config_loader.hpp"

#include <spdlog/spdlog.h>
#include <openssl/rand.h>

#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

const char* kRed    = "\033[1;31m";
const char* kGreen  = "\033[1;32m";
const char* kYellow = "\033[1;33m";
const char* kReset  = "\033[0m";

constexpr const char* kPlaceholder = "CHANGE_ME_shared_cluster_secret";

// Generates 32 byte CSPRNG →64-bit hexadecimal. Reuse the auth_manager mode (RAND_bytes).
std::string gen_random_secret() {
    unsigned char buf[32];
    if (RAND_bytes(buf, sizeof(buf)) != 1) {
        throw std::runtime_error(r2r::cli::tr("OpenSSL RAND_bytes failed（系统熵不足？）"));
    }
    std::ostringstream ss;
    ss << std::hex << std::setfill('0');
    for (unsigned char c : buf) ss << std::setw(2) << static_cast<int>(c);
    return ss.str();
}

// Trace project.yaml from CWD; read its `config:` key (relative project root) to spell the config path.
// Cannot find return empty. Very simple yaml resolution: Only top layer `config:` rows.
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
                // Top Layer config: (no lead blank)
                if (line.rfind("config:", 0) == 0) {
                    std::string v = line.substr(7);
                    // trim +, get the quotes.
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

// Positioning config for operation: Priority --config, secondary retroactive, final return to ./config/node.yaml.
// Return: Read the "Current Load Project" status file recorded by daemon and take its config_path.
// The path rules are consistent with state_file_path for daemon_main: XDG_STATE_HOME or ~/.local/state.
// This way "project load" can be recognized even if CWD is not in the project catalogue, the secret command.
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
    // Very simple JSON take value: Find "config_path": "...". Avoid nlohmann relying on this TU.
    auto pos = content.find("\"config_path\"");
    if (pos == std::string::npos) return "";
    pos = content.find('"', pos + 13);          // Start quote for value after config_path
    if (pos == std::string::npos) return "";
    auto start = pos + 1;
    auto end = content.find('"', start);
    if (end == std::string::npos) return "";
    return content.substr(start, end - start);
}

std::string resolve_config(const std::string& explicit_path) {
    if (!explicit_path.empty()) return explicit_path;
    // 1 CWD Trace Project Project.yaml
    std::string p = locate_config_from_project();
    if (!p.empty()) return p;
    // 2 daemon recorded current loading project (intuitive source of "I Loaded Project")
    p = config_from_loaded_project();
    if (!p.empty() && fs::exists(p)) return p;
    // 3 Back to Current Directory
    return "config/node.yaml";
}

// Reads the current value of cluster_secret from the config file. The missing security/ key returns the empty string.
std::string read_secret(const std::string& config_path) {
    std::ifstream f(config_path);
    if (!f) return "";
    std::string line;
    // Matches a `  cluster_secret: "..."` or no quote. Custom separator RE: Regular contains a )" sequence.
    // Use the default R"(...)" will be cut early.
    std::regex re(R"RE(^\s*cluster_secret:\s*"?([^"\r\n]*)"?\s*$)RE");
    while (std::getline(f, line)) {
        std::smatch m;
        if (std::regex_match(line, m, re)) return m[1].str();
    }
    return "";
}

// Replaces cluster_secret rows in situ with config. Successfully returns true.
// If there is no cluster_secret line or security: paragraph, return false (attach the user to config no security).
bool write_secret(const std::string& config_path, const std::string& new_secret) {
    std::ifstream in(config_path);
    if (!in) {
        std::cerr << kRed << r2r::cli::tr("无法读取 config: ") << config_path << kReset << "\n";
        return false;
    }
    std::vector<std::string> lines;
    std::string line;
    bool replaced = false;
    bool saw_security = false;
    std::regex re_secret(R"(^(\s*)cluster_secret:\s*.*$)");
    std::regex re_security(R"(^security:\s*$)");
    std::smatch m;
    while (std::getline(in, line)) {
        if (std::regex_match(line, re_security)) saw_security = true;
        if (!replaced && std::regex_match(line, m, re_secret)) {
            // Keep original indentation
            lines.push_back(m[1].str() + "cluster_secret: \"" + new_secret + "\"");
            replaced = true;
        } else {
            lines.push_back(line);
        }
    }
    in.close();

    if (!replaced) {
        // There is a security segment without cluster_secret row: insert a row after security: row.
        if (saw_security) {
            std::vector<std::string> out;
            for (const auto& l : lines) {
                out.push_back(l);
                if (std::regex_match(l, re_security)) {
                    out.push_back("  cluster_secret: \"" + new_secret + "\"");
                    replaced = true;
                }
            }
            lines.swap(out);
        }
    }
    if (!replaced) {
        std::cerr << kRed << r2r::cli::tr("config 里没有 security 段，无法写 cluster_secret：") << config_path
                  << kReset << r2r::cli::tr("\n  （用 `r2r project create` 生成带 security 的 config，或手动加 security: 段）\n");
        return false;
    }

    // Atomic writing: temporary document + rename.
    std::string tmp = config_path + ".tmp";
    std::ofstream out(tmp);
    if (!out) {
        std::cerr << kRed << r2r::cli::tr("无法写临时文件: ") << tmp << kReset << "\n";
        return false;
    }
    for (const auto& l : lines) out << l << "\n";
    out.close();
    std::error_code ec;
    fs::rename(tmp, config_path, ec);
    if (ec) {
        std::cerr << kRed << r2r::cli::tr("重命名失败: ") << ec.message() << kReset << "\n";
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

void print_usage() {
    std::cout <<
        r2r::cli::tr("用法: r2r secret <get|set|generate> [--config PATH]\n"
        "  get              读并打印当前 cluster_secret 明文（供拷贝到其他节点）\n"
        "  set <值>         把 cluster_secret 设为指定值\n"
        "  generate         生成随机 64hex 强密钥并写入（CA 节点用；其余节点 set 同值）\n"
        "\n"
        "  --config PATH    指定 config 文件（默认：上溯找工程的 config，否则 ./config/node.yaml）\n"
        "\n"
        "cluster_secret 是集群总钥匙，全集群必须一致；改后需重启 daemon 生效。\n");
}

// Parsing --config, remaining non-options token inpos.
std::string extract_config(std::vector<std::string>& args, std::vector<std::string>& pos) {
    std::string config_path;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--config") { if (i + 1 < args.size()) config_path = args[++i]; }
        else if (args[i].rfind("--config=", 0) == 0) config_path = args[i].substr(9);
        else pos.push_back(args[i]);
    }
    return config_path;
}

}  // namespace

int run_secret(const std::vector<std::string>& args_in) {
    spdlog::set_level(spdlog::level::warn);  // Local command. Crush the info noise.
    std::vector<std::string> args = args_in;
    if (args.empty() || args[0] == "-h" || args[0] == "--help") { print_usage(); return args.empty() ? 2 : 0; }

    std::string sub = args[0];
    std::vector<std::string> rest(args.begin() + 1, args.end());
    std::vector<std::string> pos;
    std::string config_path = resolve_config(extract_config(rest, pos));

    if (sub == "get") {
        if (!fs::exists(config_path)) {
            std::cerr << kRed << r2r::cli::tr("config 不存在: ") << config_path << kReset << "\n";
            return 1;
        }
        std::string s = read_secret(config_path);
        if (s.empty()) {
            std::cerr << kYellow << r2r::cli::tr("该 config 未设置 cluster_secret。") << kReset << "\n";
            return 1;
        }
        if (s == kPlaceholder) {
            std::cerr << kYellow << r2r::cli::tr("cluster_secret 仍是占位符（尚未设置）。用 `r2r secret set <值>` "
                         "或 `r2r secret generate` 设置。") << kReset << "\n";
            return 1;
        }
        // Print explicitly to stdout (for copying); Safely alert to stderr, not to contaminate the pipe.
        std::cout << s << "\n";
        std::cerr << kYellow << r2r::cli::tr("注意：明文已打印，会进终端历史/日志；拷贝后注意清理。") << kReset << "\n";
        return 0;
    }

    if (sub == "set") {
        if (pos.empty()) { std::cerr << kRed << r2r::cli::tr("缺少值：r2r secret set <值>") << kReset << "\n"; return 2; }
        const std::string& val = pos[0];
        if (!fs::exists(config_path)) {
            std::cerr << kRed << r2r::cli::tr("config 不存在: ") << config_path << kReset << "\n";
            return 1;
        }
        if (!write_secret(config_path, val)) return 1;
        std::cout << kGreen << r2r::cli::tr("✓ cluster_secret 已写入 ") << config_path << kReset << "\n"
                  << kYellow << r2r::cli::tr("  改后需重启 daemon 生效；全集群所有节点须设为同一值。") << kReset << "\n";
        return 0;
    }

    if (sub == "generate") {
        if (!fs::exists(config_path)) {
            std::cerr << kRed << r2r::cli::tr("config 不存在: ") << config_path
                      << r2r::cli::tr("（先 `r2r project create` 生成工程）") << kReset << "\n";
            return 1;
        }
        std::string s;
        try { s = gen_random_secret(); }
        catch (const std::exception& e) { std::cerr << kRed << e.what() << kReset << "\n"; return 1; }
        if (!write_secret(config_path, s)) return 1;
        std::cout << kGreen << r2r::cli::tr("✓ 已生成随机 cluster_secret 并写入 ") << config_path << kReset << "\n\n"
                  << s << "\n\n"
                  << kYellow << r2r::cli::tr("把上面这个值拷到集群其他节点：`r2r secret set ") << s.substr(0, 8)
                  << r2r::cli::tr("...`（完整值）。改后重启 daemon 生效。") << kReset << "\n";
        return 0;
    }

    std::cerr << kRed << r2r::cli::tr("未知子命令: ") << sub << kReset << "\n";
    print_usage();
    return 2;
}
