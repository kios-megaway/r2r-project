#include "r2r/core/msg_types.hpp"

#include <openssl/evp.h>
#include <nlohmann/json.hpp>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>

#ifndef R2R_MSGS_DIR_DEFAULT
#define R2R_MSGS_DIR_DEFAULT ""
#endif

namespace fs = std::filesystem;

namespace r2r::core {

// -----------------------------------------------------------------------------
// Check strength.
// -----------------------------------------------------------------------------
namespace {
std::atomic<int> g_mode{-1};  // -1 = has not been read from environmental variables

const char* kPrimitives[] = {"bool",  "byte",   "char",   "int8",    "uint8",   "int16",
                             "uint16", "int32", "uint32", "int64",   "uint64",  "float32",
                             "float64", "string", "wstring"};

bool is_primitive_name(const std::string& s) {
    for (const char* p : kPrimitives)
        if (s == p) return true;
    return false;
}

// Old port type name full name (same as python_runtime/r2r/msg/registry.py LEGACY_ALIASES)
const std::map<std::string, std::string>& legacy_aliases() {
    static const std::map<std::string, std::string> m = {
        {"bytes", "r2r_msgs/msg/Bytes"},        {"string", "std_msgs/msg/String"},
        {"text", "std_msgs/msg/String"},        {"JSON", "r2r_msgs/msg/Json"},
        {"json", "r2r_msgs/msg/Json"},          {"object", "r2r_msgs/msg/Json"},
        {"Custom", "r2r_msgs/msg/Json"},        {"any", "r2r_msgs/msg/Json"},
        {"Image", "sensor_msgs/msg/Image"},     {"PointCloud", "sensor_msgs/msg/PointCloud2"},
        {"CameraInfo", "sensor_msgs/msg/CameraInfo"}, {"JointState", "sensor_msgs/msg/JointState"},
        {"Pose", "geometry_msgs/msg/Pose"},     {"Detections2D", "r2r_msgs/msg/Detections2D"},
    };
    return m;
}

const std::regex& pkg_re() { static const std::regex r("^[a-z][a-z0-9_]*$"); return r; }
const std::regex& msg_re() { static const std::regex r("^[A-Z][A-Za-z0-9]*$"); return r; }
const std::regex& field_re() { static const std::regex r("^[a-z][a-z0-9_]*$"); return r; }
const std::regex& const_re() { static const std::regex r("^[A-Z]([A-Z0-9_]*[A-Z0-9])?$"); return r; }

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

int parse_uint(const std::string& s, const std::string& ctx) {
    if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("无效的长度 '" + s + "'（" + ctx + "）");
    return std::stoi(s);
}

std::string read_file(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) throw std::runtime_error("无法读取 " + p.string());
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

std::string sha256_hex(const std::string& data) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(ctx, data.data(), data.size()) != 1 ||
        EVP_DigestFinal_ex(ctx, md, &len) != 1) {
        if (ctx) EVP_MD_CTX_free(ctx);
        throw std::runtime_error("sha256 计算失败");
    }
    EVP_MD_CTX_free(ctx);
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (unsigned int i = 0; i < len; ++i) {
        out.push_back(hex[md[i] >> 4]);
        out.push_back(hex[md[i] & 0xF]);
    }
    return out;
}

// RIHS01 type_id（type_description_interfaces/FieldType.msg）
int type_id(const MsgFieldType& t) {
    static const std::map<std::string, int> base_ids = {
        {"int8", 2},    {"uint8", 3},   {"int16", 4},    {"uint16", 5},  {"int32", 6},
        {"uint32", 7},  {"int64", 8},   {"uint64", 9},   {"float32", 10}, {"float64", 11},
        {"char", 3},    {"byte", 16},   {"bool", 15},    {"string", 17}, {"wstring", 18}};
    int base;
    if (!t.is_primitive()) base = 1;
    else if (t.string_bound >= 0) base = (t.base == "wstring") ? 22 : 21;
    else base = base_ids.at(t.base);
    switch (t.array) {
        case MsgFieldType::Array::None: return base;
        case MsgFieldType::Array::Fixed: return base + 48;
        case MsgFieldType::Array::Bounded: return base + 96;
        case MsgFieldType::Array::Unbounded: return base + 144;
    }
    return base;
}

// Same as the Python json.dumps(ensure_ascii=True, separators=(', ', ': ')) output.
// The names are both ASCII (the correct name of the / message / field is guaranteed) and do not need to be transposed.
std::string individual_description_json(const MsgDef& d) {
    std::ostringstream os;
    os << "{\"type_name\": \"" << d.full_name() << "\", \"fields\": [";
    auto emit = [&os](const std::string& name, int id, int cap, int scap, const std::string& nested,
                      bool first) {
        if (!first) os << ", ";
        os << "{\"name\": \"" << name << "\", \"type\": {\"type_id\": " << id
           << ", \"capacity\": " << cap << ", \"string_capacity\": " << scap
           << ", \"nested_type_name\": \"" << nested << "\"}}";
    };
    if (d.fields.empty()) {
        emit("structure_needs_at_least_one_member", 3, 0, 0, "", true);
    }
    bool first = true;
    for (const auto& f : d.fields) {
        const auto& t = f.type;
        int cap = (t.array == MsgFieldType::Array::Fixed || t.array == MsgFieldType::Array::Bounded)
                      ? t.size : 0;
        emit(f.name, type_id(t), cap, t.string_bound >= 0 ? t.string_bound : 0,
             t.is_primitive() ? "" : t.base, first);
        first = false;
    }
    os << "]}";
    return os.str();
}

std::string structure_key(const MsgDef& d) {
    std::string k;
    for (const auto& f : d.fields) k += f.name + ":" + f.type.to_string() + ";";
    k += "|";
    for (const auto& c : d.constants) k += c + ";";
    return k;
}

fs::path exe_dir() {
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return {};
    buf[n] = '\0';
    return fs::path(buf).parent_path();
}

std::string default_msgs_dir() {
    if (const char* e = std::getenv("R2R_MSGS_DIR"); e && *e) return e;
    // Release package: <pkg>/bin/<exe> <pkg>/msgs; develop tree: r2r/build/bin/<exe> r2r/msgs
    auto bin = exe_dir();
    if (!bin.empty()) {
        for (const auto& cand : {bin.parent_path() / "msgs", bin.parent_path().parent_path() / "msgs"}) {
            std::error_code ec;
            if (fs::is_directory(cand / "std_msgs", ec)) return cand.string();
        }
    }
    return R2R_MSGS_DIR_DEFAULT;
}

}  // namespace

TypeCheckMode type_check_mode_from_string(const std::string& s) {
    if (s == "off" || s == "none" || s == "false") return TypeCheckMode::Off;
    if (s == "warn" || s == "warning") return TypeCheckMode::Warn;
    return TypeCheckMode::Strict;
}

std::string to_string(TypeCheckMode m) {
    switch (m) {
        case TypeCheckMode::Off: return "off";
        case TypeCheckMode::Warn: return "warn";
        case TypeCheckMode::Strict: return "strict";
    }
    return "strict";
}

TypeCheckMode type_check_mode() {
    int v = g_mode.load();
    if (v < 0) {
        const char* e = std::getenv("R2R_TYPE_CHECK");
        v = static_cast<int>(e && *e ? type_check_mode_from_string(e) : TypeCheckMode::Strict);
        g_mode.store(v);
    }
    return static_cast<TypeCheckMode>(v);
}

void set_type_check_mode(TypeCheckMode m) { g_mode.store(static_cast<int>(m)); }

// -----------------------------------------------------------------------------
// MsgFieldType
// -----------------------------------------------------------------------------
bool MsgFieldType::is_primitive() const { return is_primitive_name(base); }

std::string MsgFieldType::to_string() const {
    std::string s = base;
    if (string_bound >= 0) s += "<=" + std::to_string(string_bound);
    switch (array) {
        case Array::None: break;
        case Array::Fixed: s += "[" + std::to_string(size) + "]"; break;
        case Array::Bounded: s += "[<=" + std::to_string(size) + "]"; break;
        case Array::Unbounded: s += "[]"; break;
    }
    return s;
}

// -----------------------------------------------------------------------------
// Parsing
// -----------------------------------------------------------------------------
static MsgFieldType parse_field_type(const std::string& type_string, const std::string& context_pkg) {
    MsgFieldType t;
    std::string s = type_string;
    if (!s.empty() && s.back() == ']') {
        auto lb = s.rfind('[');
        if (lb == std::string::npos) throw std::runtime_error("类型 '" + type_string + "' 方括号不匹配");
        std::string inner = s.substr(lb + 1, s.size() - lb - 2);
        s = s.substr(0, lb);
        if (inner.empty()) {
            t.array = MsgFieldType::Array::Unbounded;
        } else if (inner.rfind("<=", 0) == 0) {
            t.array = MsgFieldType::Array::Bounded;
            t.size = parse_uint(inner.substr(2), type_string);
        } else {
            t.array = MsgFieldType::Array::Fixed;
            t.size = parse_uint(inner, type_string);
            if (t.size == 0) throw std::runtime_error("定长数组长度不能为 0: '" + type_string + "'");
        }
    }
    auto le = s.find("<=");
    if (le != std::string::npos) {
        std::string head = s.substr(0, le);
        if (head != "string" && head != "wstring")
            throw std::runtime_error("只有 string/wstring 能带上界: '" + type_string + "'");
        t.string_bound = parse_uint(s.substr(le + 2), type_string);
        s = head;
    }
    if (is_primitive_name(s)) {
        t.base = s;
        return t;
    }
    std::vector<std::string> parts;
    std::stringstream ss(s);
    for (std::string p; std::getline(ss, p, '/');) parts.push_back(p);
    std::string pkg, name;
    if (parts.size() == 1) {
        pkg = (s == "Header") ? "std_msgs" : context_pkg;
        name = s;
    } else if (parts.size() == 2) {
        pkg = parts[0];
        name = parts[1];
    } else if (parts.size() == 3 && parts[1] == "msg") {
        pkg = parts[0];
        name = parts[2];
    } else {
        throw std::runtime_error("无法识别的类型 '" + type_string + "'");
    }
    if (!std::regex_match(pkg, pkg_re()) || !std::regex_match(name, msg_re()))
        throw std::runtime_error("无效的类型名 '" + type_string + "'");
    t.base = pkg + "/msg/" + name;
    return t;
}

MsgDef parse_msg_text(const std::string& pkg, const std::string& name, const std::string& text,
                      const std::string& source) {
    if (!std::regex_match(pkg, pkg_re())) throw std::runtime_error("无效的包名 '" + pkg + "'");
    if (!std::regex_match(name, msg_re()))
        throw std::runtime_error("无效的消息名 '" + name + "'（需大驼峰）");
    MsgDef d;
    d.pkg = pkg;
    d.name = name;
    d.source = source;
    std::set<std::string> names;
    std::istringstream is(text);
    std::string raw;
    int lineno = 0;
    while (std::getline(is, raw)) {
        ++lineno;
        std::replace(raw.begin(), raw.end(), '\t', ' ');
        std::string line = raw, comment;
        auto h = line.find('#');
        if (h != std::string::npos) {
            comment = trim(line.substr(h + 1));
            line = line.substr(0, h);
        }
        line = trim(line);
        if (line.empty()) {
            if (!comment.empty() && !raw.empty() && raw[0] == ' ' && !d.fields.empty())
                d.fields.back().comment += (d.fields.back().comment.empty() ? "" : "\n") + comment;
            continue;
        }
        const std::string where = pkg + "/" + name + ":" + std::to_string(lineno);
        auto sp = line.find(' ');
        if (sp == std::string::npos) throw std::runtime_error(where + ": 缺少字段名: '" + raw + "'");
        std::string type_string = line.substr(0, sp);
        std::string rest = trim(line.substr(sp + 1));
        MsgFieldType t;
        try {
            t = parse_field_type(type_string, pkg);
        } catch (const std::exception& e) {
            throw std::runtime_error(where + ": " + e.what());
        }
        auto eq = rest.find('=');
        if (eq != std::string::npos) {
            std::string cname = trim(rest.substr(0, eq));
            if (!std::regex_match(cname, const_re()))
                throw std::runtime_error(where + ": 常量名需全大写: '" + cname + "'");
            if (t.array != MsgFieldType::Array::None || !t.is_primitive())
                throw std::runtime_error(where + ": 常量只能是基本类型");
            d.constants.push_back(t.to_string() + " " + cname + "=" + trim(rest.substr(eq + 1)));
            continue;
        }
        auto sp2 = rest.find(' ');
        std::string fname = rest.substr(0, sp2);
        std::string deflt = sp2 == std::string::npos ? "" : trim(rest.substr(sp2 + 1));
        if (!std::regex_match(fname, field_re()) || fname.find("__") != std::string::npos ||
            fname.back() == '_')
            throw std::runtime_error(where + ": 无效的字段名 '" + fname + "'");
        if (!names.insert(fname).second) throw std::runtime_error(where + ": 字段重复 '" + fname + "'");
        if (!deflt.empty() && !t.is_primitive())
            throw std::runtime_error(where + ": 嵌套类型字段不能有默认值");
        d.fields.push_back(MsgField{fname, t, comment});
    }
    return d;
}

NormalizedType normalize_type_name(const std::string& name) {
    NormalizedType n;
    std::string s = trim(name);
    const std::string suffix = "@humble";
    if (s.size() > suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0) {
        s = s.substr(0, s.size() - suffix.size());
        n.humble = true;
    }
    auto it = legacy_aliases().find(s);
    if (it != legacy_aliases().end()) {
        n.full = it->second;
        n.via_alias = true;
        return n;
    }
    auto slash = s.find('/');
    if (slash != std::string::npos && s.find('/', slash + 1) == std::string::npos)
        s = s.substr(0, slash) + "/msg/" + s.substr(slash + 1);
    n.full = s;
    return n;
}

bool port_types_compatible(const std::string& producer, const std::string& consumer) {
    return normalize_type_name(producer).full == normalize_type_name(consumer).full;
}

// -----------------------------------------------------------------------------
// Registration form
// -----------------------------------------------------------------------------
MsgTypeRegistry& MsgTypeRegistry::global() {
    static MsgTypeRegistry reg;
    return reg;
}

void MsgTypeRegistry::reset() {
    std::lock_guard<std::mutex> lk(mu_);
    defs_.clear();
    roots_.clear();
    load_errors_.clear();
    hash_cache_.clear();
    defaults_loaded_ = false;
    revision_.fetch_add(1,std::memory_order_release);
}

void MsgTypeRegistry::load_defaults_locked() {
    if (defaults_loaded_) return;
    defaults_loaded_ = true;
    add_root_locked(default_msgs_dir());
    if (const char* p = std::getenv("R2R_PROJECT_DIR"); p && *p)
        add_root_locked((fs::path(p) / "msgs").string());
    if (const char* p = std::getenv("R2R_MSG_PATH"); p && *p) {
        std::stringstream ss(p);
        for (std::string r; std::getline(ss, r, ':');)
            if (!r.empty()) add_root_locked(r);
    }
}

size_t MsgTypeRegistry::add_root(const std::string& root) {
    std::lock_guard<std::mutex> lk(mu_);
    load_defaults_locked();
    return add_root_locked(root);
}

size_t MsgTypeRegistry::add_root_locked(const std::string& root) {
    std::error_code ec;
    if (root.empty() || !fs::is_directory(root, ec)) return 0;
    std::string abs = fs::weakly_canonical(root, ec).string();
    if (std::find(roots_.begin(), roots_.end(), abs) != roots_.end()) return 0;
    roots_.push_back(abs);
    std::vector<fs::path> files;
    for (const auto& pkg : fs::directory_iterator(abs, ec)) {
        fs::path mdir = pkg.path() / "msg";
        if (!fs::is_directory(mdir, ec)) continue;
        for (const auto& f : fs::directory_iterator(mdir, ec))
            if (f.path().extension() == ".msg") files.push_back(f.path());
    }
    std::sort(files.begin(), files.end());
    size_t n = 0;
    for (const auto& f : files) {
        try {
            add_text_locked(f.parent_path().parent_path().filename().string(), f.stem().string(),
                            read_file(f), f.string());
            ++n;
        } catch (const std::exception& e) {
            load_errors_.push_back(e.what());
        }
    }
    return n;
}

size_t MsgTypeRegistry::add_package_dir(const std::string& pkg, const std::string& msg_dir) {
    std::lock_guard<std::mutex> lk(mu_);
    load_defaults_locked();
    std::error_code ec;
    if (!fs::is_directory(msg_dir, ec)) return 0;
    size_t n = 0;
    for (const auto& f : fs::directory_iterator(msg_dir, ec)) {
        if (f.path().extension() != ".msg") continue;
        try {
            add_text_locked(pkg, f.path().stem().string(), read_file(f.path()), f.path().string());
            ++n;
        } catch (const std::exception& e) {
            load_errors_.push_back(e.what());
        }
    }
    return n;
}

const MsgDef& MsgTypeRegistry::add_text(const std::string& pkg, const std::string& name,
                                        const std::string& text, const std::string& source) {
    std::lock_guard<std::mutex> lk(mu_);
    load_defaults_locked();
    return add_text_locked(pkg, name, text, source);
}

const MsgDef& MsgTypeRegistry::add_text_locked(const std::string& pkg, const std::string& name,
                                               const std::string& text, const std::string& source) {
    MsgDef d = parse_msg_text(pkg, name, text, source);
    auto it = defs_.find(d.full_name());
    if (it != defs_.end()) {
        if (structure_key(it->second) != structure_key(d))
            throw std::runtime_error("类型 " + d.full_name() + " 定义冲突：" + it->second.source +
                                     " 与 " + source + " 结构不同");
        return it->second;
    }
    hash_cache_.clear();
    auto& result=defs_.emplace(d.full_name(), std::move(d)).first->second;
    revision_.fetch_add(1,std::memory_order_release);
    return result;
}

const MsgDef* MsgTypeRegistry::find_locked(const std::string& full) const {
    auto it = defs_.find(full);
    return it == defs_.end() ? nullptr : &it->second;
}

bool MsgTypeRegistry::contains(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mu_);
    const_cast<MsgTypeRegistry*>(this)->load_defaults_locked();
    return find_locked(normalize_type_name(name).full) != nullptr;
}

std::optional<MsgDef> MsgTypeRegistry::get(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mu_);
    const_cast<MsgTypeRegistry*>(this)->load_defaults_locked();
    const MsgDef* d = find_locked(normalize_type_name(name).full);
    if (!d) return std::nullopt;
    return *d;
}

std::vector<std::string> MsgTypeRegistry::names() const {
    std::lock_guard<std::mutex> lk(mu_);
    const_cast<MsgTypeRegistry*>(this)->load_defaults_locked();
    std::vector<std::string> out;
    for (const auto& [k, _] : defs_) out.push_back(k);
    return out;
}

std::vector<std::string> MsgTypeRegistry::roots() const {
    std::lock_guard<std::mutex> lk(mu_);
    const_cast<MsgTypeRegistry*>(this)->load_defaults_locked();
    return roots_;
}

std::vector<std::string> MsgTypeRegistry::load_errors() const {
    std::lock_guard<std::mutex> lk(mu_);
    const_cast<MsgTypeRegistry*>(this)->load_defaults_locked();
    return load_errors_;
}

std::vector<std::string> MsgTypeRegistry::check_resolved() const {
    std::lock_guard<std::mutex> lk(mu_);
    const_cast<MsgTypeRegistry*>(this)->load_defaults_locked();
    std::vector<std::string> errs;
    for (const auto& [full, d] : defs_)
        for (const auto& f : d.fields)
            if (!f.type.is_primitive() && !find_locked(f.type.base))
                errs.push_back(full + " 引用了未知类型 " + f.type.base);
    std::map<std::string, int> state;
    std::function<void(const std::string&, std::vector<std::string>&)> visit =
        [&](const std::string& n, std::vector<std::string>& stack) {
            const MsgDef* d = find_locked(n);
            if (!d || state[n] == 2) return;
            if (state[n] == 1) {
                std::string cyc;
                for (const auto& s : stack) cyc += s + " -> ";
                errs.push_back("循环引用：" + cyc + n);
                return;
            }
            state[n] = 1;
            stack.push_back(n);
            for (const auto& f : d->fields)
                if (!f.type.is_primitive()) visit(f.type.base, stack);
            stack.pop_back();
            state[n] = 2;
        };
    for (const auto& [n, _] : defs_) {
        std::vector<std::string> stack;
        visit(n, stack);
    }
    return errs;
}

std::string MsgTypeRegistry::type_description_json(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mu_);
    const_cast<MsgTypeRegistry*>(this)->load_defaults_locked();
    const std::string full = normalize_type_name(name).full;
    const MsgDef* top = find_locked(full);
    if (!top) throw std::out_of_range("未知类型 '" + name + "'");
    std::set<std::string> refs;  // std::set orderly, consistent with Python sorted() (ASCII bytes)
    std::vector<std::string> queue;
    for (const auto& f : top->fields)
        if (!f.type.is_primitive()) queue.push_back(f.type.base);
    while (!queue.empty()) {
        std::string n = queue.back();
        queue.pop_back();
        if (!refs.insert(n).second) continue;
        const MsgDef* d = find_locked(n);
        if (!d) throw std::out_of_range(full + " 引用了未知类型 " + n);
        for (const auto& f : d->fields)
            if (!f.type.is_primitive()) queue.push_back(f.type.base);
    }
    std::string out = "{\"type_description\": " + individual_description_json(*top) +
                      ", \"referenced_type_descriptions\": [";
    bool first = true;
    for (const auto& r : refs) {
        if (!first) out += ", ";
        out += individual_description_json(*find_locked(r));
        first = false;
    }
    out += "]}";
    return out;
}

std::string MsgTypeRegistry::type_hash(const std::string& name) const {
    const std::string full = normalize_type_name(name).full;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = hash_cache_.find(full);
        if (it != hash_cache_.end()) return it->second;
    }
    std::string h = "RIHS01_" + sha256_hex(type_description_json(full));
    std::lock_guard<std::mutex> lk(mu_);
    hash_cache_[full] = h;
    return h;
}


std::string ros_interface_hash(const std::string& full) {
    if (!std::regex_match(full, std::regex("[A-Za-z][A-Za-z0-9_]*/(srv|action)/[A-Za-z][A-Za-z0-9_]*")))
        throw std::invalid_argument("invalid ROS interface type");
    const auto slash = full.find('/'), last = full.rfind('/');
    if (slash == std::string::npos || slash == last) throw std::invalid_argument("invalid ROS interface type");
    const auto pkg = full.substr(0, slash), kind = full.substr(slash + 1, last - slash - 1), name = full.substr(last + 1);
    if (kind != "srv" && kind != "action") throw std::invalid_argument("expected srv/action interface");
    MsgTypeRegistry registry;
    const auto roots = MsgTypeRegistry::global().roots();
    for (const auto& root : roots) registry.add_root(root);
    std::string signature;
    for (const auto& root : roots) {
        const auto path = fs::path(root) / pkg / kind / (name + "." + kind);
        if (!fs::is_regular_file(path)) continue;
        std::istringstream input(read_file(path));
        std::vector<std::string> parts(1);
        std::string line;
        while (std::getline(input, line)) {
            const auto clean = trim(line.substr(0, line.find('#')));
            if (clean == "---") parts.emplace_back();
            else parts.back() += line + "\n";
        }
        const std::vector<std::string> labels = kind == "srv" ? std::vector<std::string>{"Request", "Response"} :
                                                                          std::vector<std::string>{"Goal", "Result", "Feedback"};
        if (parts.size() != labels.size()) throw std::runtime_error("invalid interface sections");
        nlohmann::json hashes = nlohmann::json::array();
        for (size_t i = 0; i < parts.size(); ++i) {
            registry.add_text(pkg, name + labels[i], parts[i]);
            hashes.push_back(nlohmann::json::array({labels[i], registry.type_hash(pkg + "/msg/" + name + labels[i])}));
        }
        const auto current = "R2RI01_" + sha256_hex(hashes.dump());
        if (!signature.empty() && signature != current) throw std::runtime_error("conflicting ROS interface definitions");
        signature = current;
    }
    if (signature.empty()) throw std::runtime_error("ROS interface definition not found: " + full);
    return signature;
}

}  // namespace r2r::core
