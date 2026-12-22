#include "cli_i18n.hpp"
/**
 * @file cli_msg.cpp
 * @brief 'r2r msg list→hash→check ': View and verify port data type (ROS2 .msg compatible)
 *
 *   r2r msg list [ prefix ] [--json] lists loaded types (inline + Project msgs + R2R_MSG_PATH)
 *   r2r msg show < type > [--json] fields, constants, Hash, source files
 *   r2r msg Hash < Type RIHS01 Hash (consistent with ROS2 Iron/ Jazzy)
 *   r2r msg check [ Catalogue ...] Parsing Catalogue (<root>/<pkg>/msg/*.msg), syntax error / conflict / unsolved references
 *
 * Pure local operation, not even daemon. Project catalogue: CWD trace to project.yaml, to scale msgs/; also --msg-dir.
 */
#include "r2r/core/msg_types.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using r2r::core::MsgTypeRegistry;

namespace {

void usage() {
    std::cout << r2r::cli::tr("用法:\n"
                 "  r2r_cli msg list [前缀] [--json]\n"
                 "  r2r_cli msg show <类型> [--json]\n"
                 "  r2r_cli msg hash <类型>\n"
                 "  r2r_cli msg check [目录...]\n"
                 "选项:\n"
                 "  --msg-dir D   额外加载 D/<pkg>/msg/*.msg（可多次）\n"
                 "类型名形如 sensor_msgs/msg/Image（可简写 sensor_msgs/Image）。\n");
}

// CWD trace project.yaml back to its equivalent msgs/ (no return empty)
std::string find_project_msgs() {
    std::error_code ec;
    for (fs::path p = fs::current_path(ec); !p.empty(); p = p.parent_path()) {
        if (fs::exists(p / "project.yaml", ec)) {
            auto m = p / "msgs";
            return fs::is_directory(m, ec) ? m.string() : "";
        }
        if (p == p.parent_path()) break;
    }
    return "";
}

void print_errors(const std::vector<std::string>& errs) {
    for (const auto& e : errs) std::cerr << "\033[1;31m[error]\033[0m " << e << "\n";
}

}  // namespace

int run_msg(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "-h" || args[0] == "--help" || args[0] == "help") {
        usage();
        return args.empty() ? 1 : 0;
    }
    const std::string sub = args[0];
    bool as_json = false;
    std::vector<std::string> pos, extra_dirs;
    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--json") as_json = true;
        else if (args[i] == "--msg-dir" && i + 1 < args.size()) extra_dirs.push_back(args[++i]);
        else pos.push_back(args[i]);
    }

    // Check to use a stand-alone registry: look only at the built-in + specified directory to avoid hiding problems from other sources in the global
    MsgTypeRegistry local;
    MsgTypeRegistry& reg = (sub == "check") ? local : MsgTypeRegistry::global();
    if (auto pm = find_project_msgs(); !pm.empty()) reg.add_root(pm);
    for (const auto& d : extra_dirs) reg.add_root(d);

    if (sub == "list") {
        const std::string prefix = pos.empty() ? "" : pos[0];
        nlohmann::json out = nlohmann::json::array();
        for (const auto& n : reg.names()) {
            if (n.rfind(prefix, 0) != 0) continue;
            if (as_json) out.push_back(n);
            else std::cout << n << "\n";
        }
        if (as_json) std::cout << out.dump(2) << "\n";
        print_errors(reg.load_errors());
        return reg.load_errors().empty() ? 0 : 1;
    }

    if (sub == "show" || sub == "hash") {
        if (pos.empty()) {
            usage();
            return 1;
        }
        auto d = reg.get(pos[0]);
        if (!d) {
            std::cerr << r2r::cli::tr("未知类型: ") << pos[0] << r2r::cli::tr("（`r2r_cli msg list` 查看可用类型）\n");
            return 1;
        }
        std::string hash;
        try {
            hash = reg.type_hash(d->full_name());
        } catch (const std::exception& e) {
            std::cerr << e.what() << "\n";
            return 1;
        }
        if (sub == "hash") {
            std::cout << hash << "\n";
            return 0;
        }
        if (as_json) {
            nlohmann::json j;
            j["type"] = d->full_name();
            j["hash"] = hash;
            j["source"] = d->source;
            j["fields"] = nlohmann::json::array();
            for (const auto& f : d->fields)
                j["fields"].push_back({{"name", f.name}, {"type", f.type.to_string()}, {"comment", f.comment}});
            j["constants"] = d->constants;
            std::cout << j.dump(2) << "\n";
            return 0;
        }
        std::cout << d->full_name() << "\n  hash:   " << hash << "\n  source: " << d->source << "\n";
        for (const auto& c : d->constants) std::cout << "  const  " << c << "\n";
        for (const auto& f : d->fields) {
            std::cout << "  " << f.type.to_string() << " " << f.name;
            if (!f.comment.empty()) {
                auto nl = f.comment.find('\n');
                std::cout << "    # " << f.comment.substr(0, nl);
            }
            std::cout << "\n";
        }
        return 0;
    }

    if (sub == "check") {
        size_t n = 0;
        for (const auto& d : pos) {
            std::error_code ec;
            if (!fs::is_directory(d, ec)) {
                std::cerr << r2r::cli::tr("目录不存在: ") << d << "\n";
                return 1;
            }
            n += reg.add_root(d);
        }
        auto errs = reg.load_errors();
        auto unresolved = reg.check_resolved();
        errs.insert(errs.end(), unresolved.begin(), unresolved.end());
        print_errors(errs);
        std::cout << (errs.empty() ? r2r::cli::tr("\033[1;32m通过\033[0m") : r2r::cli::tr("\033[1;31m失败\033[0m")) << r2r::cli::tr("：共 ")
                  << reg.names().size() << r2r::cli::tr(" 个类型（本次新增 ") << n << r2r::cli::tr(" 个文件），") << errs.size()
                  << r2r::cli::tr(" 个错误\n");
        return errs.empty() ? 0 : 1;
    }

    usage();
    return 1;
}
