#pragma once

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <system_error>

class TestTempDirectory {
public:
    TestTempDirectory() {
        auto name = (std::filesystem::temp_directory_path() / "r2r-test-XXXXXX").string();
        if (!::mkdtemp(name.data()))
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
        path = name;
    }
    TestTempDirectory(const TestTempDirectory&) = delete;
    TestTempDirectory& operator=(const TestTempDirectory&) = delete;
    ~TestTempDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    std::filesystem::path path;
};
