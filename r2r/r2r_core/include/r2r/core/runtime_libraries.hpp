#pragma once

#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace r2r::core {

struct RuntimeLibrary {
    unsigned machine = 0;
    std::set<std::string> versions;
};

std::optional<RuntimeLibrary> read_runtime_library(const std::filesystem::path& path);
bool covers_runtime_library(const std::filesystem::path& candidate,
                            const std::filesystem::path& bundled);
std::vector<std::filesystem::path> system_runtime_directories();
std::optional<std::string> select_runtime_libraries(
    const std::filesystem::path& root, const std::filesystem::path& executable,
    const std::vector<std::filesystem::path>& directories);

}  // namespace r2r::core
