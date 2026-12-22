#include "r2r/core/packaged_runtime.hpp"
#include "test_temp_directory.hpp"
#include <catch.hpp>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <sys/stat.h>

using r2r::core::PackagedRuntime;
namespace fs = std::filesystem;

namespace {
class Environment {
public:
    Environment() {
        for (const char* name : {"R2R_ROOT", "R2R_PY_MODULE_DIR", "R2R_PYTHON_RUNTIME_DIR",
                "PYTHONHOME", "PYTHONPATH", "PYTHONNOUSERSITE", "PYTHONUSERBASE", "PYTHONPLATLIBDIR",
                "R2R_WORKER_PYTHON_HOME_OVERRIDE", "R2R_WORKER_VENV_SITE_OVERRIDE"}) {
            const char* value = std::getenv(name);
            previous[name] = value ? std::optional<std::string>(value) : std::nullopt;
        }
    }
    ~Environment() {
        for (const auto& [name, value] : previous) {
            if (value) ::setenv(name.c_str(), value->c_str(), 1);
            else ::unsetenv(name.c_str());
        }
    }
private:
    std::map<std::string, std::optional<std::string>> previous;
};

void file(const fs::path& path, const std::string& text = "") {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

void package(const fs::path& root) {
    file(root / "bin/r2r_daemon");
    file(root / "VERSION", "r2r_version=0.7.5\ndefault_python=3.10\n");
    file(root / "ENVIRONMENTS", "# version mode interpreter worker\n"
        "3.10 full python/3.10/bin/python3.10 bin/r2r_worker\n"
        "3.11 full python/3.11/bin/python3.11 bin/r2r_worker_py311\n");
    for (const auto* version : {"3.10", "3.11"}) {
        const auto home = root / "python" / version;
        file(home / "bin" / (std::string("python") + version));
        ::chmod((home / "bin" / (std::string("python") + version)).c_str(), 0755);
        file(home / "lib" / (std::string("python") + version) / "encodings/__init__.py");
    }
    file(root / "python_runtime/r2r/__init__.py");
    file(root / "python_runtime/r2r_worker_stream.py");
    fs::create_directories(root / "venv/lib/python3.10/site-packages");
}
}

TEST_CASE("Source binaries do not inherit ZIP startup policy", "[packaged_runtime]") {
    TestTempDirectory temp;
    file(temp.path / "bin/r2r_daemon");
    file(temp.path / "VERSION", "0.7.5\n");
    REQUIRE_FALSE(PackagedRuntime::discover(temp.path / "bin/r2r_daemon"));
}

TEST_CASE("Package lookup survives relocation and executable symlinks", "[packaged_runtime]") {
    TestTempDirectory temp;
    auto root = temp.path / "安装目录 with spaces";
    package(root);
    const auto moved = temp.path / "moved package";
    fs::rename(root, moved);
    fs::create_symlink(moved / "bin/r2r_daemon", temp.path / "daemon");
    auto runtime = PackagedRuntime::discover(temp.path / "daemon");
    REQUIRE(runtime);
    REQUIRE(runtime->root == moved);
    REQUIRE(runtime->python_home("3.11") == moved / "python/3.11");
    REQUIRE(runtime->default_site() == moved / "venv/lib/python3.10/site-packages");
}

TEST_CASE("A replaced executable keeps its installation directory", "[packaged_runtime]") {
    TestTempDirectory temp;
    package(temp.path);
    const auto proc_link = temp.path / "proc-exe";
    fs::create_symlink(temp.path / "bin/r2r_daemon (deleted)", proc_link);
    REQUIRE(PackagedRuntime::discover(proc_link)->root == temp.path);
}

TEST_CASE("Incomplete packages fail with a repair location", "[packaged_runtime]") {
    TestTempDirectory temp;
    package(temp.path);
    SECTION("metadata") {
        fs::remove(temp.path / "VERSION");
        REQUIRE_THROWS_WITH(PackagedRuntime::discover(temp.path / "bin/r2r_daemon"), Catch::Contains("VERSION"));
    }
    SECTION("stdlib") {
        fs::remove_all(temp.path / "python/3.10/lib");
        REQUIRE_THROWS_WITH(PackagedRuntime::discover(temp.path / "bin/r2r_daemon"), Catch::Contains("standard library"));
    }
    SECTION("SDK") {
        fs::remove(temp.path / "python_runtime/r2r/__init__.py");
        REQUIRE_THROWS_WITH(PackagedRuntime::discover(temp.path / "bin/r2r_daemon"), Catch::Contains("r2r/__init__.py"));
    }
    SECTION("uninstalled default venv allows native or named-only deployments") {
        fs::remove_all(temp.path / "venv");
        REQUIRE(PackagedRuntime::discover(temp.path / "bin/r2r_daemon")->default_site().empty());
    }
    SECTION("invalid version") {
        file(temp.path / "VERSION", "default_python=../../elsewhere\n");
        REQUIRE_THROWS_WITH(PackagedRuntime::discover(temp.path / "bin/r2r_daemon"), Catch::Contains("default_python"));
    }
    SECTION("optional externally linked ABI") {
        std::ofstream(temp.path / "ENVIRONMENTS", std::ios::app)
            << "3.12 link - bin/r2r_worker_py312\n";
        REQUIRE(PackagedRuntime::discover(temp.path / "bin/r2r_daemon"));
    }
    SECTION("invalid interpreter path") {
        file(temp.path / "ENVIRONMENTS", "3.10 full ../../python bin/r2r_worker\n");
        REQUIRE_THROWS_WITH(PackagedRuntime::discover(temp.path / "bin/r2r_daemon"), Catch::Contains("interpreter path"));
    }
}

TEST_CASE("Package default isolates host Python settings", "[packaged_runtime]") {
    TestTempDirectory temp;
    package(temp.path);
    Environment restore;
    ::setenv("PYTHONHOME", "/host/python", 1);
    ::setenv("PYTHONPATH", "/opt/ros/site-packages", 1);
    ::setenv("PYTHONUSERBASE", "/host/user", 1);
    ::setenv("PYTHONPLATLIBDIR", "lib64", 1);
    auto runtime = *PackagedRuntime::discover(temp.path / "bin/r2r_daemon");
    runtime.configure_daemon();
    REQUIRE(std::string(std::getenv("R2R_ROOT")) == temp.path.string());
    REQUIRE(std::string(std::getenv("PYTHONHOME")) == (temp.path / "python/3.10").string());
    REQUIRE(std::string(std::getenv("PYTHONPATH")) ==
            (temp.path / "venv/lib/python3.10/site-packages").string() + ":" + (temp.path / "python_runtime").string());
    REQUIRE(std::string(std::getenv("PYTHONNOUSERSITE")) == "1");
    REQUIRE(std::getenv("PYTHONUSERBASE") == nullptr);
    REQUIRE(std::getenv("PYTHONPLATLIBDIR") == nullptr);
}

TEST_CASE("Each packaged Worker selects its Python ABI and configured dependencies", "[packaged_runtime]") {
    TestTempDirectory temp;
    package(temp.path);
    Environment restore;
    auto runtime = *PackagedRuntime::discover(temp.path / "bin/r2r_daemon");
    runtime.configure_daemon();
    SECTION("another ABI does not inherit default site-packages") {
        runtime.configure_worker("3.11");
        REQUIRE(std::string(std::getenv("PYTHONHOME")) == (temp.path / "python/3.11").string());
        REQUIRE(std::string(std::getenv("PYTHONPATH")) == (temp.path / "python_runtime").string());
    }
    SECTION("named environment is explicit even for the default ABI") {
        auto site = temp.path / "application dependencies";
        fs::create_directories(site);
        ::setenv("R2R_WORKER_VENV_SITE_OVERRIDE", site.c_str(), 1);
        runtime.configure_worker("3.10");
        REQUIRE(std::string(std::getenv("PYTHONPATH")) == site.string() + ":" + (temp.path / "python_runtime").string());
    }
    SECTION("explicit home must match Worker ABI") {
        ::setenv("R2R_WORKER_PYTHON_HOME_OVERRIDE", (temp.path / "python/3.10").c_str(), 1);
        REQUIRE_THROWS_WITH(runtime.configure_worker("3.11"), Catch::Contains("Python 3.11 standard library"));
    }
    SECTION("absent named dependencies are reported") {
        ::setenv("R2R_WORKER_VENV_SITE_OVERRIDE", "/nonexistent-r2r-site", 1);
        REQUIRE_THROWS_WITH(runtime.configure_worker("3.11"), Catch::Contains("site-packages is missing"));
    }
}
