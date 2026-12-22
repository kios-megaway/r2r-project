#pragma once
#include <r2r/core/primitive_spec.hpp>
#include <filesystem>
#include <map>
#include <string>

namespace r2r::core {
inline constexpr const char* kNativeEnvironment = "@native:";
struct NativePackage {
    PrimitiveSpec spec;
    std::filesystem::path root, library;
    nlohmann::json manifest;
    std::string reference;
    std::string environment() const { return std::string(kNativeEnvironment)+(reference.empty()?spec.id:reference); }
};
NativePackage read_native_package(const std::filesystem::path& root);
std::map<std::string, NativePackage> discover_native_packages(const std::string& directory);
std::string native_worker_binary();
PrimitiveSpec probe_native_package(const NativePackage& package);
// Published only after all package probes succeed; no plugin code is loaded in daemon.
void add_native_package(const NativePackage& package);
void remove_native_package(const std::string& reference);
void set_native_packages(std::map<std::string, NativePackage> packages);
std::map<std::string, NativePackage> native_packages();
void native_worker_main_loop(int in_fd, int out_fd, const std::string& directory, int worker_id);
}
