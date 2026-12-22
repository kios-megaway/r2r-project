#include "cli_scaffold.hpp"
#include "cli_files.hpp"
#include "cli_project.hpp"
#include <r2r/core/native_primitive.hpp>
#include <r2r/core/config_loader.hpp>
#include <r2r/core/msg_types.hpp>
#include <set>
#include <yaml-cpp/yaml.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <regex>
#include <sys/wait.h>
#include <unistd.h>
namespace fs=std::filesystem;
namespace {
struct Temp {
    fs::path path;
    Temp() { std::string pattern=(fs::temp_directory_path()/"r2r-native-XXXXXX").string(); auto* p=::mkdtemp(pattern.data()); if(!p) throw std::runtime_error("cannot create temporary directory"); path=p; }
    ~Temp() { std::error_code error; fs::remove_all(path,error); }
};
int run(const std::vector<std::string>& args) {
    std::vector<char*> argv; for(auto& arg:args) argv.push_back(const_cast<char*>(arg.c_str())); argv.push_back(nullptr);
    auto pid=::fork(); if(pid<0) throw std::runtime_error("cannot start build tool");
    if(pid==0) { ::execvp(argv[0],argv.data()); ::_exit(127); }
    int status=0; while(::waitpid(pid,&status,0)<0) if(errno!=EINTR) throw std::runtime_error("cannot wait for build tool");
    return WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
}
std::string option(const std::vector<std::string>& args,const std::string& key,const std::string& fallback="") {
    for(size_t i=0;i<args.size();++i) if(args[i]==key) { if(i+1>=args.size()) throw std::runtime_error("missing value for "+key); return args[i+1]; }
    return fallback;
}
bool flag(const std::vector<std::string>& args,const std::string& key) { return std::find(args.begin(),args.end(),key)!=args.end(); }
void write(const fs::path& path,const std::string& text) { std::ofstream out(path); out<<text; if(!out) throw std::runtime_error("cannot write "+path.string()); }
bool cpp_package(const fs::path& path) {
    if(!fs::exists(path/"r2r_package.yaml")) return false;
    return YAML::LoadFile((path/"r2r_package.yaml").string())["lang"].as<std::string>("")=="cpp";
}
std::string module_name(std::string id) { std::replace(id.begin(),id.end(),'.','_'); return id; }
fs::path sdk_path(const std::vector<std::string>& args) {
    auto value=option(args,"--sdk"); if(!value.empty()) return fs::absolute(value);
    if(auto* env=std::getenv("R2R_CPP_SDK")) return fs::absolute(env);
    auto root=fs::path(r2r::core::native_worker_binary()).parent_path().parent_path();
    for(auto& candidate:std::vector<fs::path>{root/"sdk",root})
        if(fs::exists(candidate/"lib/cmake/R2RPrimitiveSDK/R2RPrimitiveSDKConfig.cmake")) return candidate;
    throw std::runtime_error("C++ SDK is missing; install the R2R developer SDK or pass --sdk PREFIX");
}
int build(const fs::path& source,const std::vector<std::string>& args) {
    auto package=r2r::core::read_native_package(source);
    auto dest=fs::absolute(option(args,"--build-dir",(source/"build").string()));
    auto cmake=option(args,"--cmake",std::getenv("R2R_CMAKE")?std::getenv("R2R_CMAKE"):(fs::exists("/usr/bin/cmake")?"/usr/bin/cmake":"cmake"));
    int status=run({cmake,"-S",package.root.string(),"-B",dest.string(),"-DCMAKE_PREFIX_PATH="+sdk_path(args).string(),"-DCMAKE_BUILD_TYPE=Release"});
    if(status) return status;
    status=run({cmake,"--build",dest.string(),"--parallel",option(args,"--jobs","2")}); if(status) return status;
    r2r::cli::reject_tree_links(source/"assets");
    r2r::cli::reject_tree_links(dest/"package/assets");
    fs::remove_all(dest/"package/assets");
    if(fs::exists(source/"assets")) fs::copy(source/"assets",dest/"package/assets",fs::copy_options::recursive);
    auto built=r2r::core::read_native_package(dest/"package");
    r2r::core::probe_native_package(built);
    // Publish local build artifacts without replacing developer sources or assets.
    r2r::cli::TempDirectory stage(source);
    const auto pending=stage.path/"lib", previous=stage.path/"previous";
    if(fs::is_symlink(source/"lib") || fs::is_symlink(source/"native-build.json"))throw std::runtime_error("refusing build artifact symlink");
    r2r::cli::reject_tree_links(source/"lib");
    if(fs::exists(source/"lib"))fs::copy(source/"lib",pending,fs::copy_options::recursive);
    else fs::create_directories(pending);
    fs::copy(dest/"package/lib",pending,fs::copy_options::recursive|fs::copy_options::overwrite_existing);
    for(const auto& entry:fs::recursive_directory_iterator(pending))if(entry.is_symlink())throw std::runtime_error("build artifact links are not supported");
    const bool existed=fs::exists(source/"lib");
    if(existed)fs::rename(source/"lib",previous);
    try {
        fs::rename(pending,source/"lib");
        r2r::cli::atomic_write(source/"native-build.json",r2r::cli::read_text(dest/"package/native-build.json"));
    } catch(...) {
        fs::remove_all(source/"lib");if(existed)fs::rename(previous,source/"lib");throw;
    }
    std::cout<<"Built and validated "<<built.spec.id<<": "<<(dest/"package")<<"\n"; return 0;
}
// Archive operations use Python's standard library, without third-party packages.
// Reject links and traversal before extracting any member into a private directory.
const char* inspect_code=R"PY(
import pathlib,sys,tarfile
archive,target=sys.argv[1:]
with tarfile.open(archive,'r:gz') as tar:
    for index,m in enumerate(tar):
        if index>=10000: raise ValueError('too many archive entries')
        p=pathlib.PurePosixPath(m.name)
        if len(p.parts)==2 and p.parts[1]=='r2r_package.yaml':
            if p.is_absolute() or '..' in p.parts or not m.isfile() or m.size>1024*1024: raise ValueError('invalid package manifest')
            with tar.extractfile(m) as src:
                pathlib.Path(target,'r2r_package.yaml').write_bytes(src.read())
            break
)PY";
const char* unpack_code=R"PY(
import pathlib,sys,tarfile
archive,target=sys.argv[1:]
sidecar=pathlib.Path(archive+'.sha256')
if sidecar.exists():
    import hashlib
    h=hashlib.sha256()
    with open(archive,'rb') as f:
        for chunk in iter(lambda:f.read(1048576),b''): h.update(chunk)
    if h.hexdigest()!=sidecar.read_text().split()[0]: raise ValueError('package checksum mismatch')
with tarfile.open(archive,'r:gz') as tar:
    members=tar.getmembers()
    if not members or len(members)>10000: raise ValueError('invalid archive member count')
    tops=set(); total=0
    for m in members:
        p=pathlib.PurePosixPath(m.name)
        if p.is_absolute() or '..' in p.parts or not p.parts or '\\' in m.name: raise ValueError('unsafe archive path')
        tops.add(p.parts[0]); total+=m.size
        if not (m.isfile() or m.isdir()) or m.size<0 or total>2*1024**3: raise ValueError('unsupported archive entry or size')
    if len(tops)!=1 or not next(iter(tops)).startswith('R2R_'): raise ValueError('expected a single R2R_ package')
    for m in members:
        path=pathlib.Path(target).joinpath(*pathlib.PurePosixPath(m.name).parts)
        if m.isdir(): path.mkdir(parents=True,exist_ok=True)
        else:
            path.parent.mkdir(parents=True,exist_ok=True)
            with tar.extractfile(m) as src, path.open('wb') as dst:
                import shutil; shutil.copyfileobj(src,dst)
            path.chmod(m.mode & 0o755)
)PY";
}
namespace r2r::scaffold {
int write_cpp_primitive(const PrimitiveDraft& draft, const std::string& directory, bool force) {
    auto d=draft;
    if(auto error=prepare_primitive_identity(d);!error.empty())throw std::invalid_argument(error);
    if(!d.environment.empty())throw std::invalid_argument("C++ primitives cannot select a Python environment");
    const auto errors=validate_draft(d);
    if(!errors.empty())throw std::invalid_argument(errors.front());
    auto spec=primitive_manifest(d,"cpp");
    const bool handler=d.kind=="handler" || d.task_service || !d.operation_protocol.empty() ||
        (d.kind!="execute" && !d.resident && (d.interface_spec.contains("request_schema") || (d.inputs.empty() && d.outputs.empty() && d.waits.empty() && d.emits.empty())));
    r2r::core::require_valid_primitive_spec(spec);
    if(directory.empty())throw std::invalid_argument("cannot resolve C++ primitive directory; use --dir or --config");
    fs::create_directories(directory);
    const auto destination=fs::path(directory)/id_to_module(d.id);
    if(fs::is_symlink(destination))throw std::runtime_error("refusing package symlink");
    if(fs::exists(destination) && !force)throw std::runtime_error("package already exists: "+destination.string());
    r2r::cli::TempDirectory staging(directory);
    const auto candidate=staging.path/id_to_module(d.id);
    r2r::cli::reject_tree_links(destination);
    if(fs::exists(destination))fs::copy(destination,candidate,fs::copy_options::recursive);
    else fs::create_directories(candidate);
    for(const auto& entry:fs::recursive_directory_iterator(candidate))
        if(entry.is_symlink())throw std::runtime_error("package links are not supported");
    if(fs::exists(destination/"r2r_package.yaml")) {
        const auto original=r2r::core::read_native_package(destination).manifest;
        for(const auto* key:{"assets","dependencies","extensions","execution","resumption"})
            if(original.contains(key) && !spec.contains(key))spec[key]=original[key];
    }
    std::string yaml="id: "+d.id+"\n";
    for(const auto& field:spec.items())if(field.key()!="id")yaml+=field.key()+": "+field.value().dump()+"\n";
    write(candidate/"r2r_package.yaml",yaml);
    write(candidate/"CMakeLists.txt","cmake_minimum_required(VERSION 3.16)\nproject(Primitive LANGUAGES CXX)\nfind_package(R2RPrimitiveSDK CONFIG REQUIRED)\nr2r_add_primitive(Primitive SOURCES primitive.cpp MANIFEST r2r_package.yaml)\n");
    std::string source="#include <r2r/primitive.hpp>\n";
    if(d.kind=="model-arbiter")throw std::invalid_argument("C++ model adapter is not provided; use --kind arbiter with a custom model client");
    if(d.kind=="arbiter") {
        source+="#include <r2r/arbitration.hpp>\n\nclass Handler final : public r2r::Primitive {\npublic:\n";
        source+="    r2r::Json arbitrate(const r2r::Json& event, const r2r::Json& context) override {\n";
        source+="        // TODO: select an allowed intent from context and return a v2 draft.\n";
        source+="        throw std::runtime_error(\"implement arbitration policy\");\n    }\n};\n\nR2R_EXPORT_PRIMITIVE(Handler)\n";
    } else if(handler) {
        source+="\nclass Handler final : public r2r::Primitive {\npublic:\n";
        if(d.task_service)source+="    void setup() override {\n        // TODO: load resources using config[\"weights\"]. READY follows successful setup.\n    }\n";
        source+="    r2r::Result serve(const r2r::Json& request, r2r::InvocationContext& ctx) override {\n";
        source+="        if (ctx.cancelled()) return ctx.result(r2r::Json::object(), false, \"Cancelled\");\n";
        if(d.task_service)source+="        // request_schema validates this request before serve().\n";
        source+="        // TODO: perform business work and return its result.\n        throw std::runtime_error(\"implement request handler\");\n    }\n";
        if(d.task_service)source+="    void teardown() override {\n        // TODO: release resources, including after partial initialization.\n    }\n";
        source+="};\n\nR2R_EXPORT_PRIMITIVE(Handler)\n";
    } else if(d.resident) {
        source+="#include <chrono>\n#include <thread>\n\nr2r::Json execute(r2r::Context& ctx) {\n";
        source+="    while (!ctx.cancelled()) {\n        // TODO: read/process/publish data with bounded I/O timeouts.\n        std::this_thread::sleep_for(std::chrono::milliseconds(100));\n    }\n    return r2r::Json::object();\n}\n\nR2R_PRIMITIVE(execute)\n";
    } else {
        source+="\nr2r::Json execute(r2r::Context& ctx) {\n    // TODO: implement port/signal processing before returning a business result.\n    throw std::runtime_error(\"implement primitive execution\");\n}\n\nR2R_PRIMITIVE(execute)\n";
    }
    write(candidate/"primitive.cpp",source);
    write(candidate/"README.md","# "+d.id+"\n\nBuild with `r2r build .`, the local source package is then ready for project load/reload. Distribute the binary package from `build/package`.\n\nThe template reports unimplemented work as a failure. Continuous `--resident` templates use cooperative cancellation. `--operation` uses a request handler; the runtime manages its request loop, READY and teardown.\n\nUse `ctx.read` / `ctx.write` for typed streams, `ctx.cancelled()` during long-running work, and `setup` / `teardown` for request-service resources. Python named environments do not apply to C++ packages.\n\nCreate embedded resources with `r2r new resource NAME --source PATH --loader NAME --package-dir .`.\n");
    r2r::core::read_native_package(candidate);
    const bool existed=fs::exists(destination);
    if(existed && !force)throw std::runtime_error("package already exists: "+destination.string());
    const auto backup=staging.path/"previous";
    if(existed)fs::rename(destination,backup);
    bool published=false;
    try {
        r2r::cli::publish_directory(candidate,destination);published=true;
        r2r::project::register_generated_primitive(destination.string(),d.id,"cpp");
    } catch(...) {
        if(published)fs::remove_all(destination);if(existed)fs::rename(backup,destination);throw;
    }
    std::cout<<"Primitive ID: "<<d.id<<"\nCreated "<<destination<<"\nNext: r2r build "<<destination<<"\n";
    return 0;
}
} // namespace r2r::scaffold

std::optional<int> try_native_command(const std::vector<std::string>& args) {
    if(args.empty()) return std::nullopt;
    try {
        if(args[0]=="build") {
            if(args.size()<2 || flag(args,"--help")) {std::cout<<"r2r build PACKAGE [--sdk PREFIX] [--build-dir DIR] [--jobs N] [--cmake FILE]\n";return args.size()<2?2:0;}
            return build(fs::absolute(args[1]),args);
        }
        if(args[0]=="pack" && args.size()>1 && cpp_package(args[1])) {
            auto source=fs::absolute(args[1]); auto package=r2r::core::read_native_package(source);
            if(!fs::exists(package.library) || fs::exists(source/"CMakeLists.txt")) {
                auto built=fs::path(option(args,"--build-dir",(source/"build").string()))/"package";
                if(!fs::exists(built/"lib/primitive.so")) throw std::runtime_error("run r2r build "+source.string()+" before pack");
                package=r2r::core::read_native_package(built);
                // Stale source manifests must never silently label old code as a new version.
                if(package.manifest!=r2r::core::read_native_package(source).manifest) throw std::runtime_error("package manifest changed; rebuild before pack");
            }
            r2r::core::probe_native_package(package);
            Temp temp; auto name=module_name(package.spec.id); auto dest=temp.path/name;
            fs::copy(package.root,dest,fs::copy_options::recursive);
            for(const auto& item:fs::recursive_directory_iterator(dest)) if(item.is_symlink()) throw std::runtime_error("package links are not supported");
            auto out=fs::absolute(option(args,"--out",name+"@"+package.spec.version+".tar.gz"));
            int status=run({"tar","-czf",out.string(),"-C",temp.path.string(),name}); if(status)return status;
            // Match the Python package CLI checksum sidecar without shell interpolation.
            auto python=r2r::scaffold::find_python();
            status=run({python,"-c","import hashlib,pathlib,sys;p=pathlib.Path(sys.argv[1]);h=hashlib.sha256();f=p.open('rb');[h.update(b) for b in iter(lambda:f.read(1048576),b'')];p.with_name(p.name+'.sha256').write_text(h.hexdigest()+'  '+p.name+'\\n')",out.string()});
            std::cout<<"Packed "<<out<<"\n"; return status;
        }
        if(args[0]=="install" && args.size()>1 && args[1].rfind("-",0)!=0) {
            if(fs::path(args[1]).extension()==".py") return std::nullopt;
            Temp temp; auto python=r2r::scaffold::find_python();
            int status=run({python,"-c",inspect_code,fs::absolute(args[1]).string(),temp.path.string()});
            if(status) return status;
            if(!cpp_package(temp.path)) return std::nullopt;
            fs::remove(temp.path/"r2r_package.yaml");
            status=run({python,"-c",unpack_code,fs::absolute(args[1]).string(),temp.path.string()});
            if(status) return status;
            auto root=fs::directory_iterator(temp.path)->path();
            if(!cpp_package(root)) return std::nullopt;
            auto package=r2r::core::read_native_package(root); r2r::core::probe_native_package(package);
            auto dir=option(args,"--dir");
            if(dir.empty() && !option(args,"--config").empty()) dir=r2r::core::RuntimeConfig::load(option(args,"--config")).extensions.cpp_primitive_dir;
            if(dir.empty()) dir="primitives/cpp";
            fs::create_directories(dir); auto destination=fs::absolute(fs::path(dir)/module_name(package.spec.id));
            (void)r2r::core::primitive_reference(package.spec.id,package.spec.version);
            if(fs::exists(fs::path(destination.string()+"@"+package.spec.version)) ||
               (fs::exists(destination/"r2r_package.yaml") && r2r::core::read_native_package(destination).spec.version!=package.spec.version))
                destination += "@"+package.spec.version;
            if(fs::exists(destination) && !flag(args,"--force")) throw std::runtime_error("package exists; use --force: "+destination.string());
            // Stage and validate before moving the existing installation out of the way.
            auto staged=fs::path(dir)/(".r2r-stage-"+std::to_string(::getpid()));
            auto backup=fs::path(dir)/(".r2r-backup-"+std::to_string(::getpid()));
            if(fs::exists(staged)||fs::exists(backup)) throw std::runtime_error("installation staging directory exists");
            try {
                fs::copy(root,staged,fs::copy_options::recursive);
                if(fs::exists(destination)) fs::rename(destination,backup);
                try { fs::rename(staged,destination); } catch(...) { if(fs::exists(backup)) fs::rename(backup,destination); throw; }
                fs::remove_all(backup);
            } catch(...) { fs::remove_all(staged); throw; }
            std::cout<<"Installed "<<package.spec.id<<" into "<<destination<<"\nReload the project to activate the new package. Add its capability to the node manifest if needed.\n"; return 0;
        }
    } catch(const std::exception& e) { std::cerr<<"C++ primitive: "<<e.what()<<"\n"; return 1; }
    return std::nullopt;
}
