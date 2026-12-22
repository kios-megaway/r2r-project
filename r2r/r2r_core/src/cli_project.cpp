#include "cli_i18n.hpp"
// Local project configuration, scaffold registration and environment management.
#include "cli_project.hpp"
#include "cli_files.hpp"
#include <yaml-cpp/yaml.h>
#include <map>
#include "cli_env_pkg.hpp"   // export_env_into / import_env_from / sha256 / verify
#include "cli_scaffold.hpp"  // generate_task_yaml (tasks reuse scaffolding)
#include "r2r/core/primitive_catalog.hpp"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>
#include <sys/wait.h>
#include <openssl/rand.h>
#include <iomanip>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {
// Generates 32 byte CSPRNG → 64 hex strong key (gen_random_secret with cli_secret.cpp).
// The --gen-secret / wizard "random generation" is used. Failed to drop an anomaly.
std::string project_gen_secret() {
    unsigned char buf[32];
    if (RAND_bytes(buf, sizeof(buf)) != 1) throw std::runtime_error("RAND_bytes failed");
    std::ostringstream ss; ss << std::hex << std::setfill('0');
    for (unsigned char c : buf) ss << std::setw(2) << static_cast<int>(c);
    return ss.str();
}
}  // namespace

// lint sub-command entrance (defined as cli_lint.cpp). Run it again after the project has been saved and quotes the " task.
// Static errors such as ", which does not exist in the primitive / port, are reported at the time of storage (rather than during the equivalent running period).
int run_lint(const std::vector<std::string>& args);

// env sub-commandal entrance (defined as cli_env.cpp). project env reuses it by --venvs-dir to put venv
// Direct to <proj>/venvs/ within the project, and then automatically register in project.yaml.
int run_env(const std::vector<std::string>& args);

namespace r2r::project {
namespace {

const char* RST = "\033[0m";
const char* GRN = "\033[1;32m";
const char* RED = "\033[1;31m";
const char* YEL = "\033[1;33m";
const char* CYN = "\033[1;36m";

int run_cmd(const std::string& cmd) {
    int rc = std::system(cmd.c_str());
    return rc == -1 ? -1 : (WIFEXITED(rc) ? WEXITSTATUS(rc) : -1);
}

std::string now_iso() {
    std::time_t t = std::time(nullptr);
    char iso[32];
    std::strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S", std::localtime(&t));
    return iso;
}

// Double quote string for yaml (converted to \ and ").
std::string yq(const std::string& text) { return json(text).dump(); }

// yaml row list of ["a", "b"] (empty []).
std::string yaml_list(const std::vector<std::string>& v) {
    std::string out = "[";
    for (size_t i = 0; i < v.size(); ++i) { if (i) out += ", "; out += yq(v[i]); }
    return out + "]";
}

}  // namespace

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t comma = s.find(',', start);
        std::string seg = s.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        size_t b = seg.find_first_not_of(" \t"), e = seg.find_last_not_of(" \t");
        if (b != std::string::npos) out.push_back(seg.substr(b, e - b + 1));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

std::string join_csv(const std::vector<std::string>& v) {
    std::string j;
    for (size_t i = 0; i < v.size(); ++i) { if (i) j += ","; j += v[i]; }
    return j;
}

namespace {
// End "tcp/IP:port" / nud IP → host part (same calibration with daemon startup check)
std::string endpoint_host(const std::string& ep) {
    std::string h = ep;
    const bool full = h.find('/') != std::string::npos;
    if (full) h = h.substr(h.find('/') + 1);
    if (full) if (auto c = h.rfind(':'); c != std::string::npos) h = h.substr(0, c);
    return h;
}
}  // namespace

std::vector<std::string> validate_network(const ProjectManifest& p) {
    std::vector<std::string> errs;
    if (!p.robot_vendor.empty() || !p.robot_product.empty()) try {
        (void)r2r::core::RobotModel::from_json({{"vendor", p.robot_vendor}, {"product", p.robot_product}});
    } catch (const std::exception& error) { errs.push_back(error.what()); }
    if (p.zenoh_mode != "peer" && p.zenoh_mode != "client")
        errs.push_back(r2r::cli::tr("zenoh mode 只能是 peer 或 client（当前 '") + p.zenoh_mode + "'）");
    if (p.zenoh_mode == "client" && p.zenoh_connect.empty())
        errs.push_back(r2r::cli::tr("client 模式必须填 connect（不做组播发现，只连 connect 里的节点）"));
    if (!p.zenoh_listen.empty()) {
        const bool concrete = p.interface_ip != "auto" && !p.interface_ip.empty() &&
                              p.interface_ip.find('/') == std::string::npos;
        if (!concrete) {
            errs.push_back(r2r::cli::tr("填了 listen 时 interface_ip 必须是具体 IP（它是 Worker 回连地址，须出现在 listen 里）"));
        } else {
            bool covered = false;
            for (const auto& ep : p.zenoh_listen) {
                auto h = endpoint_host(ep);
                if (h == p.interface_ip || h == "0.0.0.0") { covered = true; break; }
            }
            if (!covered)
                errs.push_back(r2r::cli::tr("listen 未包含 interface_ip ") + p.interface_ip + r2r::cli::tr("（daemon 会拒绝启动）"));
        }
    }
    return errs;
}

namespace {

std::string strip_scalar(std::string v) {
    size_t b = v.find_first_not_of(" \t");
    if (b == std::string::npos) return "";
    v = v.substr(b);
    size_t e = v.find_last_not_of(" \t\r\n");
    v = v.substr(0, e + 1);
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    return v;
}

}  // namespace

// – Project.yaml read and write – _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _

bool write_project_yaml(const ProjectManifest& p, const std::string& proj_root) {
    std::ostringstream f;
    f << r2r::cli::tr("# R2R 工程清单（由 `r2r project` 维护）。\n")
      << "name: " << yq(p.name) << "\n"
      << "created_at: " << yq(p.created_at) << "\n"
      << "r2r_version: " << yq(p.r2r_version) << "\n"
      << "\n"
      << r2r::cli::tr("# 各部分相对工程根的路径\n")
      << "config: " << yq(p.config_rel) << "\n"
      << "manifest: " << yq(p.manifest_rel) << "\n"
      << "tasks: " << yq(p.tasks_rel) << "\n"
      << "primitives: " << yq(p.primitives_rel) << "\n"
      << "\n"
      << r2r::cli::tr("# 节点身份与网络\n")
      << "node_uuid: " << yq(p.node_uuid) << "\n"
      << "morphology: " << yq(p.morphology) << "\n";
    // Grouping labels support commas-separated lists.
    // empty. See generate_manifest_yaml for groups: for manifest.
    if (p.groups.empty()) {
        f << r2r::cli::tr("# groups: \"groupA,groupB\"   # 可选：节点分组，task step 用 requirements.group 定向\n");
    } else {
        std::string joined;
        for (size_t i = 0; i < p.groups.size(); ++i) {
            if (i) joined += ",";
            joined += p.groups[i];
        }
        f << "groups: " << yq(joined) << "\n";
    }
    f << "robot_name: " << yq(p.robot_name) << "\n"
      << "robot_vendor: " << yq(p.robot_vendor) << "\n"
      << "robot_product: " << yq(p.robot_product) << "\n";
    f << "interface_ip: " << yq(p.interface_ip) << "\n"
      << "zenoh_port: " << p.zenoh_port << "\n"
      << "zenoh_mode: " << yq(p.zenoh_mode) << "\n"
      << "zenoh_connect: " << yq(join_csv(p.zenoh_connect)) << "\n"
      << "zenoh_listen: " << yq(join_csv(p.zenoh_listen)) << "\n"
      << "vis_port: " << p.vis_port << "\n"
      << "socket_path: " << yq(p.socket_path) << "\n"
      << "\n"
      << r2r::cli::tr("# 集群安全（写进 config 的 security 块）。sec_cluster_secret 非空则为明文密钥，\n")
      << r2r::cli::tr("# 与 config 一致会明文落盘——别把带真密钥的 project.yaml 进 git。\n")
      << "sec_role: " << yq(p.sec_role) << "\n"
      << "sec_require_auth: " << (p.sec_require_auth ? "true" : "false") << "\n"
      << "sec_encrypt: " << (p.sec_encrypt ? "true" : "false") << "\n"
      << "sec_rotation_enabled: " << (p.sec_rotation_enabled ? "true" : "false") << "\n"
      << "sec_rotation_interval_s: " << p.sec_rotation_interval_s << "\n"
      << "sec_cluster_secret: " << yq(p.sec_cluster_secret) << "\n"
      << "\n"
      << r2r::cli::tr("# 命名环境（迁移时按此重建 venv）\n")
      << "environments:\n";
    if (p.environments.empty()) {
        f << "  []\n";
    } else {
        for (const auto& e : p.environments)
            f << "  - name: " << yq(e.name) << "\n"
              << "    python: " << yq(e.python) << "\n";
    }
    auto path = fs::path(proj_root) / "project.yaml";
    auto document = fs::exists(path) ? YAML::LoadFile(path.string()) : YAML::Node(YAML::NodeType::Map);
    auto updates = YAML::Load(f.str());
    for (const auto& item : updates) {
        const auto key=item.first.as<std::string>();
        if(key=="environments" && document[key].IsSequence()) {
            YAML::Node merged(YAML::NodeType::Sequence);
            for(const auto& next:item.second) {
                YAML::Node row=YAML::Clone(next);
                for(const auto& old:document[key])if(old["name"].as<std::string>()==next["name"].as<std::string>()) {
                    row=YAML::Clone(old);row["python"]=next["python"];
                }
                merged.push_back(row);
            }
            document[key]=merged;
        } else document[key]=item.second;
    }
    if (p.groups.empty()) document.remove("groups");
    r2r::cli::atomic_write(path, YAML::Dump(document) + "\n");
    return true;
}

bool load_project(const std::string& dir, ProjectManifest& out, std::string& proj_root) {
    // Retrospect project.yaml (simulate git for .git).
    std::error_code ec;
    fs::path cur = fs::absolute(dir.empty() ? "." : dir, ec);
    fs::path found;
    for (int depth = 0; depth < 64 && !cur.empty(); ++depth) {
        if (fs::exists(cur / "project.yaml", ec)) { found = cur; break; }
        if (cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    if (found.empty()) return false;
    proj_root = found.string();

    auto doc = YAML::LoadFile((found / "project.yaml").string());
    auto text = [&](const char* key, std::string& value) {
        if (doc[key] && !doc[key].IsNull()) value = doc[key].as<std::string>();
    };
    text("name", out.name);
    text("created_at", out.created_at);
    text("r2r_version", out.r2r_version);
    text("config", out.config_rel);
    text("manifest", out.manifest_rel);
    text("tasks", out.tasks_rel);
    text("primitives", out.primitives_rel);
    text("node_uuid", out.node_uuid);
    text("morphology", out.morphology);
    text("robot_name", out.robot_name);
    text("robot_vendor", out.robot_vendor);
    text("robot_product", out.robot_product);
    text("interface_ip", out.interface_ip);
    text("zenoh_mode", out.zenoh_mode);
    text("socket_path", out.socket_path);
    text("sec_role", out.sec_role);
    text("sec_cluster_secret", out.sec_cluster_secret);
    if (doc["zenoh_port"]) out.zenoh_port = doc["zenoh_port"].as<int>();
    if (doc["vis_port"]) out.vis_port = doc["vis_port"].as<int>();
    if (doc["sec_rotation_interval_s"]) out.sec_rotation_interval_s = doc["sec_rotation_interval_s"].as<int>();
    if (doc["sec_require_auth"]) out.sec_require_auth = doc["sec_require_auth"].as<bool>();
    if (doc["sec_encrypt"]) out.sec_encrypt = doc["sec_encrypt"].as<bool>();
    if (doc["sec_rotation_enabled"]) out.sec_rotation_enabled = doc["sec_rotation_enabled"].as<bool>();
    auto strings = [&](const char* key, std::vector<std::string>& target) {
        if (!doc[key] || doc[key].IsNull()) return;
        target.clear();
        if (doc[key].IsSequence()) for (const auto& item : doc[key]) target.push_back(item.as<std::string>());
        else target = split_csv(doc[key].as<std::string>());
    };
    strings("groups", out.groups);
    strings("zenoh_connect", out.zenoh_connect);
    strings("zenoh_listen", out.zenoh_listen);
    out.environments.clear();
    if (doc["environments"]) for (const auto& entry : doc["environments"])
        out.environments.push_back({entry["name"].as<std::string>(), entry["python"].as<std::string>("")});
    return true;
}

// _Config/manifest generator _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _

std::string generate_node_config_yaml(const ProjectManifest& p) {
    std::string sock = p.socket_path.empty() ? ("/tmp/r2r_" + p.name + ".sock") : p.socket_path;
    std::ostringstream os;
    os << r2r::cli::tr("# 由 `r2r project` 生成的 daemon 配置。相对路径相对本文件目录（config/）解析。\n")
       << "node:\n"
       << "  manifest_path: " << yq(fs::path(p.manifest_rel).lexically_relative(fs::path(p.config_rel).parent_path()).string()) << "\n"
       << "  log_level: \"info\"\n\n"
       << "network:\n"
       << r2r::cli::tr("  # interface_ip: auto=自动探测 | 具体IP | 网段(如 192.168.20.0/24) | 网卡名见 interface_name\n")
       << r2r::cli::tr("  #   DHCP 多网卡环境推荐用网段(IP 会变但网段不变);网段未匹配到本机 IP 会拒绝启动。\n")
       << "  interface_ip: " << yq(p.interface_ip) << "\n"
       << "  zenoh:\n"
       << r2r::cli::tr("    # mode: peer=对等发现（默认）| client=只连 connect 里的节点（机器人经算力设备接入时用）\n")
       << "    mode: " << yq(p.zenoh_mode) << "\n"
       << "    connect: " << yaml_list(p.zenoh_connect) << "\n";
    if (p.zenoh_listen.empty()) {
        os << r2r::cli::tr("    # listen: [有线口IP, WiFi口IP]   # 多网卡转发节点用；须含 interface_ip\n");
    } else {
        os << "    listen: " << yaml_list(p.zenoh_listen) << r2r::cli::tr("   # 须含 interface_ip（Worker 回连地址）\n");
    }
    os << "    listen_port: " << p.zenoh_port << "\n"
       << "  visualization:\n"
       << "    host: 127.0.0.1\n"
       << "    port: " << p.vis_port << "\n\n"
       << "collaboration:\n"
       << "  bidding_window_ms: 500\n"
       << "  silent_threshold: 0.1\n\n"
       << "tasks:\n"
       << "  config_path: " << yq(fs::path(p.tasks_rel).lexically_relative(fs::path(p.config_rel).parent_path()).string()) << "\n\n"
       << "time_sync:\n"
       << "  enabled: false\n\n"
       << "security:\n"
       << "  local_auth: true\n"
       << r2r::cli::tr("  # cluster_secret 是集群总钥匙（身份认证 + 密钥分发信任根），部署时必须改成\n")
       << r2r::cli::tr("  # 全集群一致的强密钥，带外预置、别进 git。\n")
       << "  cluster_secret: " << yq(p.sec_cluster_secret.empty()
              ? std::string("CHANGE_ME_shared_cluster_secret") : p.sec_cluster_secret) << "\n"
       << "  role: " << yq(p.sec_role) << r2r::cli::tr("        # ca=密钥签发者 | node=普通节点（向 CA 领钥）\n")
       << "  require_auth: " << (p.sec_require_auth ? "true" : "false")
       << r2r::cli::tr("   # RPC 身份校验（挡未授权节点注入任务/竞价）\n")
       << "  encrypt: " << (p.sec_encrypt ? "true" : "false")
       << r2r::cli::tr("        # 载荷加密（除发现外全加密，需集群有 1 个 ca 节点）\n");
    if (p.sec_role == "ca") {
        os << "  key_rotation_enabled: " << (p.sec_rotation_enabled ? "true" : "false")
           << r2r::cli::tr("   # CA 自动轮换会话密钥\n")
           << "  key_rotation_interval_s: " << p.sec_rotation_interval_s
           << r2r::cli::tr("   # 轮换周期(秒)，最小 60\n");
    }
    os << "\n"
       << "extensions:\n"
       << "  python_primitive_dir: " << yq(fs::path(p.primitives_rel).lexically_relative(fs::path(p.config_rel).parent_path()).string()) << "\n"
       << "  cpp_primitive_dir: \"../primitives/cpp\"\n"
       << "  worker_pool_size: 2\n";
    if (!p.environments.empty()) {
        os << "  environments:\n";
        for (const auto& e : p.environments) {
            // R2R_ROOT is set by the packaged daemon before loading this configuration.
            std::string wname = "r2r_worker";
            if (!e.python.empty()) {
                std::string digits;
                for (char c : e.python) if (c != '.') digits += c;   // "3.11" → "311"
                wname = "r2r_worker_py" + digits;
            }
            os << "    - name: " << yq(e.name) << "\n"
               << "      python_worker_bin: " << yq("${R2R_ROOT}/bin/" + wname) << "\n"
               << "      python_home: " << yq("${R2R_ROOT}/python/" + e.python) << "\n"
               << "      venv_site: " << yq("../venvs/" + e.name + "/lib/python" + e.python + "/site-packages") << "\n"
               << "      primitive_dir: " << yq("../venvs/" + e.name + "/primitives") << "\n"
               << "      pool_size: 1\n";
        }
    }
    os << "\ndaemon:\n"
       << "  socket_path: " << yq(sock) << "\n";
    return os.str();
}

std::string generate_manifest_yaml(const ProjectManifest& p,
                                   const std::vector<std::string>& capability_ids) {
    std::ostringstream os;
    os << r2r::cli::tr("# 由 `r2r project` 生成的节点 manifest。capability 权威字段是 id（不是 name）。\n")
       << "uuid: " << yq(p.node_uuid.empty() ? (p.name + "_node") : p.node_uuid) << "\n"
       << "morphology:\n"
       << "  type: " << yq(p.morphology) << "\n";
    // Grouping label: requirements.group for auction candidate filtering (task step).
    // There are references to the groups list, and there are no notes for placeholder tips.
    if (p.groups.empty()) {
        os << r2r::cli::tr("# groups: [groupA, groupB]   # 可选：节点分组标签，task step 用 requirements.group 定向\n");
    } else {
        os << "groups:\n";
        for (const auto& g : p.groups) os << "  - " << yq(g) << "\n";
    }
    // Robotic description: name for requirements.name orientation (only in clusters), vendor/project
    // spec.compatible matches the primitive. The full space is reserved for comment slots.
    if (p.robot_name.empty() && p.robot_vendor.empty() && p.robot_product.empty()) {
        os << r2r::cli::tr("# robot:                # 可选：机器人描述\n")
           << r2r::cli::tr("#   name: my_robot_01   # 自命名，task 用 requirements.name 定向，集群内应唯一\n")
           << r2r::cli::tr("#   vendor: Unitree     # 厂商，原语 compatible 匹配\n")
           << r2r::cli::tr("#   product: G1         # 产品\n");
    } else {
        os << "robot:\n";
        if (!p.robot_name.empty()) os << "  name: " << yq(p.robot_name) << "\n";
        if (!p.robot_vendor.empty()) os << "  vendor: " << yq(p.robot_vendor) << "\n";
        if (!p.robot_product.empty()) os << "  product: " << yq(p.robot_product) << "\n";
    }
    os << "capabilities:\n";
    if (capability_ids.empty()) {
        os << "  []\n";
    } else {
        for (const auto& id : capability_ids) {
            os << "  - id: " << yq(id) << "\n"
               << "    description: " << yq(id) << "\n"
               << "    implementations:\n"
               << "      - name: \"Default\"\n"
               << "        driver: \"python\"\n"
               << "        profiles:\n"
               << "          - name: \"Default\"\n"
               << "            quality: 1.0\n"
               << "            params: {}\n"
               << "            costs: { energy: 0.0, compute: 0.1, latency: 0.1 }\n";
        }
    }
    return os.str();
}

// _Backboard: Write Project Management+ parts into the catalogue of projects -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
namespace {

// Sweep a directory of R2R_*.py and add the capabilities id (R2R_X_Y.py → R2R.X.Y) to ids.
static void scan_dir_capabilities(const fs::path& dir, const std::string& lang,
                                  std::map<std::string, std::string>& found) {
    if (!fs::is_directory(dir)) return;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.is_symlink()) continue;
        const auto stem = entry.is_directory()?entry.path().filename().string():entry.path().stem().string();
        if (stem.rfind("R2R_", 0) != 0) continue;
        std::string id;
        if (lang == "python" && entry.is_regular_file() && entry.path().extension() == ".py")
            id = r2r::core::PrimitiveCatalog::module_to_id(stem);
        else if (entry.is_directory() && fs::is_regular_file(entry.path()/"r2r_package.yaml")) {
            auto manifest = YAML::LoadFile((entry.path()/"r2r_package.yaml").string());
            id = manifest["id"].as<std::string>();
            if(stem.find('@')!=std::string::npos) id += stem.substr(stem.find('@'));
        } else if (lang == "python" && entry.is_directory() && fs::is_regular_file(entry.path()/"__init__.py"))
            id = r2r::core::PrimitiveCatalog::module_to_id(stem);
        if (!id.empty() && !found.emplace(id,lang).second)
            throw std::runtime_error("duplicate primitive reference: "+id);
    }
}

static std::map<std::string, std::string> scan_capabilities(const fs::path& root, const ProjectManifest& p, const YAML::Node& node) {
    std::map<std::string, std::string> found;
    auto configured=[&](const char* key,const fs::path& fallback) {
        auto value=node["extensions"][key];
        return value?fs::weakly_canonical((root/p.config_rel).parent_path()/value.as<std::string>()):fallback;
    };
    scan_dir_capabilities(configured("python_primitive_dir",root/p.primitives_rel), "python", found);
    scan_dir_capabilities(configured("cpp_primitive_dir",root/"primitives/cpp"), "cpp", found);
    std::set<fs::path> directories;
    const auto environments=node["extensions"]["environments"];
    if(environments && environments.IsSequence())for(const auto& env:environments)if(env["primitive_dir"])
        directories.insert(fs::weakly_canonical((root/p.config_rel).parent_path()/env["primitive_dir"].as<std::string>()));
    for(const auto& env:p.environments) {
        bool configured=false;
        if(environments && environments.IsSequence())for(const auto& row:environments)if(row["name"].as<std::string>("")==env.name)configured=true;
        if(!configured)directories.insert(fs::weakly_canonical(root/"venvs"/env.name/"primitives"));
    }
    for(const auto& dir:directories)scan_dir_capabilities(dir,"python",found);
    std::map<std::string,std::string> capabilities;
    for(const auto& item:found)capabilities.emplace(r2r::core::primitive_base_id(item.first),item.second);
    return capabilities;
}

// Apply only fields changed in the editor; deployment-specific values remain authoritative.
static YAML::Node merge_changes(YAML::Node current, const YAML::Node& before, const YAML::Node& after) {
    if (YAML::Dump(before) == YAML::Dump(after)) return current;
    if(before.IsSequence() && after.IsSequence() && current.IsSequence()) {
        bool named=true;
        for(const auto& list:{before,after,current})for(const auto& row:list)
            if(!row.IsMap() || !row["name"])named=false;
        if(named) {
            YAML::Node merged(YAML::NodeType::Sequence);
            for(const auto& row:current) {
                const auto name=row["name"].as<std::string>();YAML::Node old,next;
                for(const auto& item:before)if(item["name"].as<std::string>()==name)old=YAML::Clone(item);
                for(const auto& item:after)if(item["name"].as<std::string>()==name)next=YAML::Clone(item);
                if(!old.IsDefined() || old.IsNull())merged.push_back(row);
                else if(next.IsDefined() && !next.IsNull())merged.push_back(merge_changes(YAML::Clone(row),old,next));
            }
            for(const auto& row:after) {
                bool exists=false;for(const auto& item:current)if(item["name"].as<std::string>()==row["name"].as<std::string>())exists=true;
                if(!exists)merged.push_back(row);
            }
            return merged;
        }
    }
    if (!before.IsMap() || !after.IsMap()) return YAML::Clone(after);
    if (!current.IsMap()) current = YAML::Node(YAML::NodeType::Map);
    for (const auto& item : after) {
        auto key = item.first.as<std::string>();
        current[key] = merge_changes(current[key], before[key], item.second);
    }
    for (const auto& item : before) {
        auto key = item.first.as<std::string>();
        if (!after[key]) current.remove(key);
    }
    return current;
}

static YAML::Node read_or(const fs::path& path, const YAML::Node& fallback) {
    return fs::exists(path) ? YAML::LoadFile(path.string()) : YAML::Clone(fallback);
}

bool write_project_files(const ProjectManifest& p, const fs::path& root,
                         const ProjectManifest* before = nullptr) {
    try {
        r2r::cli::FileLock lock(root);
        const auto generated_node = YAML::Load(generate_node_config_yaml(p));
        const auto generated_manifest = YAML::Load(generate_manifest_yaml(p, {}));
        auto node = read_or(root/p.config_rel, generated_node);
        const auto manifest_path=node["node"]["manifest_path"]
            ?fs::weakly_canonical((root/p.config_rel).parent_path()/node["node"]["manifest_path"].as<std::string>())
            :root/p.manifest_rel;
        auto manifest = read_or(manifest_path, generated_manifest);
        if (before) {
            node = merge_changes(node, YAML::Load(generate_node_config_yaml(*before)), generated_node);
            auto previous = YAML::Load(generate_manifest_yaml(*before, {}));
            auto next = YAML::Clone(generated_manifest);
            previous.remove("capabilities"); next.remove("capabilities");
            manifest = merge_changes(manifest, previous, next);
        }
        auto caps = manifest["capabilities"];
        if (!caps || caps.IsNull()) caps = manifest["capabilities"] = YAML::Node(YAML::NodeType::Sequence);
        if (!caps.IsSequence()) throw std::runtime_error("manifest capabilities must be a sequence");
        for (const auto& [id, lang] : scan_capabilities(root, p, node)) {
            bool exists = false;
            for (const auto& cap : caps) if (cap["id"].as<std::string>("") == id) { exists = true; break; }
            if (exists) continue;
            auto cap = YAML::Load(generate_manifest_yaml(p, {id}))["capabilities"][0];
            cap["implementations"][0]["driver"] = lang;
            caps.push_back(cap);
        }
        // Parse and validate all inputs before replacing any project file.
        const auto node_text = YAML::Dump(node) + "\n";
        const auto manifest_text = YAML::Dump(manifest) + "\n";
        if(fs::exists(root/"project.yaml"))YAML::LoadFile((root/"project.yaml").string());
        const std::vector<fs::path> paths={root/p.config_rel,manifest_path,root/"project.yaml"};
        std::vector<std::pair<bool,std::string>> originals;
        for(const auto& path:paths)originals.push_back({fs::exists(path),fs::exists(path)?r2r::cli::read_text(path):std::string()});
        size_t completed=0;
        try {
            r2r::cli::atomic_write(paths[0], node_text);++completed;
            r2r::cli::atomic_write(paths[1], manifest_text);++completed;
            if(!write_project_yaml(p,root.string()))throw std::runtime_error("cannot save project.yaml");
            return true;
        } catch(...) {
            for(size_t i=0;i<completed;++i) {
                if(originals[i].first)r2r::cli::atomic_write(paths[i],originals[i].second);
                else fs::remove(paths[i]);
            }
            throw;
        }
    } catch (const std::exception& e) {
        std::cerr << r2r::cli::tr("保存工程失败: ") << e.what() << "\n";
        return false;
    }
}

// Check the primitive, port and capability statements quoted in the task after saving; lint returns non-zero when it finds an error.
int lint_project(const ProjectManifest& p, const fs::path& proj_root) {
    fs::path cfg = fs::path(proj_root) / p.config_rel;
    std::cout << "\n" << CYN << r2r::cli::tr("▶ 检查工程配置（lint）…") << RST << "\n";
    return run_lint({"--config", cfg.string()});
}

// Construction skeleton catalogue.
void make_skeleton(const fs::path& proj_root) {
    std::error_code ec;
    fs::create_directories(proj_root / "config", ec);
    fs::create_directories(proj_root / "primitives" / "python", ec);
    fs::create_directories(proj_root / "primitives" / "cpp", ec);
    fs::create_directories(proj_root / "logs", ec);
}

// Writing engineering skeletons: tasks.yaml (no longer producing instantiating / tasks - user `r2r new` as required).
void write_example(const fs::path& proj_root, const ProjectManifest& p) {
    std::error_code ec;
    const fs::path tasks = proj_root / p.tasks_rel;
    if (!fs::exists(tasks, ec)) {
        std::ostringstream f;
        f << r2r::cli::tr("# 任务定义。用 `r2r new task` 生成，或手写。\n")
          << r2r::cli::tr("# 示例：\n")
          << "#   tasks:\n"
          << "#     - id: \"my_task\"\n"
          << "#       type: \"graph\"\n"
          << "#       steps:\n"
          << "#         - step_id: \"s1\"\n"
          << "#           action: \"R2R.Your.Primitive\"\n"
          << "tasks: []\n";
        r2r::cli::atomic_write(tasks,f.str(),false);
    }
}

void print_next_steps(const fs::path& proj_root, const ProjectManifest& p) {
    std::cout << "\n" << GRN << r2r::cli::tr("✓ 工程 '") << p.name << r2r::cli::tr("' 就绪") << RST << "：" << proj_root.string() << "\n"
              << r2r::cli::tr("\n下一步：\n")
              << r2r::cli::tr("  1. 建原语/任务：") << CYN << "r2r new primitive <ID>" << RST << " / "
              << CYN << "r2r new task <ID>" << RST << "\n"
              << r2r::cli::tr("  2. 起 daemon：  ") << CYN << r2r::cli::tr("<R2R安装目录>/run.sh ") << (proj_root / p.config_rel).string() << RST << "\n"
              << r2r::cli::tr("  3. 继续编辑：   ") << CYN << "r2r project edit " << proj_root.string() << RST << "\n";
}

}  // namespace

namespace {
fs::path relative_to_config(const fs::path& config, const std::string& value) {
    return fs::weakly_canonical(config.parent_path()/value);
}
bool inside(const fs::path& path, const fs::path& root) {
    auto rel = fs::weakly_canonical(path).lexically_relative(fs::weakly_canonical(root));
    return !rel.empty() && !rel.is_absolute() && *rel.begin() != "..";
}
}

std::string default_primitive_directory(const std::string& lang) {
    ProjectManifest p; std::string root;
    if (!load_project(fs::current_path().string(), p, root)) return "";
    const auto config = fs::path(root)/p.config_rel;
    auto doc = YAML::LoadFile(config.string());
    auto key = lang == "cpp" ? "cpp_primitive_dir" : "python_primitive_dir";
    if (doc["extensions"] && doc["extensions"][key])
        return relative_to_config(config, doc["extensions"][key].as<std::string>()).string();
    return (fs::path(root)/(lang == "cpp" ? "primitives/cpp" : p.primitives_rel)).string();
}

std::string default_task_directory() {
    ProjectManifest p; std::string root;
    return load_project(fs::current_path().string(), p, root)
        ? (fs::path(root)/p.tasks_rel).parent_path().string() : "";
}

bool register_generated_primitive(const std::string& path, const std::string& id, const std::string& lang) {
    ProjectManifest p; std::string root;
    const auto source = fs::absolute(path);
    if (!load_project(source.parent_path().string(), p, root) && !load_project(fs::current_path().string(),p,root)) return false;
    r2r::cli::FileLock lock(root);
    const auto config = fs::path(root)/p.config_rel;
    const auto node = YAML::LoadFile(config.string());
    auto key = lang == "cpp" ? "cpp_primitive_dir" : "python_primitive_dir";
    auto configured = node["extensions"][key];
    bool accepted = configured && inside(source, relative_to_config(config, configured.as<std::string>()));
    if(lang=="python") {
        const auto environments=node["extensions"]["environments"];
        if(environments && environments.IsSequence())for(const auto& env:environments)if(env["primitive_dir"])
            accepted=accepted||inside(source,relative_to_config(config,env["primitive_dir"].as<std::string>()));
        for(const auto& env:p.environments)accepted=accepted||inside(source,fs::path(root)/"venvs"/env.name/"primitives");
    }
    if (!accepted) return false;
    (void)scan_capabilities(root,p,node);
    const auto manifest_path = node["node"]["manifest_path"]
        ? relative_to_config(config,node["node"]["manifest_path"].as<std::string>()) : fs::path(root)/p.manifest_rel;
    auto manifest = YAML::LoadFile(manifest_path.string());
    if (!manifest["capabilities"] || manifest["capabilities"].IsNull())
        manifest["capabilities"] = YAML::Node(YAML::NodeType::Sequence);
    if (!manifest["capabilities"].IsSequence()) throw std::runtime_error("capabilities must be a sequence");
    for (const auto& row : manifest["capabilities"]) if (row["id"].as<std::string>("") == id) return true;
    auto row = YAML::Load(generate_manifest_yaml(p,{id}))["capabilities"][0];
    row["implementations"][0]["driver"] = lang;
    manifest["capabilities"].push_back(row);
    r2r::cli::atomic_write(manifest_path,YAML::Dump(manifest)+"\n");
    std::cout << r2r::cli::tr("已登记工程能力: ") << id << "\n";
    return true;
}

bool register_generated_task(const std::string& path, const std::string& id) {
    ProjectManifest p; std::string root;
    const auto target = fs::weakly_canonical(fs::absolute(path));
    if (!load_project(target.parent_path().string(), p, root) && !load_project(fs::current_path().string(),p,root)) return false;
    r2r::cli::FileLock lock(root);
    const auto config = fs::path(root)/p.config_rel;
    auto node = YAML::LoadFile(config.string());
    std::vector<std::string> sources;
    if (node["tasks"]["config_paths"]) for (const auto& item : node["tasks"]["config_paths"])
        sources.push_back(item.as<std::string>());
    else sources.push_back(node["tasks"]["config_path"].as<std::string>("tasks.yaml"));
    bool exists = false;
    for (const auto& value : sources) {
        auto source = relative_to_config(config,value);
        if (source == target) { exists = true; continue; }
        if (!fs::exists(source)) throw std::runtime_error("task source missing: " + source.string());
        const auto document = YAML::LoadFile(source.string());
        if (document["tasks"]) for (const auto& task : document["tasks"])
            if (task["id"].as<std::string>("") == id) throw std::runtime_error("task ID already exists in " + source.string() + ": " + id);
    }
    if (exists) return true;
    sources.push_back(target.lexically_relative(config.parent_path()).string());
    node["tasks"].remove("config_path");
    node["tasks"]["config_paths"] = sources;
    r2r::cli::atomic_write(config,YAML::Dump(node)+"\n");
    std::cout << r2r::cli::tr("已接入工程任务: ") << id << "\n";
    return true;
}

// Son's orders -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
namespace {

int cmd_create(const std::vector<std::string>& args) {
    std::string dir, name;
    bool force = false;
    std::vector<std::string> groups;  // --group to repeat , or a single comma separability
    std::string robot_name, robot_vendor, robot_product;  // --robot-name/--vendor/--product
    // Network (non-interactive settings; wizard can be modified)
    std::string interface_ip, zenoh_mode;
    std::vector<std::string> zenoh_connect, zenoh_listen;
    // Cluster security flag (non-interactive settings; wizard). Default is consistent with ProjectManifest.
    std::string sec_role = "node";
    std::string sec_cluster_secret;  // --cluster-secret visible value; empty = placeholder (unless --gen-secret)
    bool sec_gen_secret = false;     // --gen-secret: Generate random when no visible value
    bool sec_encrypt = false, sec_require_auth = false, sec_rotation_enabled = false;
    int sec_rotation_interval = 3600;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--name") { if (i + 1 < args.size()) name = args[++i]; }
        else if (a == "--force") force = true;
        else if (a == "--group") {
            if (i + 1 < args.size()) {
                std::string g = args[++i];
                // Supports comma partitioning to multiple groups once.
                size_t start = 0;
                while (start <= g.size()) {
                    size_t comma = g.find(',', start);
                    std::string seg = g.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                    if (!seg.empty()) groups.push_back(seg);
                    if (comma == std::string::npos) break;
                    start = comma + 1;
                }
            }
        }
        else if (a == "--interface-ip") { if (i + 1 < args.size()) interface_ip = args[++i]; }
        else if (a == "--mode") { if (i + 1 < args.size()) zenoh_mode = args[++i]; }
        else if (a == "--connect") { if (i + 1 < args.size()) for (auto& e : split_csv(args[++i])) zenoh_connect.push_back(e); }
        else if (a == "--listen") { if (i + 1 < args.size()) for (auto& e : split_csv(args[++i])) zenoh_listen.push_back(e); }
        else if (a == "--robot-name") { if (i + 1 < args.size()) robot_name = args[++i]; }
        else if (a == "--vendor") { if (i + 1 < args.size()) robot_vendor = args[++i]; }
        else if (a == "--product") { if (i + 1 < args.size()) robot_product = args[++i]; }
        else if (a == "--role") { if (i + 1 < args.size()) sec_role = args[++i]; }
        else if (a == "--encrypt") sec_encrypt = true;
        else if (a == "--require-auth") sec_require_auth = true;
        else if (a == "--key-rotation") sec_rotation_enabled = true;
        else if (a == "--rotation-interval") { if (i + 1 < args.size()) sec_rotation_interval = std::atoi(args[++i].c_str()); }
        else if (a == "--cluster-secret") { if (i + 1 < args.size()) sec_cluster_secret = args[++i]; }
        else if (a == "--gen-secret") sec_gen_secret = true;
        else if (a == "-h" || a == "--help") {
            std::cout << r2r::cli::tr("用法: r2r project create <目录> [--name 名] [--group 组名(可重复/逗号分隔)]\n"
                         "                          [--robot-name 机器人名] [--vendor 厂商] [--product 产品]\n"
                         "                          [--interface-ip IP|网段|auto] [--mode peer|client]\n"
                         "                          [--connect 端点(可重复/逗号分隔)] [--listen 端点(可重复/逗号分隔)]\n"
                         "                          [--role ca|node] [--encrypt] [--require-auth]\n"
                         "                          [--key-rotation] [--rotation-interval 秒]\n"
                         "                          [--cluster-secret 值 | --gen-secret] [--force]\n");
            return 0;
        }
        else if (!a.empty() && a[0] == '-') { std::cerr << r2r::cli::tr("未知选项: ") << a << "\n"; return 2; }
        else if (dir.empty()) dir = a;
        else { std::cerr << r2r::cli::tr("多余参数: ") << a << "\n"; return 2; }
    }
    if (dir.empty()) { std::cerr << r2r::cli::tr("用法: r2r project create <目录> [--name 名]\n"); return 2; }

    std::error_code ec;
    fs::path root = fs::absolute(dir, ec);
    if (fs::exists(root / "project.yaml", ec) && !force) {
        std::cerr << r2r::cli::tr("目录已是工程（含 project.yaml）：") << root.string() << r2r::cli::tr("（--force 覆盖）\n");
        return 1;
    }
    ProjectManifest baseline;std::string baseline_root;
    const bool existing_project=fs::exists(root/"project.yaml");
    if(existing_project && !load_project(root.string(),baseline,baseline_root))throw std::runtime_error("cannot load existing project");
    if (name.empty()) name = root.filename().string();

    ProjectManifest p;
    p.name = name;
    if(existing_project) {
        p.config_rel=baseline.config_rel;p.manifest_rel=baseline.manifest_rel;
        p.tasks_rel=baseline.tasks_rel;p.primitives_rel=baseline.primitives_rel;
        p.environments=baseline.environments;
    }
    p.created_at = now_iso();
    p.r2r_version = std::getenv("R2R_VERSION") ? std::getenv("R2R_VERSION") : "";
    p.node_uuid = name + "_node";
    p.groups = groups;  // Groups provided by --group (empty); wizard can be modified
    p.robot_name = robot_name;
    if (!interface_ip.empty()) p.interface_ip = interface_ip;
    if (!zenoh_mode.empty()) p.zenoh_mode = zenoh_mode;
    p.zenoh_connect = zenoh_connect;
    p.zenoh_listen = zenoh_listen;
    p.robot_vendor = robot_vendor;
    p.robot_product = robot_product;
    p.sec_role = sec_role;
    p.sec_encrypt = sec_encrypt;
    p.sec_require_auth = sec_require_auth;
    p.sec_rotation_enabled = sec_rotation_enabled;
    p.sec_rotation_interval_s = sec_rotation_interval < 60 ? (sec_rotation_interval <= 0 ? 3600 : 60) : sec_rotation_interval;
    // Cluster key: Visible --cluster-secret priority; otherwise --gen-secret is random; none is left empty (placeholder).
    if (!sec_cluster_secret.empty()) {
        p.sec_cluster_secret = sec_cluster_secret;
    } else if (sec_gen_secret) {
        try { p.sec_cluster_secret = project_gen_secret(); }
        catch (const std::exception& e) { std::cerr << r2r::cli::tr("生成密钥失败: ") << e.what() << "\n"; return 1; }
    }

    // Interactive terminal entry wizard; non-interactive commands use parameters and default values.
    bool tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    if (tty) {
        if (!run_project_wizard(p, root.string())) {
            std::cout << r2r::cli::tr("已取消。\n");
            return 0;
        }
    }

    if (auto nerr = validate_network(p); !nerr.empty()) {
        std::cerr << r2r::cli::tr("网络配置有误：\n");
        for (const auto& e : nerr) std::cerr << "  - " << e << "\n";
        return 2;
    }
    make_skeleton(root);
    write_example(root,p);
    if (!write_project_files(p, root, existing_project?&baseline:nullptr)) { std::cerr << r2r::cli::tr("写工程文件失败\n"); return 1; }
    print_next_steps(root, p);
    lint_project(p, root);          // Self-check after saving (not change create exit code due to lint failure)
    return 0;
}

int cmd_edit(const std::vector<std::string>& args) {
    std::string dir = ".";
    for (const auto& a : args) {
        if (a == "-h" || a == "--help") { std::cout << r2r::cli::tr("用法: r2r project edit [目录]\n"); return 0; }
        else if (!a.empty() && a[0] == '-') { std::cerr << r2r::cli::tr("未知选项: ") << a << "\n"; return 2; }
        else dir = a;
    }
    ProjectManifest p;
    std::string root;
    if (!load_project(dir, p, root)) {
        std::cerr << r2r::cli::tr("未找到工程（缺 project.yaml）：从 ") << dir << r2r::cli::tr(" 起上溯未果。\n");
        return 1;
    }
    bool tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    if (!tty) { std::cerr << r2r::cli::tr("编辑需要终端（menuconfig 向导）。\n"); return 2; }
    const auto before = p;
    if (!run_project_wizard(p, root)) { std::cout << r2r::cli::tr("未改动。\n"); return 0; }
    if (auto nerr = validate_network(p); !nerr.empty()) {
        std::cerr << r2r::cli::tr("网络配置有误：\n");
        for (const auto& e : nerr) std::cerr << "  - " << e << "\n";
        return 2;
    }
    if (!write_project_files(p, root, &before)) { std::cerr << r2r::cli::tr("写工程文件失败\n"); return 1; }
    std::cout << GRN << r2r::cli::tr("✓ 工程已更新") << RST << "：" << root << "\n";
    // Saved and self-censored: After the primitive has been changed (deleted from / to port, changed name), old references from the task will be captured here.
    int lrc = lint_project(p, root);
    if (lrc != 0)
        std::cout << YEL << r2r::cli::tr("⚠ 工程已保存，但上面的 lint 发现问题（多半是任务引用了")
                  << r2r::cli::tr("已删除/改名的原语或端口）——请据提示修任务或原语后重跑 lint。") << RST << "\n";
    return lrc == 0 ? 0 : 1;
}

int cmd_run(const std::vector<std::string>& args) {
    std::string dir = args.empty() ? "." : args[0];
    ProjectManifest p;
    std::string root;
    if (!load_project(dir, p, root)) { std::cerr << r2r::cli::tr("未找到工程：") << dir << "\n"; return 1; }
    fs::path cfg = fs::path(root) / p.config_rel;
    std::cout << r2r::cli::tr("提示：起 daemon 请在包根跑：") << CYN << r2r::cli::tr("<R2R安装目录>/run.sh ") << cfg.string() << RST << "\n";
    return 0;
}

// Recursive directory (jumping the __pycache__ / venv large directory is controlled by the caller).
void copy_tree(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    if (!fs::exists(src, ec)) return;
    fs::create_directories(dst, ec);
    for (const auto& de : fs::recursive_directory_iterator(src, ec)) {
        const auto name=de.path().filename().string();
        if(name.size()>=12 && name.compare(name.size()-12,12,".tokens.json")==0)continue;
        const auto rel = fs::relative(de.path(), src, ec);
        const auto target = dst / rel;
        if (de.is_directory()) {
            if (de.path().filename() == "__pycache__") continue;
            fs::create_directories(target, ec);
        } else if (de.is_regular_file()) {
            if (de.path().filename().extension() == ".pyc") continue;
            fs::create_directories(target.parent_path(), ec);
            fs::copy_file(de.path(), target, fs::copy_options::overwrite_existing, ec);
        }
    }
}

int cmd_project_export(const std::vector<std::string>& args) {
    std::string dir = ".", output;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if ((a == "-o" || a == "--output") && i + 1 < args.size()) output = args[++i];
        else if (a == "-h" || a == "--help") {
            std::cout << r2r::cli::tr("用法: r2r project export [目录] [-o 包.tar.gz]\n"); return 0;
        }
        else if (!a.empty() && a[0] == '-') { std::cerr << r2r::cli::tr("未知选项: ") << a << "\n"; return 2; }
        else dir = a;
    }
    ProjectManifest p;
    std::string root;
    if (!load_project(dir, p, root)) { std::cerr << r2r::cli::tr("未找到工程：") << dir << "\n"; return 1; }
    fs::path proj = root;

    if (output.empty()) {
        std::time_t t = std::time(nullptr);
        char ts[32]; std::strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", std::localtime(&t));
        output = p.name + "_" + ts + ".tar.gz";
    }

    // tmp/<name>/
    char tmpl[] = "/tmp/r2r_proj_export_XXXXXX";
    char* tmp_c = mkdtemp(tmpl);
    if (!tmp_c) { std::cerr << r2r::cli::tr("建临时目录失败\n"); return 1; }
    fs::path tmp = tmp_c;
    fs::path pkg = tmp / p.name;
    std::error_code ec;
    fs::create_directories(pkg, ec);

    // 1. directly carries config / primitives (tasks/manifest in config or project, together with copy_tree).
    copy_tree(proj / "config", pkg / "config");
    copy_tree(proj / "primitives", pkg / "primitives");
    copy_tree(proj / "resources", pkg / "resources");
    // project.yaml
    fs::copy_file(proj / "project.yaml", pkg / "project.yaml",
                  fs::copy_options::overwrite_existing, ec);

    // 2. Every named environment: Re-use the env list of +wheels (venv are not reproduced).
    json envs_meta = json::array();
    for (const auto& e : p.environments) {
        fs::path env_root = proj / "venvs" / e.name;
        std::error_code lec;
        bool is_link = fs::exists(env_root / ".r2r_link", lec);
        // General Environment Check pyvenv.cfg; Linked Environment (--link) does not have it, only .r2r_link stakes -
        // export_env_into will follow it to the real venv package, so it can be exported.
        if (!r2r::envpkg::venv_ready(env_root) && !is_link) {
            std::cerr << YEL << r2r::cli::tr("警告: 环境 '") << e.name << r2r::cli::tr("' 未就绪，跳过。") << RST << "\n";
            continue;
        }
        fs::path dest = pkg / "environments" / e.name;
        std::string pyver;
        if (r2r::envpkg::export_env_into(dest, env_root, pyver)) {
            json em; em["name"] = e.name; em["python"] = e.python; em["python_version"] = pyver;
            envs_meta.push_back(em);
            std::cout << r2r::cli::tr("  ✓ 环境 ") << e.name << r2r::cli::tr(" 导出（") << pyver << "）\n";
        }
    }

    // 3. Engineering Level metadata.json.
    {
        json meta;
        meta["kind"] = "r2r-project";
        meta["name"] = p.name;
        meta["exported_at"] = now_iso();
        meta["platform"] = [] {
            std::array<char, 64> b{}; FILE* f = popen("uname -m", "r");
            std::string s; if (f) { if (fgets(b.data(), b.size(), f)) s = b.data(); pclose(f); }
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back(); return s;
        }();
        meta["environments"] = envs_meta;
        std::ofstream mf(pkg / "metadata.json"); mf << meta.dump(2) << "\n";
    }

    // 4. SHA256SUMS (relative pkg).
    {
        std::ofstream sums(pkg / "SHA256SUMS");
        for (const auto& de : fs::recursive_directory_iterator(pkg, ec)) {
            if (!de.is_regular_file() || de.path().filename() == "SHA256SUMS") continue;
            std::string rel = fs::relative(de.path(), pkg, ec).string();
            std::string h = r2r::envpkg::sha256_file(de.path());
            if (!h.empty()) sums << h << "  " << rel << "\n";
        }
    }

    // 5. Hit tar.gz.
    fs::path out_abs = fs::absolute(output, ec);
    int rc = run_cmd("tar -czf \"" + out_abs.string() + "\" -C \"" + tmp.string() + "\" \"" + p.name + "\"");
    fs::remove_all(tmp, ec);
    if (rc != 0) { std::cerr << r2r::cli::tr("tar 打包失败\n"); return 1; }

    std::cout << "\n" << GRN << r2r::cli::tr("✓ 已导出工程: ") << out_abs.string() << RST << "\n"
              << r2r::cli::tr("  环境 ") << envs_meta.size() << r2r::cli::tr(" 个\n")
              << r2r::cli::tr("  导入: r2r project import ") << out_abs.filename().string() << r2r::cli::tr(" --dir <目标目录>\n");
    return 0;
}

int cmd_project_import(const std::vector<std::string>& args) {
    std::string pkg_path, target_dir;
    bool force = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--dir" && i + 1 < args.size()) target_dir = args[++i];
        else if (a == "--force") force = true;
        else if (a == "-h" || a == "--help") {
            std::cout << r2r::cli::tr("用法: r2r project import <包.tar.gz> [--dir 目标目录] [--force]\n"); return 0;
        }
        else if (!a.empty() && a[0] == '-') { std::cerr << r2r::cli::tr("未知选项: ") << a << "\n"; return 2; }
        else if (pkg_path.empty()) pkg_path = a;
        else { std::cerr << r2r::cli::tr("多余参数: ") << a << "\n"; return 2; }
    }
    if (pkg_path.empty()) { std::cerr << r2r::cli::tr("用法: r2r project import <包.tar.gz> [--dir 目标目录]\n"); return 2; }

    std::error_code ec;
    if (!fs::exists(pkg_path, ec)) { std::cerr << r2r::cli::tr("包不存在: ") << pkg_path << "\n"; return 1; }
    fs::path pkg_abs = fs::absolute(pkg_path, ec);

    // 1. unpacks to a temporary directory.
    char tmpl[] = "/tmp/r2r_proj_import_XXXXXX";
    char* tmp_c = mkdtemp(tmpl);
    if (!tmp_c) { std::cerr << r2r::cli::tr("建临时目录失败\n"); return 1; }
    fs::path tmp = tmp_c;
    if (run_cmd("tar -xzf \"" + pkg_abs.string() + "\" -C \"" + tmp.string() + "\"") != 0) {
        std::cerr << r2r::cli::tr("解包失败\n"); fs::remove_all(tmp, ec); return 1;
    }
    fs::path pkg_root;
    for (const auto& de : fs::directory_iterator(tmp, ec))
        if (de.is_directory()) { pkg_root = de.path(); break; }
    if (pkg_root.empty()) { std::cerr << r2r::cli::tr("包结构异常\n"); fs::remove_all(tmp, ec); return 1; }

    // Complete verification.
    std::string verr = r2r::envpkg::verify_sha256sums(pkg_root);
    if (!verr.empty()) {
        std::cerr << RED << r2r::cli::tr("完整性校验失败: ") << verr << RST << r2r::cli::tr("\n拒绝导入。\n");
        fs::remove_all(tmp, ec); return 1;
    }
    std::cout << r2r::cli::tr("✓ SHA256 完整性校验通过\n");

    // 3. Read metadata.
    json meta;
    { std::ifstream mf(pkg_root / "metadata.json");
      if (!mf) { std::cerr << r2r::cli::tr("缺 metadata.json\n"); fs::remove_all(tmp, ec); return 1; }
      try { mf >> meta; } catch (...) { std::cerr << r2r::cli::tr("metadata.json 解析失败\n"); fs::remove_all(tmp, ec); return 1; } }
    std::string pname = meta.value("name", pkg_root.filename().string());

    // Platform tip.
    std::string here_plat; { std::array<char,64> b{}; FILE* f = popen("uname -m","r");
        if (f) { if (fgets(b.data(), b.size(), f)) here_plat = b.data(); pclose(f); }
        while (!here_plat.empty() && (here_plat.back()=='\n'||here_plat.back()=='\r')) here_plat.pop_back(); }
    std::string pkg_plat = meta.value("platform", "");
    if (!pkg_plat.empty() && !here_plat.empty() && pkg_plat != here_plat)
        std::cerr << YEL << r2r::cli::tr("警告: 包为 ") << pkg_plat << r2r::cli::tr(" 构建，本机 ") << here_plat
                  << r2r::cli::tr("，wheels 可能不兼容。") << RST << "\n";

    // 4. Directory of objectives.
    fs::path dest = target_dir.empty() ? fs::absolute(pname, ec) : fs::absolute(target_dir, ec);
    if (fs::exists(dest / "project.yaml", ec) && !force) {
        std::cerr << r2r::cli::tr("目标已是工程: ") << dest.string() << r2r::cli::tr("（--force 覆盖）\n");
        fs::remove_all(tmp, ec); return 1;
    }
    fs::create_directories(dest, ec);

    // 5. falls config / primitives / project.yaml.
    copy_tree(pkg_root / "config", dest / "config");
    copy_tree(pkg_root / "primitives", dest / "primitives");
    copy_tree(pkg_root / "resources", dest / "resources");
    if (fs::exists(pkg_root / "project.yaml", ec))
        fs::copy_file(pkg_root / "project.yaml", dest / "project.yaml",
                      fs::copy_options::overwrite_existing, ec);

    // 6. Every named environment: Rebuild venv + offline wheels + copy.
    int env_ok = 0;
    if (meta.contains("environments"))
        for (const auto& em : meta["environments"]) {
            std::string ename = em.value("name", "");
            if (ename.empty()) continue;
            fs::path src = pkg_root / "environments" / ename;
            fs::path env_root = dest / "venvs" / ename;
            if (fs::exists(env_root, ec)) { if (force) fs::remove_all(env_root, ec); }
            std::string site;
            std::cout << r2r::cli::tr("重建环境 '") << ename << "'（" << em.value("python_version", "") << "）…\n";
            if (r2r::envpkg::import_env_from(src, env_root, em.value("python", ""),
                                             "", site)) {
                ++env_ok;
                std::cout << "  ✓ " << ename << " → " << env_root.string() << "\n";
            }
        }

    fs::remove_all(tmp, ec);
    std::cout << "\n" << GRN << r2r::cli::tr("✓ 工程 '") << pname << r2r::cli::tr("' 已导入") << RST << "：" << dest.string() << "\n"
              << r2r::cli::tr("  命名环境重建 ") << env_ok << r2r::cli::tr(" 个\n")
              << "\n" << YEL << r2r::cli::tr("下一步：") << RST << "\n"
              << r2r::cli::tr("  1. 命名环境的 worker（如 r2r_worker_py311）需本机已构建/打包，包不含它。\n")
              << r2r::cli::tr("  2. 起 daemon：") << CYN << r2r::cli::tr("<R2R安装目录>/run.sh ") << (dest / "config" / "node.yaml").string() << RST << "\n";
    return 0;
}

// - project env: Build a / / column-name environment (real venv, complete project) - −
//
// Re-use the `env ' sub-order family (run_env), by-venvs-dir directed venv to <proj>/venvs/.
// create after a successful: a copy of libpython3.X to <proj>/lib/ for distribution of the package relative to the self-contained interpreter
// RPATH ($ORIGIN/../../../lib) is capable of decomposition within the project (development of a tree / system interpreter is harmless);
// EnvRef(name+python) registers project.yaml and rewrites config -- otherwise the export will miss it.

// Positioning packages (/proc/self/exe upper two levels). Development trees are built/ distributed with roots.
static std::string project_pkg_root() {
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return "";
    buf[n] = '\0';
    std::error_code ec;
    return fs::weakly_canonical(fs::path(buf).parent_path().parent_path(), ec).string();
}

// lib/libpython<minor>.so* in the bag. <proj>/lib/.
// libpython, venv and the system interpreter are absolutely RPATH, which is not required.
static void copy_libpython_into_project(const fs::path& proj_root, const std::string& minor) {
    std::string root = project_pkg_root();
    if (root.empty()) return;
    fs::path src_lib = fs::path(root) / "lib";
    std::error_code ec;
    if (!fs::exists(src_lib, ec)) return;
    fs::create_directories(proj_root / "lib", ec);
    std::string want = "libpython" + minor;   // libpython3.11.so.1.0 or something, match to minor
    for (const auto& de : fs::directory_iterator(src_lib, ec)) {
        std::string fn = de.path().filename().string();
        if (fn.rfind(want, 0) == 0) {
            fs::copy_file(de.path(), proj_root / "lib" / fn,
                          fs::copy_options::overwrite_existing, ec);
            if (!ec) std::cout << r2r::cli::tr("  ✓ 拷入 ") << fn << " → " << (proj_root / "lib").string()
                               << r2r::cli::tr("（供工程内 venv 解释器相对 RPATH 找到）\n");
        }
    }
}

int cmd_env(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cout << r2r::cli::tr("用法: r2r project env <create|install|list> [环境名] [选项]\n"
                     "  在当前工程内建/装/列命名环境（venv 落在 <工程>/venvs/，建完自动登记）。\n"
                     "  create 选项同 `r2r env create`（如 --python 3.11 / --link <路径>）。\n");
        return args.empty() ? 2 : 0;
    }
    // Positioning project (retroactive from --project or CWD).
    std::string proj_arg;
    std::vector<std::string> rest;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--project" && i + 1 < args.size()) proj_arg = args[++i];
        else rest.push_back(args[i]);
    }
    ProjectManifest p;
    std::string proj_root;
    if (!load_project(proj_arg.empty() ? "." : proj_arg, p, proj_root)) {
        std::cerr << r2r::cli::tr("未找到工程（缺 project.yaml）：") << (proj_arg.empty() ? "." : proj_arg)
                  << r2r::cli::tr("\n先 `r2r project create <目录>`，或用 --project <目录> 指定。\n");
        return 1;
    }
    if(rest.empty())throw std::invalid_argument("missing project env subcommand");
    const auto before=p;
    const std::string sub = rest[0];  // create / install / list / ...
    // Environmental name (first position parameter for file/install).
    std::string env_name;
    for (size_t i = 1; i < rest.size(); ++i)
        if (!rest[i].empty() && rest[i][0] != '-') { env_name = rest[i]; break; }
    // Parsing --python (used when registering project.yaml; not built back to venv).
    std::string py_ver;
    for (size_t i = 1; i + 1 < rest.size(); ++i)
        if (rest[i] == "--python") py_ver = rest[i + 1];

    // Composed parameters forwarded to run_env: --venvs-dir <proj>/venvs orientation + as it is.
    fs::path venvs_dir = fs::path(proj_root) / "venvs";
    std::vector<std::string> env_args = {"--venvs-dir", venvs_dir.string()};
    for (const auto& a : rest) env_args.push_back(a);

    int rc = run_env(env_args);
    if (rc != 0) return rc;

    // Only create was successful in registering + for libpython.
    if (sub == "create" && !env_name.empty()) {
        std::error_code ec;
        // Minor version: priority --python; read .r2r_link python_minor;
        // venv asks about bin/python. link has no environment for bin/python, so you have to check .r2r_link first.
        // Otherwise, python is empty, config's venv_site will spell out a bad path.
        std::string minor = py_ver;
        if (minor.empty()) {
            fs::path linkf = venvs_dir / env_name / ".r2r_link";
            if (fs::exists(linkf, ec)) {
                std::ifstream lf(linkf); std::string line;
                while (std::getline(lf, line))
                    if (line.rfind("python_minor=", 0) == 0) { minor = line.substr(13); break; }
            }
        }
        if (minor.empty()) {
            fs::path vpy = venvs_dir / env_name / "bin" / "python";
            if (fs::exists(vpy, ec)) {
                r2r::cli::TempDirectory capture;
                if(r2r::cli::run_process({vpy.string(),"-c","import sys;print(f'{sys.version_info.major}.{sys.version_info.minor}')"},capture.path/"out",capture.path/"err")==0) {
                    minor=r2r::cli::read_text(capture.path/"out");
                    while(!minor.empty() && (minor.back()=='\n'||minor.back()=='\r'))minor.pop_back();
                }
            }
        }
        if (!minor.empty()) copy_libpython_into_project(proj_root, minor);

        // Register in project. yaml (reduce) + rewrite config (environments blocks appear).
        bool exists = false;
        for (auto& e : p.environments) if (e.name == env_name) { e.python = minor; exists = true; }
        if (!exists) p.environments.push_back(EnvRef{env_name, minor});
        if(!write_project_files(p, proj_root, &before))return 1;
        std::cout << "\n" << GRN << r2r::cli::tr("✓ 环境 '") << env_name << r2r::cli::tr("' 已登记进工程") << RST
                  << "（project.yaml + config.environments）\n"
                  << r2r::cli::tr("  装依赖：") << CYN << "r2r project env install " << env_name << r2r::cli::tr(" <包>") << RST << "\n"
                  << r2r::cli::tr("  放原语：") << (venvs_dir / env_name / "primitives").string() << "/\n";
    }
    return 0;
}

}  // namespace
}  // namespace r2r::project

// ─ Top entrance (extern "C++" for cli_main call) _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _
int run_project(const std::vector<std::string>& args) {
    try {
    using namespace r2r::project;
    spdlog::set_level(spdlog::level::warn);
    if (args.empty() || args[0] == "-h" || args[0] == "--help") {
        std::cout <<
            r2r::cli::tr("用法: r2r project <子命令> [参数]\n\n"
            "  create <目录>   新建工程（menuconfig 向导 + 空工程）\n"
            "  edit [目录]     编辑已有工程（同一向导，预填当前配置）\n"
            "  env <...>       在工程内建/装/列命名环境（create/install/list）\n"
            "  export <目录>   打包整个工程（含命名环境的依赖，供迁移）\n"
            "  import <包>     从工程包重建（校验完整性 + 重建 venv）\n"
            "  run [目录]      提示如何起该工程的 daemon\n");
        return args.empty() ? 2 : 0;
    }
    const std::string& sub = args[0];
    std::vector<std::string> rest(args.begin() + 1, args.end());
    if (sub == "create") return cmd_create(rest);
    if (sub == "edit")   return cmd_edit(rest);
    if (sub == "env")    return cmd_env(rest);
    if (sub == "export") return cmd_project_export(rest);
    if (sub == "import") return cmd_project_import(rest);
    if (sub == "run")    return cmd_run(rest);
    std::cerr << r2r::cli::tr("未知子命令: ") << sub << r2r::cli::tr("（支持 create/edit/env/export/import/run）\n");
    return 2;
    } catch(const std::exception& e) { std::cerr<<r2r::cli::tr("工程操作失败: ")<<e.what()<<"\n";return 1; }
}
