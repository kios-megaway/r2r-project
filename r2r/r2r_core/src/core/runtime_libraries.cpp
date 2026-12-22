#include "r2r/core/runtime_libraries.hpp"
#include "r2r/core/packaged_runtime.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <elf.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace r2r::core {
namespace {
constexpr const char* probe_argument = "--r2r-runtime-library-probe";

class ElfFile {
public:
    explicit ElfFile(const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        if (!input || size < 0 || size > 64 * 1024 * 1024) return;
        data.resize(static_cast<size_t>(size));
        input.seekg(0);
        if (!input.read(data.data(), data.size())) data.clear();
    }

    bool contains(size_t offset, size_t size) const {
        return offset <= data.size() && size <= data.size() - offset;
    }

    template<class T> T read(size_t offset) const {
        if (!contains(offset, sizeof(T)))
            throw std::runtime_error("Invalid runtime ELF offset");
        T value;
        std::memcpy(&value, data.data() + offset, sizeof(value));
        return value;
    }

    std::string string(const Elf64_Shdr& table, size_t offset) const {
        if (table.sh_offset > data.size() || table.sh_size > data.size() - table.sh_offset ||
            offset >= table.sh_size) throw std::runtime_error("Invalid runtime ELF string");
        const auto* start = data.data() + table.sh_offset + offset;
        const auto* end = static_cast<const char*>(std::memchr(start, 0, table.sh_size - offset));
        if (!end) throw std::runtime_error("Unterminated runtime ELF string");
        return {start, end};
    }
private:
    std::vector<char> data;
};

bool probe_libraries(const std::filesystem::path& executable, const std::string& preload,
                     const std::filesystem::path& root) {
    std::vector<std::string> values;
    for (auto entry = environ; *entry; ++entry) {
        const std::string value(*entry);
        if (value.rfind("LD_PRELOAD=", 0) && value.rfind("LD_BIND_NOW=", 0) &&
            value.rfind("LD_LIBRARY_PATH=", 0)) values.push_back(value);
    }
    values.push_back("LD_PRELOAD=" + preload);
    values.push_back("LD_BIND_NOW=1");
    const char* inherited = std::getenv("LD_LIBRARY_PATH");
    values.push_back("LD_LIBRARY_PATH=" + (root / "lib").string() +
                     (inherited && *inherited ? ":" + std::string(inherited) : ""));
    std::vector<char*> environment;
    for (auto& value : values) environment.push_back(value.data());
    environment.push_back(nullptr);
    std::string path = executable.string();
    char* arguments[] = {path.data(), const_cast<char*>(probe_argument), nullptr};
    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0) return false;
    bool ready = ::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) == 0 &&
                 ::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0;
    pid_t pid = -1;
    const auto error = ready ? ::posix_spawn(&pid, path.c_str(), &actions, nullptr,
                                           arguments, environment.data()) : EINVAL;
    ::posix_spawn_file_actions_destroy(&actions);
    if (error) return false;
    int status;
    pid_t waited;
    do { waited = ::waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    return waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
}

std::optional<RuntimeLibrary> read_runtime_library(const std::filesystem::path& path) {
    try {
        ElfFile file(path);
        const auto header = file.read<Elf64_Ehdr>(0);
        if (std::memcmp(header.e_ident, ELFMAG, SELFMAG) ||
            header.e_ident[EI_CLASS] != ELFCLASS64 || header.e_ident[EI_DATA] != ELFDATA2LSB ||
            header.e_type != ET_DYN || header.e_shentsize != sizeof(Elf64_Shdr) || !header.e_shnum ||
            !file.contains(header.e_shoff, header.e_shnum * sizeof(Elf64_Shdr)))
            return std::nullopt;
        auto section = [&](size_t index) {
            if (index >= header.e_shnum) throw std::runtime_error("Invalid runtime ELF section");
            return file.read<Elf64_Shdr>(header.e_shoff + index * sizeof(Elf64_Shdr));
        };
        RuntimeLibrary library{header.e_machine, {}};
        for (size_t i = 0; i < header.e_shnum; ++i) {
            const auto definitions = section(i);
            if (definitions.sh_type != SHT_GNU_verdef) continue;
            if (!file.contains(definitions.sh_offset, definitions.sh_size)) return std::nullopt;
            const auto strings = section(definitions.sh_link);
            size_t offset = 0;
            while (offset < definitions.sh_size) {
                if (sizeof(Elf64_Verdef) > definitions.sh_size - offset) return std::nullopt;
                const auto definition = file.read<Elf64_Verdef>(definitions.sh_offset + offset);
                if (definition.vd_version != VER_DEF_CURRENT ||
                    definition.vd_aux < sizeof(Elf64_Verdef) ||
                    definition.vd_aux > definitions.sh_size - offset ||
                    sizeof(Elf64_Verdaux) > definitions.sh_size - offset - definition.vd_aux)
                    return std::nullopt;
                const auto auxiliary = file.read<Elf64_Verdaux>(definitions.sh_offset + offset + definition.vd_aux);
                const auto name = file.string(strings, auxiliary.vda_name);
                if (name.rfind("GLIBCXX_", 0) == 0 || name.rfind("CXXABI_", 0) == 0 || name.rfind("GCC_", 0) == 0)
                    library.versions.insert(name);
                if (!definition.vd_next) break;
                if (definition.vd_next > definitions.sh_size - offset) return std::nullopt;
                offset += definition.vd_next;
            }
        }
        if (!library.versions.empty()) return library;
    } catch (const std::runtime_error&) {
        // Unknown or damaged system libraries leave the bundled runtime available.
    }
    return std::nullopt;
}

bool covers_runtime_library(const std::filesystem::path& candidate, const std::filesystem::path& bundled) {
    const auto host = read_runtime_library(candidate);
    const auto fallback = read_runtime_library(bundled);
    return host && fallback && host->machine == fallback->machine &&
        std::includes(host->versions.begin(), host->versions.end(),
                      fallback->versions.begin(), fallback->versions.end());
}

std::vector<std::filesystem::path> system_runtime_directories() {
    std::vector<std::filesystem::path> directories;
#if defined(__x86_64__)
    directories = {"/usr/lib/x86_64-linux-gnu", "/lib/x86_64-linux-gnu"};
#elif defined(__aarch64__)
    directories = {"/usr/lib/aarch64-linux-gnu", "/lib/aarch64-linux-gnu"};
#endif
    for (const auto* path : {"/usr/lib64", "/lib64", "/usr/lib", "/lib"}) directories.emplace_back(path);
    return directories;
}

std::optional<std::string> select_runtime_libraries(
        const std::filesystem::path& root, const std::filesystem::path& executable,
        const std::vector<std::filesystem::path>& directories) {
    for (const auto& directory : directories) {
        const auto standard = directory / "libstdc++.so.6";
        const auto gcc = directory / "libgcc_s.so.1";
        const auto preload = gcc.string() + ":" + standard.string();
        if (preload.find_first_of(" \t\r\n") != std::string::npos) continue;
        if (covers_runtime_library(standard, root / "lib/libstdc++.so.6") &&
            covers_runtime_library(gcc, root / "lib/libgcc_s.so.1") &&
            probe_libraries(executable, preload, root)) return preload;
    }
    return std::nullopt;
}

bool PackagedRuntime::prepare_libraries(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], probe_argument) == 0) return true;
    const auto location = locate_root();
    if (!location) return false;
    const char* setting = std::getenv("R2R_CXX_RUNTIME");
    const std::string mode = setting && *setting ? setting : "auto";
    if (mode != "auto" && mode != "system" && mode != "bundled")
        throw std::runtime_error("R2R_CXX_RUNTIME must be auto, system or bundled");
    const char* explicit_preload = std::getenv("LD_PRELOAD");
    if (mode == "bundled" || (explicit_preload && *explicit_preload)) return false;
    std::error_code error;
    auto executable = std::filesystem::canonical("/proc/self/exe", error);
    if (error) executable = "/proc/self/exe";
    const bool daemon = executable.filename() == "r2r_daemon";
    const auto preload = select_runtime_libraries(*location, executable, system_runtime_directories());
    if (!preload) {
        if (mode == "system")
            throw std::runtime_error("No compatible system libstdc++/libgcc_s pair. "
                                     "Use R2R_CXX_RUNTIME=bundled or update the system C++ runtime.");
        if (daemon)
            std::cerr << "[runtime] Using bundled C++ libraries; no compatible system pair found.\n";
        return false;
    }
    // The loader has already mapped libstdc++; changing the environment needs an exec.
    if (::setenv("LD_PRELOAD", preload->c_str(), 1) != 0)
        throw std::runtime_error("Cannot select system C++ libraries");
    if (daemon)
        std::cerr << "[runtime] Using system C++ libraries: " << *preload << '\n';
    ::execv(executable.c_str(), argv);
    throw std::runtime_error("Cannot restart with system C++ libraries: " + std::string(std::strerror(errno)));
}

}  // namespace r2r::core
