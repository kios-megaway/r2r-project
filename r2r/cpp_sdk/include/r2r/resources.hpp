#pragma once
// Standalone C++17 resource SDK. No daemon, GPU framework or network dependency.
#include <nlohmann/json.hpp>
#include <algorithm>
#include <any>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <dlfcn.h>
#include <fstream>
#include <functional>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace r2r::resources {
using Json = nlohmann::json;
namespace fs = std::filesystem;
struct ResourceError : std::runtime_error { using std::runtime_error::runtime_error; };
struct ResourceConfigError : ResourceError { using ResourceError::ResourceError; };
struct ResourceIntegrityError : ResourceError { using ResourceError::ResourceError; };
struct ResourceLoadError : ResourceError { using ResourceError::ResourceError; };
struct ResourceCleanupError : ResourceError { using ResourceError::ResourceError; };
struct ResourceBusy : ResourceError { using ResourceError::ResourceError; };
struct ResourceClosed : ResourceError { using ResourceError::ResourceError; };
struct ResourceCancelled : ResourceError { using ResourceError::ResourceError; };

namespace detail {
// SHA-256, incremental so fingerprints do not copy large model files into memory.
class Sha256 {
    std::array<uint32_t,8> h_{{0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                             0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19}};
    std::array<uint8_t,64> buffer_{};
    uint64_t size_=0;
    size_t used_=0;
    static uint32_t rotate(uint32_t x, int n) { return (x>>n)|(x<<(32-n)); }
    void block(const uint8_t* input) {
        static constexpr uint32_t k[]={
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for(int i=0;i<16;++i) w[i]=(uint32_t(input[i*4])<<24)|(uint32_t(input[i*4+1])<<16)|
            (uint32_t(input[i*4+2])<<8)|uint32_t(input[i*4+3]);
        for(int i=16;i<64;++i) {
            auto s0=rotate(w[i-15],7)^rotate(w[i-15],18)^(w[i-15]>>3);
            auto s1=rotate(w[i-2],17)^rotate(w[i-2],19)^(w[i-2]>>10);
            w[i]=w[i-16]+s0+w[i-7]+s1;
        }
        auto a=h_[0],b=h_[1],c=h_[2],d=h_[3],e=h_[4],f=h_[5],g=h_[6],h=h_[7];
        for(int i=0;i<64;++i) {
            auto s1=rotate(e,6)^rotate(e,11)^rotate(e,25);
            auto t1=h+s1+((e&f)^(~e&g))+k[i]+w[i];
            auto s0=rotate(a,2)^rotate(a,13)^rotate(a,22);
            auto t2=s0+((a&b)^(a&c)^(b&c));
            h=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;
        }
        h_[0]+=a;h_[1]+=b;h_[2]+=c;h_[3]+=d;h_[4]+=e;h_[5]+=f;h_[6]+=g;h_[7]+=h;
    }
public:
    void update(const char* bytes, size_t size) {
        size_+=size;
        for(size_t i=0;i<size;++i) {
            buffer_[used_++]=static_cast<uint8_t>(bytes[i]);
            if(used_==64) { block(buffer_.data());used_=0; }
        }
    }
    std::string finish() {
        const auto bits=size_*8;
        buffer_[used_++]=0x80;
        if(used_>56) { while(used_<64) buffer_[used_++]=0;block(buffer_.data());used_=0; }
        while(used_<56) buffer_[used_++]=0;
        for(int i=7;i>=0;--i) buffer_[used_++]=static_cast<uint8_t>(bits>>(i*8));
        block(buffer_.data());
        std::ostringstream text;text<<std::hex<<std::setfill('0');
        for(auto word:h_) text<<std::setw(8)<<word;
        return text.str();
    }
};
inline std::string sha256(const std::string& text) { Sha256 hash;hash.update(text.data(),text.size());return hash.finish(); }
inline std::string text(const Json& data, const char* field) {
    if(!data.contains(field)||!data[field].is_string()) throw ResourceConfigError(std::string(field)+" must be a string");
    auto result=data[field].get<std::string>();
    if(result.empty()||result.size()>4096||result.find_first_not_of(" \t\r\n")==std::string::npos||
        std::any_of(result.begin(),result.end(),[](unsigned char c){return c<32||c==127;}))
        throw ResourceConfigError(std::string(field)+" must be non-empty and have no control characters");
    return result;
}
inline void finite(const Json& value) {
    if(value.is_number_float()&&!std::isfinite(value.get<double>())) throw ResourceConfigError("non-finite JSON value");
    if(value.is_structured()) for(const auto& child:value) finite(child);
}
inline fs::path relative(const std::string& value) {
    fs::path path(value);
    if(value.empty()||path=="."||path.is_absolute()||value.find('\\')!=std::string::npos)
        throw ResourceConfigError("resource path must be relative");
    for(const auto& part:path) if(part=="..") throw ResourceConfigError("resource path escapes root");
    return path.lexically_normal();
}
inline std::string digest(std::string value) {
    if(!std::regex_match(value,std::regex("[0-9a-fA-F]{64}"))) throw ResourceConfigError("invalid SHA-256 digest");
    std::transform(value.begin(),value.end(),value.begin(),[](unsigned char c){return std::tolower(c);});return value;
}
inline std::string scheme(const std::string& uri) {
    auto end=uri.find(':');
    if(end==std::string::npos||!std::regex_match(uri.substr(0,end),std::regex("[a-z][a-z0-9+.-]*")))
        throw ResourceConfigError("uri requires an explicit lowercase scheme");
    return uri.substr(0,end);
}
inline std::string encode_path(const std::string& path) {
    std::ostringstream text;text<<std::hex<<std::uppercase;
    for(unsigned char c:path) {
        if((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='/'||c=='-'||c=='_'||c=='.'||c=='~') text<<char(c);
        else text<<'%'<<std::setw(2)<<std::setfill('0')<<unsigned(c);
    }
    return text.str();
}
inline std::string decode(const std::string& value) {
    std::string result;
    for(size_t i=0;i<value.size();++i) {
        if(value[i]=='%') {
            if(i+2>=value.size()||!std::isxdigit(static_cast<unsigned char>(value[i+1]))||
               !std::isxdigit(static_cast<unsigned char>(value[i+2]))) throw ResourceConfigError("invalid URI escape");
            auto c=static_cast<char>(std::stoi(value.substr(i+1,2),nullptr,16));
            if(static_cast<unsigned char>(c)<32||c==127) throw ResourceConfigError("control character in URI path");
            result+=c;i+=2;
        } else result+=value[i];
    }
    return result;
}
}

namespace detail {
// Internal linkage keeps this anchor in the primitive's own shared object.
static const char package_anchor = 0;
}
static inline fs::path package_directory() {
    Dl_info info{};
    if(!::dladdr(&detail::package_anchor,&info)||!info.dli_fname)
        throw ResourceConfigError("cannot locate the primitive shared library");
    auto directory=fs::canonical(info.dli_fname).parent_path();
    while(!directory.empty()) {
        if(fs::is_regular_file(directory/"r2r_package.yaml")) return directory;
        auto parent=directory.parent_path();
        if(parent==directory) break;
        directory=parent;
    }
    throw ResourceConfigError("cannot locate r2r_package.yaml above the primitive shared library");
}

class ResourceSpec {
    Json data_;
public:
    static ResourceSpec from_reference(const std::string& reference) {
        if(!std::regex_match(reference,std::regex("resource://[0-9a-f]{64}")))
            throw ResourceConfigError("expected resource://<package SHA-256>");
        fs::path root;
        const auto* configured=std::getenv("R2R_RESOURCE_STORE");
        const auto* data=std::getenv("XDG_DATA_HOME");
        const auto* home=std::getenv("HOME");
        if(configured && *configured)root=configured;
        else if(data && *data)root=fs::path(data)/"r2r/resources";
        else if(home && *home)root=fs::path(home)/".local/share/r2r/resources";
        else throw ResourceConfigError("set R2R_RESOURCE_STORE or HOME");
        auto directory=fs::absolute(root)/reference.substr(11);
        if(fs::is_symlink(directory))throw ResourceConfigError("installed package must not be a symlink");
        Json record,document;
        try {
            std::ifstream metadata(directory/".r2r-installed.json"),descriptor(directory/"resource.json");
            record=Json::parse(metadata);document=Json::parse(descriptor);
        } catch(const std::exception& e) {throw ResourceConfigError(std::string("cannot read installed resource package: ")+e.what());}
        if(record.value("package_id",std::string())!=reference.substr(11) || record.value("descriptor",Json())!=document || !document.contains("sha256"))
            throw ResourceIntegrityError("installed resource descriptor was modified");
        return from_file(directory/"resource.json");
    }
    static ResourceSpec from_file(const fs::path& path) {
        std::ifstream input(path);
        if(!input) throw ResourceConfigError("cannot open resource descriptor: "+path.string());
        Json data;
        try {data=Json::parse(input);} catch(const std::exception& e) {throw ResourceConfigError(std::string("invalid resource descriptor: ")+e.what());}
        ResourceSpec spec(data);
        if(detail::scheme(spec.uri())=="bundle") {
            auto uri=spec.uri();
            if(uri.rfind("bundle://",0)!=0||uri.find_first_of("?#")!=std::string::npos)
                throw ResourceConfigError("bundle URI requires a relative path without query/fragment");
            try {
                auto root=fs::canonical(path).parent_path();
                auto payload=detail::relative(detail::decode(uri.substr(9)));
                auto cursor=root;
                for(const auto& part:payload) {
                    cursor/=part;
                    if(fs::is_symlink(cursor)) throw ResourceConfigError("bundle URI must not traverse symlinks");
                }
                auto target=fs::weakly_canonical(root/payload);
                auto relative=target.lexically_relative(root);
                if(relative.empty()||*relative.begin()=="..") throw ResourceConfigError("bundle resource escapes descriptor directory");
                data["uri"]="file://"+detail::encode_path(target.generic_string());
            } catch(const ResourceError&) {throw;}
            catch(const std::exception& e) {throw ResourceConfigError(std::string("cannot resolve bundle URI: ")+e.what());}
        }
        return ResourceSpec(std::move(data));
    }
    explicit ResourceSpec(Json data):data_(std::move(data)) {
        if(!data_.is_object()) throw ResourceConfigError("resource descriptor must be an object");
        const std::vector<std::string> allowed={"schema_version","id","kind","version","uri","loader","options","sha256","files","cost"};
        for(auto it=data_.begin();it!=data_.end();++it)
            if(std::find(allowed.begin(),allowed.end(),it.key())==allowed.end()) throw ResourceConfigError("unknown resource field: "+it.key());
        if(detail::text(data_,"schema_version")!="r2r.resource.v1") throw ResourceConfigError("schema_version must be r2r.resource.v1");
        for(auto field:{"id","version","uri","kind","loader"}) detail::text(data_,field);
        for(auto field:{"kind","loader"})
            if(!std::regex_match(data_[field].get<std::string>(),std::regex("[A-Za-z0-9][A-Za-z0-9_.-]{0,127}")))
                throw ResourceConfigError(std::string("invalid ")+field);
        detail::scheme(uri());
        if(!data_.contains("options")) data_["options"]=Json::object();
        if(!data_["options"].is_object()) throw ResourceConfigError("options must be an object");
        detail::finite(data_);
        if(!data_.contains("cost")) data_["cost"]=1;
        if(!data_["cost"].is_number_integer()||data_["cost"].get<int64_t>()<0||
           (data_["cost"].is_number_unsigned()&&data_["cost"].get<uint64_t>()>uint64_t(INT64_MAX))) throw ResourceConfigError("cost must be non-negative integer");
        if(data_.contains("sha256")) data_["sha256"]=detail::digest(detail::text(data_,"sha256"));
        if(!data_.contains("files")) data_["files"]=Json::object();
        if(!data_["files"].is_object()) throw ResourceConfigError("files must be an object");
        Json files=Json::object();
        for(auto it=data_["files"].begin();it!=data_["files"].end();++it) {
            auto path=detail::relative(it.key()).generic_string();
            if(files.contains(path)||!it.value().is_string()) throw ResourceConfigError("invalid files manifest");
            files[path]=detail::digest(it.value().get<std::string>());
        }
        data_["files"]=std::move(files);
    }
    const Json& document() const { return data_; }
    std::string id() const { return data_["id"].get<std::string>(); }
    std::string uri() const { return data_["uri"].get<std::string>(); }
    std::string loader() const { return data_["loader"].get<std::string>(); }
    const Json& options() const { return data_["options"]; }
    uint64_t cost() const { return data_["cost"].get<uint64_t>(); }
};
struct ResourceContext {
    fs::path package_dir;
    std::function<bool()> cancelled=[] {return false;};
    void check_cancelled() const { if(cancelled&&cancelled()) throw ResourceCancelled("resource operation cancelled"); }
};
struct ResolvedResource {
    ResourceSpec spec;
    std::string fingerprint;
    fs::path path;
    std::any data;
};
struct ResourceResolver {
    virtual ~ResourceResolver()=default;
    // Return stable source identity and loader input. Own live handles in loaders.
    virtual ResolvedResource resolve(const ResourceSpec&,const ResourceContext&)=0;
};
struct ResourceLoader {
    virtual ~ResourceLoader()=default;
    virtual std::string version() const {return "1";}
    // Clean partial allocations before throwing; successful return transfers ownership.
    virtual std::any load(const ResolvedResource&,const ResourceContext&)=0;
    virtual void unload(std::any&) {}
};
class FileResolver final : public ResourceResolver {
    static std::string hash(const fs::path& path,const ResourceContext& context) {
        const auto before=fs::last_write_time(path);const auto size=fs::file_size(path);
        std::ifstream stream(path,std::ios::binary);
        if(!stream) throw ResourceConfigError("cannot read resource: "+path.string());
        detail::Sha256 digest;
        std::array<char,65536> buffer;
        while(stream) {
            context.check_cancelled();stream.read(buffer.data(),buffer.size());
            digest.update(buffer.data(),static_cast<size_t>(stream.gcount()));
        }
        if(!stream.eof()) throw ResourceConfigError("resource read failed");
        if(before!=fs::last_write_time(path)||size!=fs::file_size(path)) throw ResourceIntegrityError("resource changed during hashing");
        return digest.finish();
    }
public:
    ResolvedResource resolve(const ResourceSpec& spec,const ResourceContext& context) override {
        context.check_cancelled();
        auto uri=spec.uri();fs::path path;
        if(uri.find_first_of("?#")!=std::string::npos) throw ResourceConfigError("file/package URI cannot have query or fragment");
        if(uri.rfind("package://",0)==0) {
            auto root=fs::weakly_canonical(context.package_dir);
            path=fs::weakly_canonical(root/detail::relative(detail::decode(uri.substr(10))));
            auto relative=path.lexically_relative(root);
            if(relative.empty()||*relative.begin()=="..") throw ResourceConfigError("package resource escapes package_dir");
        } else if(uri.rfind("file://",0)==0) {
            auto value=uri.substr(7);
            if(value.rfind("localhost/",0)==0) value=value.substr(9);
            path=detail::decode(value);
            if(!path.is_absolute()) throw ResourceConfigError("file URI must be absolute and local");
            path=fs::weakly_canonical(path);
        } else throw ResourceConfigError("unsupported file URI");
        std::string fingerprint;
        if(fs::is_regular_file(path)) {
            if(!spec.document()["files"].empty()) throw ResourceConfigError("files manifest requires directory");
            fingerprint=hash(path,context);
        } else if(fs::is_directory(path)) {
            std::map<std::string,std::string> manifest;
            for(const auto& child:fs::recursive_directory_iterator(path)) {
                context.check_cancelled();
                if(child.is_symlink()) throw ResourceConfigError("symlinks inside resource directories are unsupported");
                if(child.is_regular_file()) manifest[child.path().lexically_relative(path).generic_string()]=hash(child.path(),context);
                else if(!child.is_directory()) throw ResourceConfigError("non-regular file in resource directory");
            }
            for(auto it=spec.document()["files"].begin();it!=spec.document()["files"].end();++it)
                if(!manifest.count(it.key())||manifest.at(it.key())!=it.value().get<std::string>())
                    throw ResourceIntegrityError("file SHA-256 mismatch: "+it.key());
            Json entries=Json::array();
            for(const auto& pair:manifest) entries.push_back(Json::array({pair.first,pair.second}));
            fingerprint=detail::sha256(entries.dump());
        } else throw ResourceConfigError("resource is not a file or directory: "+path.string());
        if(spec.document().contains("sha256")&&spec.document()["sha256"].get<std::string>()!=fingerprint)
            throw ResourceIntegrityError("resource SHA-256 mismatch: "+spec.id());
        return {spec,fingerprint,path,{}};
    }
};
class BytesLoader : public ResourceLoader {
public:
    std::any load(const ResolvedResource& resource,const ResourceContext& context) override {
        if(!fs::is_regular_file(resource.path)) throw ResourceConfigError("bytes loader requires a file");
        std::ifstream stream(resource.path,std::ios::binary);
        if(!stream) throw ResourceConfigError("cannot read resource file");
        std::vector<uint8_t> value;
        std::array<char,65536> buffer;
        while(stream) {
            context.check_cancelled();stream.read(buffer.data(),buffer.size());
            value.insert(value.end(),buffer.data(),buffer.data()+stream.gcount());
        }
        if(!stream.eof()) throw ResourceLoadError("resource read failed");
        return value;
    }
};
class JsonLoader final : public BytesLoader {
public:
    std::any load(const ResolvedResource& resource,const ResourceContext& context) override {
        auto bytes=std::any_cast<std::vector<uint8_t>>(BytesLoader::load(resource,context));
        return Json::parse(bytes.begin(),bytes.end());
    }
};

namespace detail {
struct Entry {
    std::string key;
    ResolvedResource resource;
    std::shared_ptr<ResourceLoader> loader;
    std::any value;
    size_t refs=1;
    std::chrono::steady_clock::time_point used=std::chrono::steady_clock::now();
};
struct State {
    ResourceContext context;
    size_t max_entries;
    uint64_t budget;
    std::mutex mutex;
    std::condition_variable cv;
    std::map<std::string,std::shared_ptr<ResourceLoader>> loaders;
    std::map<std::string,std::shared_ptr<ResourceResolver>> resolvers;
    std::map<std::string,std::shared_ptr<Entry>> entries;
    bool closed=false,broken=false,transition=false;
    std::thread::id owner;
    void check() const {
        if(closed) throw ResourceClosed("resource manager is closed");
        if(broken) throw ResourceCleanupError("resource manager cannot admit resources after unload failure");
        context.check_cancelled();
    }
    void dispose(const std::vector<std::shared_ptr<Entry>>& values) {
        std::exception_ptr error;
        for(const auto& entry:values) try {entry->loader->unload(entry->value);entry->value.reset();}
            catch(...) {if(!error) error=std::current_exception();}
        if(error) {
            {std::lock_guard<std::mutex> lock(mutex);broken=true;}
            throw ResourceCleanupError("resource unload failed");
        }
    }
    void release(const std::shared_ptr<Entry>& entry) {
        bool dispose_now;
        {
            std::lock_guard<std::mutex> lock(mutex);
            --entry->refs;entry->used=std::chrono::steady_clock::now();
            dispose_now=closed&&entry->refs==0;
            if(dispose_now) entries.erase(entry->key);
        }
        cv.notify_all();
        if(dispose_now) dispose({entry});
    }
    void close() {
        std::vector<std::shared_ptr<Entry>> idle;
        {
            std::lock_guard<std::mutex> lock(mutex);closed=true;
            for(auto it=entries.begin();it!=entries.end();) {
                if(it->second->refs==0) {idle.push_back(it->second);it=entries.erase(it);}else ++it;
            }
        }
        cv.notify_all();dispose(idle);
    }
};
}
class ResourceLease {
    std::shared_ptr<detail::State> state_;
    std::shared_ptr<detail::Entry> entry_;
    ResourceLease(std::shared_ptr<detail::State> state,std::shared_ptr<detail::Entry> entry):state_(std::move(state)),entry_(std::move(entry)) {}
    friend class ResourceManager;
public:
    ResourceLease()=default;
    ResourceLease(const ResourceLease&)=delete;
    ResourceLease& operator=(const ResourceLease&)=delete;
    ResourceLease(ResourceLease&& other) noexcept:state_(std::move(other.state_)),entry_(std::move(other.entry_)) {}
    ResourceLease& operator=(ResourceLease&& other) noexcept {
        if(this!=&other) {try {close();}catch(...) {}state_=std::move(other.state_);entry_=std::move(other.entry_);}return *this;
    }
    // Destructors cannot throw. Call close() explicitly to observe unload errors;
    // otherwise State records the failure and rejects later adtask.
    ~ResourceLease() {try {close();}catch(...) {}}
    template<class T> T& value() const {
        if(!entry_) throw ResourceClosed("resource lease is closed");
        return std::any_cast<T&>(entry_->value);
    }
    std::string key() const {if(!entry_) throw ResourceClosed("resource lease is closed");return entry_->key;}
    std::string fingerprint() const {if(!entry_) throw ResourceClosed("resource lease is closed");return entry_->resource.fingerprint;}
    void close() {
        if(!entry_) return;
        auto state=std::move(state_);auto entry=std::move(entry_);state->release(entry);
    }
};
class ResourceManager {
    std::shared_ptr<detail::State> state_;
    struct Resolution {ResolvedResource resource;std::shared_ptr<ResourceLoader> loader;std::string key;};
    Resolution resolve(const ResourceSpec& spec,const ResourceContext& context) {
        std::shared_ptr<ResourceLoader> loader;std::shared_ptr<ResourceResolver> resolver;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);state_->check();
            auto l=state_->loaders.find(spec.loader());auto r=state_->resolvers.find(detail::scheme(spec.uri()));
            if(r==state_->resolvers.end()&&detail::scheme(spec.uri())=="bundle")
                throw ResourceConfigError("bundle:// requires ResourceSpec::from_file() to locate its descriptor directory");
            if(l==state_->loaders.end()||r==state_->resolvers.end()) throw ResourceConfigError("resource loader or resolver is not registered");
            loader=l->second;resolver=r->second;
        }
        context.check_cancelled();
        auto resource=[&] {
            try {return resolver->resolve(spec,context);}
            catch(const ResourceError&) {throw;}
            catch(const std::exception& e) {throw ResourceConfigError(std::string("resource resolution failed: ")+e.what());}
        }();
        if(resource.spec.document()!=spec.document()) throw ResourceConfigError("resolver returned invalid resource identity");
        detail::text(Json{{"fingerprint",resource.fingerprint}},"fingerprint");
        auto key=detail::sha256(Json{{"spec",spec.document()},{"fingerprint",resource.fingerprint},{"loader_version",loader->version()}}.dump());
        return {std::move(resource),loader,key};
    }
public:
    // budget=0 disables cost adtask. max_entries always limits loaded entries.
    explicit ResourceManager(fs::path package_dir,size_t max_entries=2,uint64_t budget=0,
                             std::function<bool()> cancelled=[] {return false;}):state_(std::make_shared<detail::State>()) {
        if(max_entries==0) throw ResourceConfigError("max_entries must be positive");
        state_->context={fs::absolute(package_dir),std::move(cancelled)};state_->max_entries=max_entries;state_->budget=budget;
        state_->loaders={{"bytes",std::make_shared<BytesLoader>()},{"json",std::make_shared<JsonLoader>()}};
        auto resolver=std::make_shared<FileResolver>();state_->resolvers={{"package",resolver},{"file",resolver}};
    }
    ResourceManager(const ResourceManager&)=delete;
    ResourceManager& operator=(const ResourceManager&)=delete;
    ~ResourceManager() {try {close();}catch(...) {}}
    void register_loader(const std::string& name,std::shared_ptr<ResourceLoader> loader) {
        if(!loader||!std::regex_match(name,std::regex("[A-Za-z0-9][A-Za-z0-9_.-]{0,127}"))||loader->version().empty())
            throw ResourceConfigError("invalid loader registration");
        detail::text(Json{{"version",loader->version()}},"version");
        std::lock_guard<std::mutex> lock(state_->mutex);state_->check();
        if(!state_->loaders.emplace(name,std::move(loader)).second) throw ResourceConfigError("loader already registered");
    }
    void register_resolver(const std::string& scheme,std::shared_ptr<ResourceResolver> resolver) {
        if(!resolver||!std::regex_match(scheme,std::regex("[a-z][a-z0-9+.-]*"))) throw ResourceConfigError("invalid resolver registration");
        std::lock_guard<std::mutex> lock(state_->mutex);state_->check();
        if(!state_->resolvers.emplace(scheme,std::move(resolver)).second) throw ResourceConfigError("resolver already registered");
    }
    ResourceLease acquire(const Json& document,std::function<bool()> cancelled={}) {return acquire(ResourceSpec(document),std::move(cancelled));}
    ResourceLease acquire(const ResourceSpec& spec,std::function<bool()> cancelled={}) {
        auto context=state_->context;
        if(cancelled) {
            auto original=context.cancelled;
            context.cancelled=[original,cancelled] {return (original&&original())||cancelled();};
        }
        auto resolved=resolve(spec,context);
        std::vector<std::shared_ptr<detail::Entry>> victims;
        {
            std::unique_lock<std::mutex> lock(state_->mutex);
            while(true) {
                state_->check();context.check_cancelled();
                auto found=state_->entries.find(resolved.key);
                if(found!=state_->entries.end()) {
                    ++found->second->refs;found->second->used=std::chrono::steady_clock::now();
                    return ResourceLease(state_,found->second);
                }
                if(state_->owner==std::this_thread::get_id()) throw ResourceConfigError("recursive acquisition on the same manager");
                if(!state_->transition) break;
                state_->cv.wait_for(lock,std::chrono::milliseconds(50));
            }
            if(state_->budget&&spec.cost()>state_->budget) throw ResourceBusy("resource exceeds budget");
            size_t count=state_->entries.size()+1;
            std::vector<std::shared_ptr<detail::Entry>> idle;
            for(const auto& pair:state_->entries) if(pair.second->refs==0) idle.push_back(pair.second);
            std::sort(idle.begin(),idle.end(),[](const auto& a,const auto& b){return a->used<b->used;});
            auto fits=[&] {
                if(count>state_->max_entries) return false;
                if(!state_->budget) return true;
                uint64_t available=state_->budget-spec.cost();
                for(const auto& pair:state_->entries) {
                    if(std::find(victims.begin(),victims.end(),pair.second)!=victims.end()) continue;
                    auto cost=pair.second->resource.spec.cost();
                    if(cost>available) return false;
                    available-=cost;
                }
                return true;
            };
            for(const auto& entry:idle) {
                if(fits()) break;
                victims.push_back(entry);--count;
            }
            if(!fits()) throw ResourceBusy("resource capacity is pinned");
            for(const auto& entry:victims) state_->entries.erase(entry->key);
            state_->transition=true;state_->owner=std::this_thread::get_id();
        }
        struct End {
            std::shared_ptr<detail::State> state;
            ~End() {std::lock_guard<std::mutex> lock(state->mutex);state->transition=false;state->owner={};state->cv.notify_all();}
        } end{state_};
        state_->dispose(victims);
        std::shared_ptr<detail::Entry> entry;
        try {
            context.check_cancelled();
            auto value=resolved.loader->load(resolved.resource,context);
            entry=std::make_shared<detail::Entry>(detail::Entry{resolved.key,resolved.resource,resolved.loader,std::move(value)});
            context.check_cancelled();
            if(resolve(spec,context).key!=resolved.key) throw ResourceIntegrityError("resource changed during loading");
            std::lock_guard<std::mutex> lock(state_->mutex);state_->check();
            state_->entries.emplace(entry->key,entry);
            return ResourceLease(state_,entry);
        } catch(...) {
            auto error=std::current_exception();
            if(entry) state_->dispose({entry});
            try {std::rethrow_exception(error);}
            catch(const ResourceError&) {throw;}
            catch(const std::exception& e) {throw ResourceLoadError(std::string("resource load failed: ")+e.what());}
        }
    }
    size_t clear_idle() {
        std::vector<std::shared_ptr<detail::Entry>> idle;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if(state_->transition) throw ResourceBusy("resource transition in progress");
            for(auto it=state_->entries.begin();it!=state_->entries.end();) {
                if(it->second->refs==0) {idle.push_back(it->second);it=state_->entries.erase(it);}else ++it;
            }
            state_->transition=true;state_->owner=std::this_thread::get_id();
        }
        try {state_->dispose(idle);}
        catch(...) {std::lock_guard<std::mutex> lock(state_->mutex);state_->transition=false;state_->owner={};state_->cv.notify_all();throw;}
        {std::lock_guard<std::mutex> lock(state_->mutex);state_->transition=false;state_->owner={};state_->cv.notify_all();}
        return idle.size();
    }
    Json snapshot() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        Json entries=Json::array();
        for(const auto& pair:state_->entries) entries.push_back({{"key",pair.first},{"id",pair.second->resource.spec.id()},
            {"fingerprint",pair.second->resource.fingerprint},{"refs",pair.second->refs},{"cost",pair.second->resource.spec.cost()}});
        return {{"closed",state_->closed},{"unload_failed",state_->broken},{"entries",entries},
            {"max_entries",state_->max_entries},{"budget",state_->budget},{"loading",state_->transition}};
    }
    void close() {state_->close();}
};
} // namespace r2r::resources
