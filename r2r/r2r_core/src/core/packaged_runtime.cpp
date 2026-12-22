#include "r2r/core/packaged_runtime.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

namespace r2r::core {
namespace {

void set_environment(const char* key, const std::string& value) {
    if (::setenv(key, value.c_str(), 1) != 0)
        throw std::runtime_error(std::string("Cannot set runtime variable: ") + key);
}

void require_file(const std::filesystem::path& path) {
    if (!std::filesystem::is_regular_file(path))
        throw std::runtime_error("Incomplete R2R package: missing " + path.string() +
                                 ". Extract the complete Runtime ZIP for this machine.");
}

bool python_version(const std::string& value) {
    return value.size() >= 3 && value.size() <= 4 && value[0] == '3' && value[1] == '.' &&
           value.find_first_not_of("0123456789", 2) == std::string::npos;
}

void validate_home(const std::filesystem::path& home, const std::string& version) {
    if (!std::filesystem::is_regular_file(home / "lib" / ("python" + version) / "encodings/__init__.py"))
        throw std::runtime_error("Python " + version + " standard library is missing under " +
                                 home.string() + ". Check python_home in the node configuration "
                                 "or extract the matching Runtime ZIP again.");
}

void configure_common(const PackagedRuntime& runtime) {
    set_environment("R2R_ROOT", runtime.root.string());
    set_environment("R2R_PY_MODULE_DIR", (runtime.root / "lib").string());
    set_environment("R2R_PYTHON_RUNTIME_DIR", (runtime.root / "python_runtime").string());
    set_environment("PYTHONNOUSERSITE", "1");
    // These host settings can redirect the bundled interpreter's standard library.
    ::unsetenv("PYTHONUSERBASE");
    ::unsetenv("PYTHONPLATLIBDIR");
}

}  // namespace

std::optional<std::filesystem::path> PackagedRuntime::locate_root(const std::filesystem::path& executable) {
    std::error_code error;
    auto binary = std::filesystem::canonical(executable, error);
    std::filesystem::path directory;
    if (!error) {
        directory = binary.parent_path();
    } else {
        // /proc/self/exe retains the directory when its executable has been replaced.
        auto target = std::filesystem::read_symlink(executable);
        if (target.is_relative()) target = executable.parent_path() / target;
        directory = std::filesystem::canonical(target.parent_path());
    }
    const auto root = directory.parent_path();
    const bool marked = std::filesystem::exists(root / "ENVIRONMENTS") ||
                        std::filesystem::is_directory(root / "python_runtime") ||
                        std::filesystem::is_directory(root / "python");
    if (!marked) return std::nullopt;
    return root;
}

std::optional<PackagedRuntime> PackagedRuntime::discover(const std::filesystem::path& executable) {
    const auto location = locate_root(executable);
    if (!location) return std::nullopt;
    const auto& root = *location;
    require_file(root / "VERSION");
    require_file(root / "ENVIRONMENTS");
    // ':' separates PYTHONPATH entries and cannot represent an installation directory.
    if (root.string().find(':') != std::string::npos)
        throw std::runtime_error("R2R installation path contains ':'. Move the package to a path without ':'.");

    PackagedRuntime runtime;
    runtime.root = root;
    std::ifstream metadata(root / "VERSION");
    std::string line;
    while (std::getline(metadata, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("default_python=", 0) == 0) runtime.default_python = line.substr(15);
    }
    if (!python_version(runtime.default_python))
        throw std::runtime_error("Invalid default_python in " + (root / "VERSION").string());

    std::ifstream environments(root / "ENVIRONMENTS");
    while (std::getline(environments, line)) {
        std::istringstream row(line);
        std::string version, mode, interpreter, worker;
        if (!(row >> version) || version[0] == '#') continue;
        if (!(row >> mode >> interpreter >> worker) || !python_version(version))
            throw std::runtime_error("Invalid Python environment in " + (root / "ENVIRONMENTS").string());
        if (mode == "link" && interpreter == "-") continue;
        if (mode != "full")
            throw std::runtime_error("Invalid Python environment mode in " + (root / "ENVIRONMENTS").string());
        const auto relative = std::filesystem::path(interpreter).lexically_normal();
        if (relative.is_absolute() || relative.empty() || *relative.begin() == "..")
            throw std::runtime_error("Invalid interpreter path in " + (root / "ENVIRONMENTS").string());
        runtime.interpreters.emplace(version, root / relative);
    }
    runtime.python_home(runtime.default_python);
    require_file(root / "python_runtime/r2r/__init__.py");
    require_file(root / "python_runtime/r2r_worker_stream.py");
    return runtime;
}

std::filesystem::path PackagedRuntime::python_home(const std::string& version) const {
    const auto entry = interpreters.find(version);
    if (entry == interpreters.end())
        throw std::runtime_error("Python " + version + " is not listed in " + (root / "ENVIRONMENTS").string());
    require_file(entry->second);
    if (::access(entry->second.c_str(), X_OK) != 0)
        throw std::runtime_error("Python interpreter is not executable: " + entry->second.string());
    auto home = entry->second.parent_path().parent_path();
    validate_home(home, version);
    return home;
}

std::filesystem::path PackagedRuntime::default_site() const {
    const auto site = root / "venv/lib" / ("python" + default_python) / "site-packages";
    return std::filesystem::is_directory(site) ? site : std::filesystem::path{};
}

void PackagedRuntime::configure_daemon() const {
    configure_common(*this);
    set_environment("PYTHONHOME", python_home(default_python).string());
    const auto site = default_site();
    set_environment("PYTHONPATH", (site.empty() ? "" : site.string() + ":") +
                                (root / "python_runtime").string());
    ::unsetenv("R2R_WORKER_PYTHON_HOME_OVERRIDE");
    ::unsetenv("R2R_WORKER_VENV_SITE_OVERRIDE");
}

void PackagedRuntime::configure_worker(const std::string& version) const {
    configure_common(*this);
    const char* override_home = std::getenv("R2R_WORKER_PYTHON_HOME_OVERRIDE");
    const auto home = override_home && *override_home ? std::filesystem::path(override_home) : python_home(version);
    validate_home(home, version);
    set_environment("PYTHONHOME", home.string());
    const char* override_site = std::getenv("R2R_WORKER_VENV_SITE_OVERRIDE");
    const auto site = override_site ? std::filesystem::path(override_site) :
                      version == default_python ? default_site() : std::filesystem::path{};
    if (site.string().find(':') != std::string::npos)
        throw std::runtime_error("Python environment path contains ':'. Update venv_site to a path without ':'.");
    if (!site.empty() && !std::filesystem::is_directory(site))
        throw std::runtime_error("Python environment site-packages is missing: " + site.string() +
                                 ". Recreate the named environment or update venv_site.");
    set_environment("PYTHONPATH", (site.empty() ? "" : site.string() + ":") +
                                (root / "python_runtime").string());
}

}  // namespace r2r::core
