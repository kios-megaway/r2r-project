#include "r2r/core/primitive_distribution.hpp"
#include "r2r/core/native_primitive.hpp"
#include "r2r/core/worker_pipe_codec.hpp"
#include "r2r/transport/stream_sha256.hpp"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <sys/utsname.h>
#include <sys/syscall.h>
#include <linux/fs.h>
#include <fcntl.h>
#include <unistd.h>

namespace r2r::core {
namespace fs = std::filesystem;
using Json = nlohmann::json;
namespace {
void require(bool condition, const std::string& message) {
    if(!condition)throw std::runtime_error(message);
}
std::string checksum(const std::vector<uint8_t>& bytes) {
    r2r::transport::StreamSha256 hash;
    hash.update(bytes.data(),bytes.size());
    auto result=hash.finalize();require(!result.empty(),"cannot hash primitive package");return result;
}
Json platform() {
    utsname host{};require(::uname(&host)==0,"cannot identify host platform");
    return {{"system",host.sysname},{"architecture",host.machine}};
}
std::string selected_reference(const std::string& reference, const Json& required) {
    require(reference.size()<=512, "primitive reference exceeds 512 bytes");
    const auto id=primitive_base_id(reference);
    require(validate_primitive_id(id).empty(),"invalid primitive reference");
    require(id.rfind("R2R.Control.",0)!=0 && id!="R2R.Core.TaskService","runtime primitives cannot be distributed");
    if(reference.find('@')!=std::string::npos) {
        require(primitive_reference(id,reference.substr(reference.find('@')+1))==reference,"invalid primitive version");
        return reference;
    }
    if(!required.is_null()) {
        require(required.is_object() && required.value("version",Json()).is_string(),"invalid primitive lock");
        return primitive_reference(id,required["version"]);
    }
    return reference;
}
void check_spec(const PrimitiveSpec& spec, const std::string& reference, const Json& required) {
    require(spec.spec_declared,"primitive has no complete declaration");
    require_valid_primitive_spec(spec.to_json());
    require(spec.id==primitive_base_id(reference),"primitive ID differs from request");
    if(reference.find('@')!=std::string::npos)
        require(primitive_reference(spec.id,spec.version)==reference,"primitive version differs from request");
    if(!required.is_null())validate_primitive_lock(spec,required);
}
bool ignored(const fs::path& path) {
    const auto name=path.filename().string();
    return name=="__pycache__" || name==".git" || name==".venv" || name=="venv" ||
           path.extension()==".pyc" || path.extension()==".pyo";
}
bool sensitive(const fs::path& path) {
    const auto name=path.filename().string();
    return name==".env" || name=="id_rsa" || name=="id_ed25519" ||
           (name.size()>=12 && name.substr(name.size()-12)==".tokens.json");
}
bool safe_relative(const std::string& value) {
    if(value.empty() || value.size()>1024 || value.find('\\')!=std::string::npos || value.find('\0')!=std::string::npos)return false;
    const fs::path path(value);
    if(path.is_absolute())return false;
    for(const auto& part:path)if(part==".." || part=="." || ignored(part) || sensitive(part))return false;
    return path.generic_string()==value;
}
struct Stage {
    fs::path path;
    explicit Stage(const fs::path& parent) {
        auto pattern=(parent/".r2r-distribute-XXXXXX").string();
        auto created=::mkdtemp(pattern.data());require(created,"cannot create primitive staging directory");path=created;
    }
    ~Stage(){std::error_code error;fs::remove_all(path,error);}
};
PrimitiveSpec probe_python(const std::string& reference,const fs::path& directory,const PoolEnvironment& env) {
    PythonWorkerProcess worker;
    require(worker.start(directory.string(),0,"","",0,0,"",env.python_worker_bin,env.venv_site,env.python_home),
            "cannot start target Python environment for primitive probe");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    auto expired=[&]{return std::chrono::steady_clock::now()>=deadline;};
    WorkerPipeMessage request,response;request.header={{"request","describe"},{"primitive_id",reference}};
    std::string error;
    const bool ok=write_pipe_message(worker.pipe_to_worker[1],request,&error,expired) &&
                  read_pipe_message(worker.pipe_from_worker[0],response,&error,expired);
    worker.stop();
    require(ok && response.header.value("success",false),"target primitive probe failed: "+
            (ok?response.header.value("message",std::string()):error));
    auto spec=PrimitiveSpec::from_json(response.header.at("data"));spec.spec_declared=true;return spec;
}
}

PrimitiveDistribution::PrimitiveDistribution(PrimitiveCatalog& catalog,Peers peers,Fetch fetch)
    :catalog_(catalog),peers_(std::move(peers)),fetch_(std::move(fetch)) {}

void PrimitiveDistribution::configure(PrimitiveDistributionOptions options) {
    require(options.max_bytes>0 && options.max_bytes<=256*1024*1024 && options.max_files>0 &&
            options.max_files<=4096 && options.max_peers>0 && options.max_peers<=8,"invalid primitive distribution limits");
    std::scoped_lock lock(install_mutex_,export_mutex_);options_=std::move(options);
}

ExecutionResult PrimitiveDistribution::export_package(const Json& request) {
    std::unique_lock<std::mutex> lock(export_mutex_,std::try_to_lock);
    if(!lock.owns_lock())return ExecutionResult::error("primitive export already in progress");
    try {
        require(options_.enabled,"primitive distribution is disabled on source");
        require(request.is_object() && request.dump().size()<=256*1024,"invalid primitive package request");
        const auto required=request.value("requires",Json());
        const auto reference=selected_reference(request.at("reference"),required);
        auto spec=catalog_.describe(reference);require(spec.has_value(),"requested primitive is not installed");
        check_spec(*spec,reference,required);
        fs::path source;std::string form,source_environment;
        auto entries=catalog_.list();
        std::stable_sort(entries.begin(),entries.end(),[&](const auto& a,const auto& b) {
            return a.reference==reference && b.reference!=reference;
        });
        for(const auto& entry:entries) {
            if(entry.spec.id!=spec->id || entry.spec.version!=spec->version)continue;
            if(!entry.script_path.empty() && entry.script_path.front()!='<') {
                source=entry.script_path;source_environment=entry.environment;
                if(source.filename()=="__init__.py"){source=source.parent_path();form="package";}
                else form="file";
                break;
            }
        }
        if(spec->lang=="cpp") {
            const auto packages=native_packages();
            auto package=packages.find(reference);
            if(package==packages.end())package=packages.find(spec->id);
            if(package!=packages.end() && package->second.spec.version==spec->version) {
                source=package->second.root;form="native";
            }
        }
        require(!source.empty(),"primitive has no portable source/package (built-in plugins are local)");
        require(!fs::is_symlink(source),"primitive source links cannot be distributed");
        auto out=ExecutionResult::ok("Primitive package",{{"schema_version","r2r.primitive-package.v1"},
            {"reference",primitive_reference(spec->id,spec->version)},{"spec",spec->to_json()},
            {"form",form},{"environment",source_environment},{"platform",platform()},{"files",Json::array()},{"binary",form=="native"}});
        size_t total=0;
        auto add_file=[&](const fs::path& path,const std::string& relative) {
            require(safe_relative(relative),"unsafe primitive package path: "+relative);
            require(fs::is_regular_file(fs::symlink_status(path)),"primitive package contains a link or special file");
            const auto size=fs::file_size(path);
            require(out.blobs.size()<options_.max_files && size<=options_.max_bytes-total,"primitive package exceeds limits");
            std::ifstream input(path,std::ios::binary);require(input.good(),"cannot read primitive package file");
            r2r::Blob blob;blob.name=std::to_string(out.blobs.size());blob.data.resize(size);
            input.read(reinterpret_cast<char*>(blob.data.data()),static_cast<std::streamsize>(size));
            require(static_cast<size_t>(input.gcount())==size && input.peek()==std::char_traits<char>::eof(),"primitive package changed while exporting");
            blob.checksum=checksum(blob.data);blob.mime_type="application/octet-stream";
            const auto executable = (fs::status(path).permissions() & fs::perms::owner_exec) != fs::perms::none;
            out.data["files"].push_back({{"path",relative},{"size",size},{"sha256",blob.checksum},{"executable",executable}});
            total+=size;out.blobs.push_back(std::move(blob));
            if(path.extension()==".so" || path.extension()==".pyd")out.data["binary"]=true;
        };
        if(form=="file")add_file(source,"primitive.py");
        else {
            std::vector<fs::path> files;size_t count=0;
            for(auto it=fs::recursive_directory_iterator(source);it!=fs::recursive_directory_iterator();++it) {
                require(++count<=options_.max_files*4,"primitive package has too many entries");
                if(ignored(it->path())){if(it->is_directory())it.disable_recursion_pending();continue;}
                require(!sensitive(it->path()),"primitive package contains credentials");
                auto status=it->symlink_status();
                require(fs::is_directory(status) || fs::is_regular_file(status),"primitive package contains a link or special file");
                if(fs::is_regular_file(status))files.push_back(it->path());
            }
            std::sort(files.begin(),files.end());
            for(const auto& file:files)add_file(file,file.lexically_relative(source).generic_string());
        }
        require(!out.blobs.empty(),"empty primitive package");out.data["total_bytes"]=total;return out;
    }catch(const std::exception& error){return ExecutionResult::error(error.what());}
}

ExecutionResult PrimitiveDistribution::install(const std::string& reference,const Json& required,const ExecutionResult& package) {
    const auto& metadata=package.data;
    require(metadata.is_object() && metadata.value("schema_version",std::string())=="r2r.primitive-package.v1","invalid primitive package format");
    require(metadata.dump().size()<=1024*1024,"primitive package metadata exceeds 1 MiB");
    require_valid_primitive_spec(metadata.at("spec"));
    auto spec=PrimitiveSpec::from_json(metadata["spec"]);spec.spec_declared=true;
    check_spec(spec,reference,required);
    require(metadata.at("reference")==primitive_reference(spec.id,spec.version),"package reference differs from declaration");
    const auto form=metadata.at("form").get<std::string>();
    require((spec.lang=="python" && (form=="file" || form=="package")) || (spec.lang=="cpp" && form=="native"),"unsupported primitive package backend");
    require(!metadata.value("binary",true) || metadata.at("platform")==platform(),"primitive binary platform differs from target");
    auto files=metadata.at("files");
    require(files.is_array() && !files.empty() && files.size()==package.blobs.size() && files.size()<=options_.max_files,"invalid primitive package file count");
    const auto target_environment=metadata.value("environment",spec.environment);
    if(spec.lang=="python" && !spec.environment.empty())
        require(spec.environment==target_environment,"primitive environment differs from package location");
    fs::path directory;PoolEnvironment environment;
    if(form=="native")directory=options_.cpp_directory;
    else for(const auto& scan:options_.python_directories)if(scan.name==target_environment){directory=scan.dir;break;}
    require(!directory.empty(),"required primitive environment is not configured on target: "+target_environment);
    for(const auto& env:options_.python_environments)if(env.name==target_environment)environment=env;
    require_robot_admission(spec.compatible, options_.robot);
    fs::create_directories(directory);
    auto module=spec.id;std::replace(module.begin(),module.end(),'.','_');
    const auto base=directory/module;
    const bool base_exists=fs::exists(base) || fs::exists(fs::path(base.string()+".py")) ||
        fs::is_symlink(base) || fs::is_symlink(fs::path(base.string()+".py")) || catalog_.contains(spec.id);
    if(base_exists)module+="@"+spec.version;
    const auto installed_reference=base_exists?primitive_reference(spec.id,spec.version):spec.id;
    const auto destination=directory/(module+(form=="file"?".py":""));
    require(!fs::exists(destination) && !fs::is_symlink(destination) && !catalog_.contains(installed_reference),"primitive installation already exists; automatic replacement is disabled");
    Stage stage(directory);auto root=stage.path/(module+(form=="file"?".py":""));
    std::set<std::string> paths;size_t total=0;
    for(size_t i=0;i<files.size();++i) {
        const auto relative=files[i].at("path").get<std::string>();const auto& blob=package.blobs[i];
        require(safe_relative(relative) && paths.insert(relative).second,"unsafe or duplicate primitive package path");
        require(blob.data.size()<=options_.max_bytes-total && files[i].at("size")==blob.data.size(),"primitive package exceeds byte limit or size differs");
        require(checksum(blob.data)==files[i].at("sha256"),"primitive package checksum mismatch");
        if(fs::path(relative).extension()==".so" || fs::path(relative).extension()==".pyd")
            require(metadata.at("platform")==platform(),"primitive binary platform differs from target");
        const auto target=form=="file"?root:root/relative;
        if(form=="file")require(files.size()==1 && relative=="primitive.py","invalid single-file primitive package");
        fs::create_directories(target.parent_path());
        std::ofstream output(target,std::ios::binary);require(output.good(),"cannot stage primitive package file");
        output.write(reinterpret_cast<const char*>(blob.data.data()),static_cast<std::streamsize>(blob.data.size()));
        output.close();require(output.good(),"cannot write primitive package file");total+=blob.data.size();
        fs::permissions(target,files[i].value("executable",false) ? fs::perms(0755) : fs::perms(0644));
    }
    require(metadata.at("total_bytes")==total,"primitive package total size differs");
    PrimitiveSpec actual;
    if(form=="native")actual=probe_native_package(read_native_package(root));
    else {
        if(form=="package")require(fs::is_regular_file(root/"__init__.py"),"Python package is missing __init__.py");
        actual=probe_python(installed_reference,stage.path,environment);
    }
    validate_primitive_lock(actual,{{"version",spec.version},{"contract",spec.to_json()}});
    // Atomic publication must preserve files installed concurrently by the CLI.
    require(::syscall(SYS_renameat2,AT_FDCWD,root.c_str(),AT_FDCWD,destination.c_str(),RENAME_NOREPLACE)==0,
            "cannot publish primitive package; destination may already exist");
    bool native_environment_added=false, native_package_added=false;
    std::string native_environment;
    try {
        CatalogEntry entry;entry.spec=actual;entry.reference=installed_reference;entry.resolved=true;
        if(form=="native") {
            auto native=read_native_package(destination);native.spec=actual;
            entry.environment=native.environment();
            native_environment=entry.environment;
            PythonProcessPool::instance().add_native_environment(entry.environment,destination.string());
            native_environment_added=true;
            add_native_package(native);
            native_package_added=true;
        } else {entry.environment=target_environment;entry.script_path=(form=="file"?destination:destination/"__init__.py").string();}
        catalog_.add_installed(entry);
    }catch(...){
        if(native_package_added)remove_native_package(installed_reference);
        if(native_environment_added)PythonProcessPool::instance().remove_native_environment(native_environment);
        std::error_code error;fs::remove_all(destination,error);throw;
    }
    return ExecutionResult::ok("Primitive installed",{{"reference",primitive_reference(spec.id,spec.version)},
        {"path",destination.string()},{"bytes",total},{"installed",true}});
}

ExecutionResult PrimitiveDistribution::ensure(const std::string& requested,const Json& required) {
    std::lock_guard<std::mutex> lock(install_mutex_);
    try {
        require(options_.enabled,"automatic primitive distribution is disabled");
        const auto reference=selected_reference(requested,required);
        if(auto spec=catalog_.describe(reference);spec && spec->spec_declared) {
            check_spec(*spec,reference,required);
            require_robot_admission(spec->compatible, options_.robot);
            return ExecutionResult::ok("Primitive already installed",{{"reference",primitive_reference(spec->id,spec->version)},{"installed",false}});
        }
        require(peers_ && fetch_,"primitive distribution transport is unavailable");
        auto peers=peers_();std::sort(peers.begin(),peers.end());peers.erase(std::unique(peers.begin(),peers.end()),peers.end());
        Json failures=Json::array();size_t attempts=0;
        for(const auto& peer:peers) {
            if(attempts++>=options_.max_peers)break;
            try {
                auto package=fetch_(peer,{{"reference",reference},{"requires",required},{"platform",platform()}});
                require(package.success,package.message);
                auto result=install(reference,required,package);result.data["source_node"]=peer;
                spdlog::info("[PrimitiveDistribution] Installed {} from {}",result.data["reference"].get<std::string>(),peer);
                return result;
            }catch(const std::exception& error){failures.push_back({{"node",peer},{"reason",error.what()}});}
        }
        auto result=ExecutionResult::error("No peer supplied a compatible primitive: "+reference);
        result.data={{"reference",reference},{"attempts",failures}};return result;
    }catch(const std::exception& error){return ExecutionResult::error(error.what());}
}
}
