#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>

namespace r2r::core {

struct PackagedRuntime {
    std::filesystem::path root;
    std::string default_python;
    std::map<std::string, std::filesystem::path> interpreters;

    static bool prepare_libraries(int argc, char** argv);
    static std::optional<std::filesystem::path> locate_root(
        const std::filesystem::path& executable = "/proc/self/exe");
    static std::optional<PackagedRuntime> discover(
        const std::filesystem::path& executable = "/proc/self/exe");
    std::filesystem::path python_home(const std::string& version) const;
    std::filesystem::path default_site() const;
    void configure_daemon() const;
    void configure_worker(const std::string& version) const;
};

}  // namespace r2r::core
