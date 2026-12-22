#pragma once
#include <cerrno>
#include <cstring>
#include <string>
#include <unistd.h>
#include <cstdio>

namespace r2r::transport {
// Temporary and destination files live in the same directory. link provides
// atomic no-clobber publication when another writer creates the destination.
inline bool commit_file(const std::string& temporary, const std::string& destination,
                        bool force, std::string& error) {
    if (force ? ::rename(temporary.c_str(), destination.c_str()) == 0
              : ::link(temporary.c_str(), destination.c_str()) == 0) {
        if (!force) ::unlink(temporary.c_str());
        return true;
    }
    error = std::strerror(errno);
    return false;
}
} // namespace r2r::transport
