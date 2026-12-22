#pragma once

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/fs.h>

namespace r2r::cli {
namespace fs = std::filesystem;

struct TempDirectory {
    fs::path path;
    explicit TempDirectory(const fs::path& parent = fs::temp_directory_path()) {
        auto pattern = (parent / ".r2r-stage-XXXXXX").string();
        if (!::mkdtemp(pattern.data())) throw std::system_error(errno, std::generic_category(), "create staging directory");
        path = pattern;
    }
    ~TempDirectory() { std::error_code ec; fs::remove_all(path, ec); }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
};

struct FileLock {
    int fd;
    explicit FileLock(const fs::path& path) : fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC)) {
        if (fd < 0) throw std::system_error(errno, std::generic_category(), "open lock file");
        while (::flock(fd, LOCK_EX) != 0) if (errno != EINTR) {
            ::close(fd); throw std::system_error(errno, std::generic_category(), "lock project");
        }
    }
    ~FileLock() { ::close(fd); }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
};

inline std::string read_text(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

inline void atomic_write(const fs::path& path, const std::string& content, bool overwrite = true) {
    auto parent = path.has_parent_path() ? path.parent_path() : fs::path(".");
    fs::create_directories(parent);
    TempDirectory stage(parent);
    auto pending = stage.path / "pending";
    const int fd = ::open(pending.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "create staged file");
    try {
        struct stat st{};
        if (::lstat(path.c_str(), &st) == 0) {
            if (!S_ISREG(st.st_mode)) throw std::runtime_error("refusing to replace non-regular file: " + path.string());
            if (::fchmod(fd, st.st_mode & 0777) != 0) throw std::system_error(errno, std::generic_category(), "preserve permissions");
        }
        size_t offset = 0;
        while (offset < content.size()) {
            auto written = ::write(fd, content.data() + offset, content.size() - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) throw std::system_error(errno, std::generic_category(), "write staged file");
            offset += static_cast<size_t>(written);
        }
        if (::fsync(fd) != 0) throw std::system_error(errno, std::generic_category(), "sync staged file");
    } catch (...) { ::close(fd); throw; }
    if (::close(fd) != 0) throw std::system_error(errno, std::generic_category(), "close staged file");
    if (overwrite) fs::rename(pending, path);
    else if (::link(pending.c_str(), path.c_str()) != 0)
        throw std::system_error(errno, std::generic_category(), "publish " + path.string());
}

inline void reject_tree_links(const fs::path& root) {
    if(fs::is_symlink(root))throw std::runtime_error("refusing package symlink: "+root.string());
    if(!fs::exists(root))return;
    if(!fs::is_directory(root))throw std::runtime_error("package is not a directory: "+root.string());
    for(const auto& item:fs::recursive_directory_iterator(root))
        if(item.is_symlink())throw std::runtime_error("package links are not supported: "+item.path().string());
}

inline void publish_directory(const fs::path& candidate,const fs::path& destination) {
    if(::syscall(SYS_renameat2,AT_FDCWD,candidate.c_str(),AT_FDCWD,destination.c_str(),RENAME_NOREPLACE)!=0)
        throw std::system_error(errno,std::generic_category(),"publish "+destination.string());
}

inline int run_process(std::vector<std::string> args, const fs::path& output, const fs::path& error) {
    if (args.empty()) throw std::invalid_argument("empty process argument list");
    const int out = ::open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out < 0) throw std::system_error(errno, std::generic_category(), "open process output");
    const int err = ::open(error.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (err < 0) { ::close(out); throw std::system_error(errno, std::generic_category(), "open process error output"); }
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    const auto pid = ::fork();
    if (pid == 0) {
        if (::dup2(out, STDOUT_FILENO) < 0 || ::dup2(err, STDERR_FILENO) < 0) ::_exit(126);
        ::close(out); ::close(err);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    ::close(out); ::close(err);
    if (pid < 0) throw std::system_error(errno, std::generic_category(), "start process");
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) throw std::system_error(errno, std::generic_category(), "wait for process");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
} // namespace r2r::cli
