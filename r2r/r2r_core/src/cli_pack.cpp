#include "cli_i18n.hpp"
/** Python primitives share one distribution format, whether authored as a file or a package. */
#include "cli_scaffold.hpp"
#include "r2r/core/config_loader.hpp"
#include "r2r/core/primitive_spec.hpp"
#include <yaml-cpp/yaml.h>
#include <spdlog/spdlog.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
namespace {
struct Temp {
    fs::path path;
    bool cleanup = true;
    explicit Temp(const fs::path& parent = fs::temp_directory_path()) {
        std::string pattern = (parent / ".r2r-python-XXXXXX").string();
        auto* created = ::mkdtemp(pattern.data());
        if (!created) throw std::runtime_error("cannot create package staging directory");
        path = created;
    }
    ~Temp() { if (cleanup) { std::error_code ec; fs::remove_all(path, ec); } }
};

fs::path package_tool() {
    std::error_code ec;
    auto self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        auto base = self.parent_path();
        for (int i = 0; i < 4; ++i, base = base.parent_path())
            for (const auto& relative : {"python_runtime/r2r_package_tool.py", "r2r_core/python_runtime/r2r_package_tool.py"})
                if (fs::is_regular_file(base / relative)) return base / relative;
    }
    // Out-of-tree developer builds; installed bundles use their adjacent runtime.
    auto source = fs::path(__FILE__).parent_path().parent_path() / "python_runtime/r2r_package_tool.py";
    if (fs::is_regular_file(source)) return source;
    throw std::runtime_error("Python packaging helper is missing; install the matching python_runtime directory");
}

void tool(const std::string& operation, const fs::path& source, const fs::path& target) {
    const auto python = r2r::scaffold::find_python();
    if (python.empty()) throw std::runtime_error("Python 3 is required for primitive validation and packaging");
    std::vector<std::string> args{python, package_tool().string(), operation, source.string(), target.string()};
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    const auto pid = ::fork();
    if (pid < 0) throw std::runtime_error("cannot start Python package validator");
    if (pid == 0) { ::execvp(argv[0], argv.data()); ::_exit(127); }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) throw std::runtime_error("cannot wait for package validator");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("package validation/archiving failed; see the diagnostic above");
}

std::string default_directory(const std::string& dir, const std::string& config) {
    if (!dir.empty()) return dir;
    if (!config.empty()) return r2r::core::RuntimeConfig::load(config).extensions.python_primitive_dir;
    for (const auto* candidate : {"primitives/python", "../primitives/python"})
        if (fs::is_directory(candidate)) return candidate;
    throw std::runtime_error(r2r::cli::tr("无法确定原语目录，请使用 --dir 或 --config 指定"));
}

fs::path locate(const std::string& target, const std::string& dir, const std::string& config) {
    if (fs::exists(target)) return fs::absolute(target).lexically_normal();
    if (target.find('/') != std::string::npos || fs::path(target).extension() == ".py")
        throw std::runtime_error(r2r::cli::tr("原语路径不存在: ") + target);
    if (auto error = r2r::scaffold::validate_id(r2r::core::primitive_base_id(target)); !error.empty()) throw std::runtime_error(error);
    auto package = fs::path(default_directory(dir, config)) / (r2r::scaffold::id_to_module(r2r::core::primitive_base_id(target)) + (target.find('@')==std::string::npos?"":target.substr(target.find('@'))));
    auto file = fs::path(package.string() + ".py");
    if (fs::exists(package) && fs::exists(file))
        throw std::runtime_error(r2r::cli::tr("同一原语同时存在单文件和目录包，请先移除重复定义: ") + target);
    if (fs::is_directory(package)) return fs::absolute(package);
    if (fs::is_regular_file(file)) return fs::absolute(file);
    throw std::runtime_error(r2r::cli::tr("找不到原语文件或目录: ") + target);
}

fs::path validate(const fs::path& stage) {
    std::ifstream input(stage / "description.json");
    nlohmann::json description;
    input >> description;
    auto spec = description.at("spec");
    const auto name = description.at("name").get<std::string>();
    r2r::core::require_valid_primitive_spec(spec);
    if (spec.at("lang") != "python" || (r2r::scaffold::id_to_module(spec.at("id").get<std::string>()) != name &&
        r2r::scaffold::id_to_module(spec.at("id").get<std::string>())+"@"+spec.at("version").get<std::string>() != name))
        throw std::runtime_error(r2r::cli::tr("原语 ID、语言与文件名/目录名不一致"));
    const auto root = stage / name;
    const auto manifest = root / "r2r_package.yaml";
    if (fs::exists(manifest)) {
        auto node = YAML::LoadFile(manifest.string());
        if (!node.IsMap()) throw std::runtime_error("r2r_package.yaml must be a mapping");
        for (const auto* field : {"id", "version", "author", "lang"}) {
            if (node[field] && (!node[field].IsScalar() || node[field].as<std::string>() != spec.at(field).get<std::string>()))
                throw std::runtime_error(std::string("r2r_package.yaml ") + field + " differs from decorator spec");
        }
        for (const auto* field : {"id", "version", "author", "lang"})
            if (!node[field]) node[field]=spec.at(field).get<std::string>();
        { std::ofstream output(manifest); output << node << '\n'; if(!output)throw std::runtime_error("cannot write package metadata"); }
        if (node["assets"]) {
            if (!node["assets"].IsSequence()) throw std::runtime_error("assets must be an array");
            for (const auto& asset : node["assets"]) {
                const fs::path relative(asset.as<std::string>());
                if (relative.empty() || relative.is_absolute()) throw std::runtime_error("unsafe asset path");
                for (const auto& part : relative) if (part == "..") throw std::runtime_error("unsafe asset path");
                if (!fs::exists(root / relative)) throw std::runtime_error("missing package asset: " + relative.string());
            }
        }
    } else {
        spec["entry"] = "__init__.py";
        spec["assets"] = nlohmann::json::array();
        spec["dependencies"] = nlohmann::json::array();
        YAML::Emitter yaml;
        yaml << YAML::Load(spec.dump());
        std::ofstream output(manifest);
        output << "# Generated from the Python declaration; edit the source to change its interface.\n" << yaml.c_str() << '\n';
        if (!output) throw std::runtime_error("cannot write generated package manifest");
    }
    return root;
}

struct Options {
    std::string target, out, dir, config;
    bool force = false, help = false;
};
Options parse(const std::vector<std::string>& args, bool install) {
    Options options;
    for (size_t i = 0; i < args.size(); ++i) {
        const auto& arg = args[i];
        auto next = [&]() {
            if (++i >= args.size()) throw std::runtime_error(r2r::cli::tr("选项需要参数: ") + arg);
            return args[i];
        };
        if (arg == "--help" || arg == "-h") options.help = true;
        else if (arg == "--dir") options.dir = next();
        else if (arg == "--config") options.config = next();
        else if (!install && arg == "--out") options.out = next();
        else if (install && arg == "--force") options.force = true;
        else if (!arg.empty() && arg[0] == '-') throw std::runtime_error(r2r::cli::tr("未知选项: ") + arg);
        else if (!options.target.empty()) throw std::runtime_error(r2r::cli::tr("只能指定一个原语或归档"));
        else options.target = arg;
    }
    if (!options.dir.empty() && !options.config.empty()) throw std::runtime_error(r2r::cli::tr("--dir 与 --config 只能选择一个"));
    return options;
}

void usage(bool install) {
    if (install) {
        std::cout << r2r::cli::tr("用法: r2r install <归档.tar.gz|原语.py> [--dir DIR | --config CONF] [--force]\n")
                  << r2r::cli::tr("校验语法、spec、清单、归档路径和校验和后安装；不同版本独立安装；--force 只替换目标版本。\n")
                  << r2r::cli::tr("安装后执行 project reload，并在 manifest 中声明 capability；第三方库由目标 Python 环境管理。\n");
    } else {
        std::cout << r2r::cli::tr("用法: r2r pack <原语.py|包目录|原语ID> [--out FILE.tar.gz] [--dir DIR | --config CONF]\n")
                  << r2r::cli::tr("单文件和目录包使用相同的 spec 校验，生成标准 .tar.gz + .sha256。\n")
                  << r2r::cli::tr("单文件仅封装自身，自动生成清单；目录包携带内部模块与资源。不会导入用户代码。\n")
                  << r2r::cli::tr("示例: r2r pack primitives/python/R2R_Example_Echo__demo.py\n")
                  << "      r2r pack R2R.Example.Echo__demo --dir primitives/python\n"
                  << r2r::cli::tr("C++ 包沿用 r2r build → pack → install。\n");
    }
}

int pack(const std::vector<std::string>& args) {
    const auto options = parse(args, false);
    if (options.help || options.target.empty()) { usage(false); return options.help ? 0 : 2; }
    const auto source = locate(options.target, options.dir, options.config);
    Temp staging;
    tool("prepare", source, staging.path);
    const auto root = validate(staging.path);
    std::ifstream metadata(staging.path/"description.json");
    const auto spec=nlohmann::json::parse(metadata).at("spec");
    const auto archive_name=r2r::scaffold::id_to_module(spec.at("id").get<std::string>())+"@"+spec.at("version").get<std::string>()+".tar.gz";
    (void)r2r::core::primitive_reference(spec.at("id").get<std::string>(),spec.at("version").get<std::string>());
    const auto output = fs::weakly_canonical(fs::absolute(options.out.empty()?archive_name:options.out));
    const auto canonical_source = fs::canonical(source);
    if (output == canonical_source || fs::weakly_canonical(output.string() + ".sha256") == canonical_source)
        throw std::runtime_error(r2r::cli::tr("归档输出不能覆盖原语源码"));
    if (fs::is_directory(source)) {
        const auto relative = output.lexically_relative(canonical_source);
        if (!relative.empty() && *relative.begin() != "..")
            throw std::runtime_error(r2r::cli::tr("归档请输出到原语源码目录之外"));
    }
    tool("pack", root, output);
    std::cout << r2r::cli::tr("✓ 已打包 ") << output << r2r::cli::tr("\n  校验和: ") << output.string() + ".sha256"
              << r2r::cli::tr("\n  分发后执行: r2r install ") << output << r2r::cli::tr(" --dir <原语目录>\n");
    return 0;
}

int install(const std::vector<std::string>& args) {
    const auto options = parse(args, true);
    if (options.help || options.target.empty()) { usage(true); return options.help ? 0 : 2; }
    auto destination = fs::absolute(default_directory(options.dir, options.config));
    Temp staging;
    const auto source = fs::absolute(options.target);
    tool(source.extension() == ".py" ? "prepare" : "unpack", source, staging.path);
    const auto root = validate(staging.path);
    fs::create_directories(destination);
    auto package = destination / root.filename();
    std::ifstream metadata(staging.path / "description.json");
    const auto info = nlohmann::json::parse(metadata);
    const auto version = info.at("spec").at("version").get<std::string>();
    (void)r2r::core::primitive_reference(info.at("spec").at("id").get<std::string>(), version);
    if (root.filename().string().find('@')==std::string::npos && fs::exists(destination/(root.filename().string()+"@"+version)))
        package=destination/(root.filename().string()+"@"+version);
    const auto legacy_manifest = package / "r2r_package.yaml";
    if (package.filename().string().find('@')==std::string::npos && fs::exists(legacy_manifest) && YAML::LoadFile(legacy_manifest.string())["version"].as<std::string>("") != version)
        package = destination / (root.filename().string() + "@" + version);
    const auto legacy_file=fs::path(package.string()+".py");
    if (fs::is_regular_file(legacy_file) && !fs::exists(package)) {
        Temp previous;
        try {
            tool("prepare",legacy_file,previous.path);
            std::ifstream prior(previous.path/"description.json");
            if(nlohmann::json::parse(prior).at("spec").at("version")!=version && root.filename().string().find('@')==std::string::npos)
                package=destination/(root.filename().string()+"@"+version);
        } catch(const std::exception&) {
            if (!options.force) throw std::runtime_error(r2r::cli::tr("无法确认已安装单文件原语版本；请先修复声明或使用 --force 修复"));
        }
    }
    const auto file = fs::path(package.string() + ".py");
    if ((fs::exists(package) || fs::exists(file) || fs::is_symlink(package) || fs::is_symlink(file)) && !options.force)
        throw std::runtime_error(r2r::cli::tr("同 ID 的原语已存在，请使用 --force 替换: ") + package.string());
    // Stage on the destination filesystem and keep both possible old forms until promotion succeeds.
    Temp local(destination);
    fs::copy(root, local.path / "new", fs::copy_options::recursive);
    bool saved_package = false, saved_file = false;
    try {
        if (fs::exists(package) || fs::is_symlink(package)) { fs::rename(package, local.path / "old-package"); saved_package = true; }
        if (fs::exists(file) || fs::is_symlink(file)) { fs::rename(file, local.path / "old-file"); saved_file = true; }
        fs::rename(local.path / "new", package);
    } catch (...) {
        const auto original = std::current_exception();
        std::error_code file_error, package_error;
        if (saved_file) fs::rename(local.path / "old-file", file, file_error);
        if (saved_package) fs::rename(local.path / "old-package", package, package_error);
        if (file_error || package_error) {
            local.cleanup = false;
            throw std::runtime_error(r2r::cli::tr("安装回滚未完成，旧版本保留在: ") + local.path.string());
        }
        std::rethrow_exception(original);
    }
    std::cout << r2r::cli::tr("✓ 已安装 ") << package << "\n"
              << r2r::cli::tr("执行 project reload 激活，并在 manifest 中声明 capability。\n")
              << r2r::cli::tr("第三方依赖请安装到目标 Python 环境；原语 ID 与任务引用保持不变。\n");
    return 0;
}
} // namespace

int run_pack(const std::vector<std::string>& args) {
    spdlog::set_level(spdlog::level::warn);
    try { return pack(args); }
    catch (const std::exception& error) { std::cerr << "Python primitive: " << error.what() << '\n'; return 1; }
}
int run_install(const std::vector<std::string>& args) {
    spdlog::set_level(spdlog::level::warn);
    try { return install(args); }
    catch (const std::exception& error) { std::cerr << "Python primitive: " << error.what() << '\n'; return 1; }
}
