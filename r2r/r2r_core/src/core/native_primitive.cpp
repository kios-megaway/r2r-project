#include <r2r/core/native_primitive.hpp>
#include <r2r/core/python_process_pool.hpp>
#include <r2r/core/worker_pipe_codec.hpp>
#include <yaml-cpp/yaml.h>
#include <chrono>
#include <fstream>
#include <mutex>
#include <sys/utsname.h>
#include <unistd.h>
namespace fs=std::filesystem;
namespace r2r::core {
namespace {
std::mutex packages_mutex;
std::map<std::string,NativePackage> packages_;
nlohmann::json yaml_json(const YAML::Node& node) {
    if(!node || node.IsNull()) return nullptr;
    if(node.IsMap()) { auto j=nlohmann::json::object(); for(auto kv:node) j[kv.first.as<std::string>()]=yaml_json(kv.second); return j; }
    if(node.IsSequence()) { auto j=nlohmann::json::array(); for(auto v:node) j.push_back(yaml_json(v)); return j; }
    auto text=node.Scalar();
    if(node.Tag()=="!") return text;
    try { return nlohmann::json::parse(text); } catch(...) { return text; }
}
}
NativePackage read_native_package(const fs::path& root) {
    NativePackage p; p.root=fs::canonical(root);
    p.manifest=yaml_json(YAML::LoadFile((p.root/"r2r_package.yaml").string()));
    if(!p.manifest.is_object() || p.manifest.value("lang","")!="cpp") throw std::runtime_error("not a C++ primitive package: "+root.string());
    require_valid_primitive_spec(p.manifest);
    auto id=p.manifest.at("id").get<std::string>();
    if(id=="R2R.Core.TaskService") throw std::runtime_error("reserved runtime primitive id");
    if(p.manifest.contains("environment") && !p.manifest["environment"].get<std::string>().empty()) throw std::runtime_error("C++ packages cannot select a Python environment");
    auto spec=p.manifest; spec["spec_declared"]=true; spec["lang"]="cpp";
    p.spec=PrimitiveSpec::from_json(spec); p.spec.spec_declared=true;
    p.reference = p.spec.id;
    const auto filename=p.root.filename().string();
    if (const auto at=filename.find('@'); at!=std::string::npos) {
        if (filename.substr(at+1)!=p.spec.version) throw std::runtime_error("package directory version differs from declaration");
        p.reference=primitive_reference(p.spec.id,p.spec.version);
    }
    p.library=p.root/"lib/primitive.so";
    return p;
}
std::map<std::string,NativePackage> discover_native_packages(const std::string& directory) {
    std::map<std::string,NativePackage> result;
    if(directory.empty() || !fs::exists(directory)) return result;
    auto add=[&](const fs::path& path) {
        auto node=YAML::LoadFile((path/"r2r_package.yaml").string());
        if(node["lang"].as<std::string>("")!="cpp") return;
        auto package=read_native_package(path);
        if(!fs::is_regular_file(package.library)) throw std::runtime_error("C++ package is not built: "+path.string()+" (run r2r build, install its binary package)");
        if(!result.emplace(package.reference,package).second) throw std::runtime_error("duplicate C++ primitive id: "+package.spec.id);
    };
    if(fs::exists(fs::path(directory)/"r2r_package.yaml")) add(directory);
    else for(const auto& item:fs::directory_iterator(directory))
        if(item.is_directory() && item.path().filename().string().rfind("R2R_",0)==0 && fs::exists(item.path()/"r2r_package.yaml")) add(item.path());
    return result;
}
std::string native_worker_binary() {
    char path[4096]; auto n=::readlink("/proc/self/exe",path,sizeof(path)-1);
    if(n<=0) throw std::runtime_error("cannot locate native worker");
    path[n]=0; return (fs::path(path).parent_path()/"r2r_native_worker").string();
}
PrimitiveSpec probe_native_package(const NativePackage& p) {
    nlohmann::json build;
    std::ifstream input(p.root/"native-build.json");
    if(!input || !(input>>build)) throw std::runtime_error("missing native-build.json: "+p.root.string());
    utsname host{}; ::uname(&host);
    if(build.value("sdk_abi",0)!=1 || build.value("id","")!=p.spec.id || build.value("system","")!="Linux" || build.value("architecture","")!=host.machine)
        throw std::runtime_error("incompatible C++ primitive build metadata: "+p.spec.id);
    PythonWorkerProcess worker;
    if(!worker.start(p.root.string(),0,"","",0,0,"",native_worker_binary()))
        throw std::runtime_error("cannot start C++ package probe: "+p.spec.id);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    auto expired=[&]{return std::chrono::steady_clock::now()>=deadline;};
    WorkerPipeMessage request,response; request.header={{"request","describe"},{"primitive_id",p.spec.id}};
    std::string error;
    bool ok=write_pipe_message(worker.pipe_to_worker[1],request,&error,expired) && read_pipe_message(worker.pipe_from_worker[0],response,&error,expired);
    worker.stop();
    if(!ok || !response.header.value("success",false))
        throw std::runtime_error("C++ primitive probe failed ["+p.spec.id+"] "+p.library.string()+": "+(ok?response.header.value("message",""):error));
    return PrimitiveSpec::from_json(response.header.at("data"));
}
void add_native_package(const NativePackage& package) {
    std::lock_guard<std::mutex> lock(packages_mutex);
    if(!packages_.emplace(package.reference,package).second)throw std::runtime_error("native package already registered: "+package.reference);
}
void remove_native_package(const std::string& reference) {
    std::lock_guard<std::mutex> lock(packages_mutex);packages_.erase(reference);
}
void set_native_packages(std::map<std::string,NativePackage> packages) { std::lock_guard<std::mutex> lock(packages_mutex); packages_=std::move(packages); }
std::map<std::string,NativePackage> native_packages() { std::lock_guard<std::mutex> lock(packages_mutex); return packages_; }
}
