#include "r2r/core/resource_store.hpp"
#include "r2r/resources.hpp"
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>

namespace r2r::core {
namespace fs = std::filesystem;
using json = nlohmann::json;
namespace {
json read_json(const fs::path& path) {
    if(!fs::is_regular_file(path) || fs::is_symlink(path) || fs::file_size(path)>65536)
        throw ResourceStoreError("INVALID_PACKAGE", "missing or oversized package metadata");
    std::ifstream file(path); return json::parse(file);
}
void write_json(const fs::path& path, const json& value) {
    std::ofstream file(path); file << value.dump(2); file.close();
    if(!file)throw ResourceStoreError("IO_ERROR", "cannot write package metadata");
}
void check_id(const std::string& id) {
    if(!std::regex_match(id,std::regex("[0-9a-f]{64}")))
        throw ResourceStoreError("INVALID_ARGUMENT", "package_id must be a lowercase SHA-256 digest");
}
struct StoreLock {
    int fd;
    explicit StoreLock(const fs::path& root) {
        fs::create_directories(root);
        fd=::open((root/".lock").c_str(),O_CREAT|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600);
        if(fd<0)throw ResourceStoreError("IO_ERROR","cannot open resource store lock");
        if(::flock(fd,LOCK_EX|LOCK_NB)!=0) {::close(fd);throw ResourceStoreError("STORE_BUSY","another import is in progress");}
    }
    ~StoreLock(){::flock(fd,LOCK_UN);::close(fd);}
};
}
fs::path ResourceStore::default_root() {
    if(const auto* path=std::getenv("R2R_RESOURCE_STORE"))if(*path)return fs::absolute(path);
    if(const auto* path=std::getenv("XDG_DATA_HOME"))if(*path)return fs::absolute(fs::path(path)/"r2r/resources");
    if(const auto* path=std::getenv("HOME"))if(*path)return fs::path(path)/".local/share/r2r/resources";
    throw ResourceStoreError("STORE_UNAVAILABLE","set R2R_RESOURCE_STORE or HOME");
}
ResourceStore::ResourceStore(fs::path root):root_(fs::absolute(root.empty()?default_root():root)){}
json ResourceStore::get(const std::string& id) const {
    check_id(id);
    const auto dir=root_/id;
    if(!fs::is_directory(dir) || fs::is_symlink(dir))throw ResourceStoreError("RESOURCE_NOT_FOUND","resource package not installed on this node");
    auto record=read_json(dir/".r2r-installed.json");
    if(record.at("package_id")!=id)throw ResourceStoreError("INVALID_PACKAGE","package metadata identity mismatch");
    record["reference"]="resource://"+id;
    return record;
}
json ResourceStore::list(size_t offset,size_t limit) const {
    if(limit<1 || limit>100)throw ResourceStoreError("INVALID_ARGUMENT","limit must be between 1 and 100");
    std::vector<std::string> ids;
    if(fs::exists(root_))for(const auto& entry:fs::directory_iterator(root_))
        if(entry.is_directory() && !entry.is_symlink() && std::regex_match(entry.path().filename().string(),std::regex("[0-9a-f]{64}")))
            ids.push_back(entry.path().filename().string());
    std::sort(ids.begin(),ids.end());
    auto items=json::array();
    for(size_t i=std::min(offset,ids.size());i<ids.size() && i-offset<limit;++i)items.push_back(get(ids[i]));
    return {{"items",items},{"total",ids.size()},{"offset",offset},{"limit",limit}};
}
json ResourceStore::import_package(const fs::path& source,const std::string& request_id,const std::function<bool()>& cancelled) {
    if(!std::regex_match(request_id,std::regex("[A-Za-z0-9_-]{1,128}")))
        throw ResourceStoreError("INVALID_ARGUMENT","resource_import requires request_id (1..128 ASCII letters/digits/_/-)");
    StoreLock guard(root_);
    auto input=fs::absolute(source).lexically_normal();
    if(!fs::is_directory(input) || fs::is_symlink(input))throw ResourceStoreError("INVALID_PACKAGE","source must be a resource package directory containing resource.json");
    // Reject symlinked ancestors, too; source must be a concrete local snapshot.
    for(auto cursor=input;!cursor.empty() && cursor!=cursor.root_path();cursor=cursor.parent_path())
        if(fs::is_symlink(cursor))throw ResourceStoreError("INVALID_PACKAGE","source must not traverse symlinks");
    if(input==root_ || root_.lexically_relative(input).string().rfind("..",0)!=0)
        throw ResourceStoreError("INVALID_PACKAGE","source cannot contain the resource store");
    static std::atomic<unsigned long> sequence{0};
    auto stage=root_/(".import-"+std::to_string(::getpid())+"-"+std::to_string(++sequence));
    fs::create_directory(stage);
    try {
        auto check=[&]{if(cancelled && cancelled())throw ResourceStoreError("CANCELLED","resource import cancelled");};
        size_t count=0;uintmax_t bytes=0;
        for(const auto& entry:fs::recursive_directory_iterator(input)) {
            check();
            if(++count>10000)throw ResourceStoreError("INVALID_PACKAGE","package exceeds 10000 entries");
            auto relative=entry.path().lexically_relative(input);
            if(relative==".r2r-installed.json")throw ResourceStoreError("INVALID_PACKAGE","reserved package metadata filename");
            if(entry.is_symlink())throw ResourceStoreError("INVALID_PACKAGE","package contains symlink");
            if(entry.is_directory()){fs::create_directories(stage/relative);continue;}
            if(!entry.is_regular_file())throw ResourceStoreError("INVALID_PACKAGE","package contains non-regular file");
            bytes+=entry.file_size();
            if(bytes>(uintmax_t(1)<<40))throw ResourceStoreError("INVALID_PACKAGE","package exceeds 1 TiB");
            fs::create_directories((stage/relative).parent_path());
            // Bounded streaming copy; do not read model weights into JSON or memory.
            std::ifstream src(entry.path(),std::ios::binary);std::ofstream dst(stage/relative,std::ios::binary);
            std::array<char,1024*1024> buffer;
            while(src){check();src.read(buffer.data(),buffer.size());dst.write(buffer.data(),src.gcount());}
            dst.close();
            if(!src.eof() || !dst)throw ResourceStoreError("IO_ERROR","failed to snapshot resource package");
        }
        check();
        if(fs::file_size(stage/"resource.json")>16384)throw ResourceStoreError("INVALID_PACKAGE","resource.json exceeds 16 KiB");
        auto document=read_json(stage/"resource.json");
        resources::ResourceSpec declared(document);
        if(declared.uri().rfind("bundle://",0)!=0)
            throw ResourceStoreError("INVALID_PACKAGE","importable packages require bundle:// URI; external references must be bundled first");
        resources::FileResolver resolver;
        auto resolved=resolver.resolve(resources::ResourceSpec::from_file(stage/"resource.json"),{stage,cancelled});
        auto installed_document=declared.document();
        installed_document["sha256"]=resolved.fingerprint;
        write_json(stage/"resource.json",installed_document);
        // Hash the entire installed package, including descriptor/options and extra files.
        auto identity=resolver.resolve(resources::ResourceSpec({{"schema_version","r2r.resource.v1"},{"id","package"},
            {"kind","package"},{"version","1"},{"uri","file://"+resources::detail::encode_path(stage.generic_string())},{"loader","bytes"}}),{stage,cancelled});
        const auto id=identity.fingerprint;
        const auto receipts=root_/".requests";fs::create_directories(receipts);
        const auto receipt=receipts/(request_id+".json");
        json signature={{"source",input.string()},{"package_id",id}};
        if(fs::exists(receipt)) {
            if(read_json(receipt)!=signature)throw ResourceStoreError("REQUEST_ID_CONFLICT","request_id was used for different source or content");
            auto result=get(id);result["already_exists"]=true;fs::remove_all(stage);return result;
        }
        if(std::distance(fs::directory_iterator(receipts),fs::directory_iterator{})>=4096)
            throw ResourceStoreError("HISTORY_FULL","resource import receipt limit reached");
        const bool existed=fs::exists(root_/id);
        if(!existed) {
            write_json(stage/".r2r-installed.json",{{"schema_version","r2r.resource.package.v1"},{"package_id",id},
                {"descriptor",installed_document},{"fingerprint",resolved.fingerprint},{"size_bytes",bytes}});
            fs::rename(stage,root_/id);
        } else fs::remove_all(stage);
        auto temporary=receipts/(request_id+".tmp");write_json(temporary,signature);fs::rename(temporary,receipt);
        auto result=get(id);result["already_exists"]=existed;return result;
    } catch(...) {fs::remove_all(stage);throw;}
}
}
