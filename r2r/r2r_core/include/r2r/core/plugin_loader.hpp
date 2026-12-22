#pragma once
#include <r2r/core/primitive_factory.hpp>
#include <openssl/sha.h>
#include <dlfcn.h>
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
namespace r2r::core {
// Compatibility for old REGISTER_PRIMITIVE libraries. New SDK packages are
// probed and loaded exclusively in Native Workers.
class PluginLoader {
public:
    static void load_plugins(const std::vector<std::string>& paths) {
        static std::mutex mutex;
        static std::map<std::string,std::string> loaded;
        static std::vector<void*> handles;
        std::lock_guard<std::mutex> lock(mutex);
        std::map<std::string,std::string> requested;
        for(const auto& path:paths) {
            auto canonical=std::filesystem::canonical(path).string();
            std::ifstream input(canonical,std::ios::binary);
            if(!input) throw std::runtime_error("cannot read legacy plugin: "+canonical);
            SHA256_CTX ctx; SHA256_Init(&ctx); std::array<char,65536> buffer;
            while(input) { input.read(buffer.data(),buffer.size()); SHA256_Update(&ctx,buffer.data(),input.gcount()); }
            if(!input.eof()) throw std::runtime_error("cannot hash legacy plugin: "+canonical);
            unsigned char digest[SHA256_DIGEST_LENGTH]; SHA256_Final(digest,&ctx);
            requested[canonical]=std::string(reinterpret_cast<char*>(digest),sizeof(digest));
        }
        if(!loaded.empty()) {
            if(requested!=loaded) throw std::runtime_error("Legacy C++ libraries changed: restart daemon or migrate to Native Worker packages before switching projects");
            return;
        }
        for(const auto& item:requested) {
            auto before=PrimitiveFactory::instance().list_registered();
            auto* handle=::dlopen(item.first.c_str(),RTLD_NOW|RTLD_GLOBAL);
            if(!handle) throw std::runtime_error("cannot load legacy C++ plugin "+item.first+": "+::dlerror());
            handles.push_back(handle);
            loaded[item.first]=item.second;
            auto after=PrimitiveFactory::instance().list_registered();
            if(after==before) throw std::runtime_error("legacy library registered no new primitive: "+item.first);
        }
    }
};
}
