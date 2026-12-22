#pragma once

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <openssl/rand.h>

namespace r2r::core {
inline std::string local_token_path(const std::string& socket_path) {
    std::string base;
    if (const char* value = std::getenv("XDG_CONFIG_HOME"); value && *value) base = value;
    else if (const char* value = std::getenv("HOME"); value && *value) base = std::string(value) + "/.config";
    else base = "/tmp";
    std::string tag = socket_path;
    for (char& c : tag) if (c == '/' || c == '@' || c == ':' || c == '.') c = '_';
    return base + "/r2r/token_" + tag;
}

inline std::string read_local_token(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return {};
    struct stat info{};
    char buffer[4097];
    ssize_t count = -1;
    if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == ::geteuid() &&
        (info.st_mode & 077) == 0) count = ::read(fd, buffer, sizeof(buffer));
    ::close(fd);
    if (count <= 0 || count > 4096) return {};
    std::string token(buffer, static_cast<size_t>(count));
    const auto end = token.find_first_of("\r\n");
    if (end != std::string::npos) token.resize(end);
    return token;
}

inline std::string write_local_token(const std::string& path) {
    const auto directory = std::filesystem::path(path).parent_path();
    std::filesystem::create_directories(directory);
    struct stat info{};
    if (::lstat(directory.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
        info.st_uid != ::geteuid())
        throw std::runtime_error("local token directory must be owned by this user and protected from other writers");
    if (::chmod(directory.c_str(), 0700) != 0)
        throw std::runtime_error("cannot protect local token directory");
    unsigned char bytes[32];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) throw std::runtime_error("cannot generate local token");
    static const char hex[] = "0123456789abcdef";
    std::string token;
    for (auto value : bytes) { token += hex[value >> 4]; token += hex[value & 15]; }
    std::string pattern = path + ".XXXXXX";
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    int fd = ::mkstemp(temporary.data());
    if (fd < 0) throw std::runtime_error("cannot create local token file");
    bool ok = ::fchmod(fd, 0600) == 0;
    size_t offset = 0;
    while (ok && offset < token.size()) {
        auto count = ::write(fd, token.data() + offset, token.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { ok = false; break; }
        offset += static_cast<size_t>(count);
    }
    if (ok) ok = ::fsync(fd) == 0;
    if (::close(fd) != 0) ok = false;
    if (ok) ok = ::rename(temporary.data(), path.c_str()) == 0;
    if (!ok) {
        ::unlink(temporary.data());
        throw std::runtime_error("cannot publish local token file");
    }
    return token;
}
}  // namespace r2r::core
