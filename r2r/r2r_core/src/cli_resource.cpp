/** Offline resource scaffolding shared by one-shot CLI and the REPL.
 * Sources are snapshotted and hashed before replacing a version. Embedded
 * packages register assets without reserializing unrelated YAML metadata.
 */
#include "cli_scaffold.hpp"
#include "cli_project.hpp"
#include <openssl/evp.h>
#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <set>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>
#include <unistd.h>

namespace fs=std::filesystem;
namespace {
std::string sha256(const fs::path& path) {
    std::ifstream input(path,std::ios::binary);
    if(!input) throw std::runtime_error("cannot read source file: "+path.string());
    EVP_MD_CTX* context=EVP_MD_CTX_new();
    if(!context) throw std::runtime_error("cannot allocate SHA-256 context");
    struct Guard { EVP_MD_CTX* value; ~Guard(){EVP_MD_CTX_free(value);} } guard{context};
    if(EVP_DigestInit_ex(context,EVP_sha256(),nullptr)!=1) throw std::runtime_error("SHA-256 initialization failed");
    std::array<char,1024*1024> buffer{};
    while(input) {
        input.read(buffer.data(),buffer.size());
        const auto size=static_cast<size_t>(input.gcount());
        if(size&&EVP_DigestUpdate(context,buffer.data(),size)!=1) throw std::runtime_error("SHA-256 update failed");
    }
    if(!input.eof()) throw std::runtime_error("failed reading source file: "+path.string());
    unsigned char digest[EVP_MAX_MD_SIZE];unsigned int size=0;
    if(EVP_DigestFinal_ex(context,digest,&size)!=1) throw std::runtime_error("SHA-256 finalization failed");
    std::ostringstream out;out<<std::hex<<std::setfill('0');
    for(unsigned int i=0;i<size;++i) out<<std::setw(2)<<static_cast<unsigned>(digest[i]);
    return out.str();
}
void copy_source(const fs::path& source,const fs::path& destination) {
    std::error_code error;
    if(fs::is_symlink(source,error)) throw std::runtime_error("source symlinks are not supported: "+source.string());
    if(fs::is_regular_file(source,error)) {
        fs::create_directories(destination.parent_path());
        const auto before=sha256(source);
        fs::copy_file(source,destination,fs::copy_options::overwrite_existing);
        if(before!=sha256(destination)||before!=sha256(source)) throw std::runtime_error("source changed during copy: "+source.string());
        return;
    }
    if(!fs::is_directory(source,error)) throw std::runtime_error("--source must be a regular file or directory");
    for(const auto& entry:fs::recursive_directory_iterator(source)) {
        if(entry.is_symlink()) throw std::runtime_error("source tree contains a symlink: "+entry.path().string());
        auto relative=entry.path().lexically_relative(source);
        if(entry.is_directory()) fs::create_directories(destination/relative);
        else if(entry.is_regular_file()) {
            copy_source(entry.path(),destination/relative);
        } else throw std::runtime_error("source tree contains a non-regular entry: "+entry.path().string());
    }
}
std::vector<std::pair<std::string,std::string>> file_manifest(const fs::path& root) {
    std::vector<std::pair<std::string,std::string>> result;
    for(const auto& entry:fs::recursive_directory_iterator(root)) {
        if(entry.is_symlink()||(!entry.is_directory()&&!entry.is_regular_file()))
            throw std::runtime_error("resource files must be regular files: "+entry.path().string());
        if(entry.is_regular_file()) {
            auto relative=entry.path().lexically_relative(root).generic_string();
            if(relative.find('\\')!=std::string::npos||std::any_of(relative.begin(),relative.end(),[](unsigned char c){return c<32||c==127;}))
                throw std::runtime_error("source filenames must not contain backslashes or control characters");
            result.emplace_back(relative,sha256(entry.path()));
        }
    }
    std::sort(result.begin(),result.end());return result;
}
std::string asset_manifest(const fs::path& package,const std::vector<std::string>& added,const std::string& prefix) {
    YAML::Node root=YAML::LoadFile((package/"r2r_package.yaml").string());
    YAML::Node assets(YAML::NodeType::Sequence);
    std::set<std::string> known;
    if(root["assets"]&&!root["assets"].IsSequence()) throw std::runtime_error("r2r_package.yaml assets must be a sequence");
    if(root["assets"]) for(const auto& asset:root["assets"]) {
        auto value=asset.as<std::string>();
        if(value.rfind(prefix,0)!=0&&known.insert(value).second) assets.push_back(value);
    }
    for(const auto& asset:added) if(known.insert(asset).second) assets.push_back(asset);
    // Replace only the assets block. Re-emitting the whole manifest can turn
    // quoted metadata such as version: "1" into numeric values for Native SDK.
    if(root.Style()==YAML::EmitterStyle::Flow) throw std::runtime_error("r2r_package.yaml must use a block mapping");
    YAML::Emitter emitter;emitter<<YAML::BeginMap<<YAML::Key<<"assets"<<YAML::Value<<assets<<YAML::EndMap;
    if(!emitter.good()) throw std::runtime_error("cannot serialize package asset manifest");
    std::ifstream input(package/"r2r_package.yaml",std::ios::binary);
    std::string original((std::istreambuf_iterator<char>(input)),{});
    std::vector<size_t> lines{0};
    for(size_t index=0;index<original.size();++index) if(original[index]=='\n') lines.push_back(index+1);
    size_t start=original.size(),end=original.size();
    int assets_line=-1;
    for(auto entry:root) if(entry.first.as<std::string>()=="assets") assets_line=entry.first.Mark().line;
    if(assets_line>=0) {
        start=lines.at(static_cast<size_t>(assets_line));
        for(auto entry:root) if(entry.first.Mark().line>assets_line)
            end=std::min(end,lines.at(static_cast<size_t>(entry.first.Mark().line)));
    }
    std::string result=original.substr(0,start);
    if(!result.empty()&&result.back()!='\n') result+='\n';
    result+=std::string(emitter.c_str())+"\n"+original.substr(end);
    // Reject removing an assets anchor referenced elsewhere before changing files.
    YAML::Load(result);
    return result;
}
void write_file(const fs::path& path,const std::string& text) {
    std::ofstream output(path,std::ios::binary|std::ios::trunc);output<<text;output.close();
    if(!output) throw std::runtime_error("cannot write "+path.string());
}
bool within(const fs::path& path,const fs::path& root) {
    auto relative=path.lexically_relative(root);
    return !relative.empty()&&*relative.begin()!="..";
}
std::string uri_path(const std::string& path) {
    std::ostringstream result;result<<std::uppercase<<std::hex;
    for(unsigned char c:path) {
        if((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='/'||c=='-'||c=='_'||c=='.'||c=='~') result<<char(c);
        else result<<'%'<<std::setw(2)<<std::setfill('0')<<unsigned(c);
    }
    return result.str();
}
void help() {
    std::cout<<"Usage: r2r new resource [NAME] [options]\n\n"
        <<"Create a versioned resource package with resource.json and README.md.\n"
        <<"Omit NAME in a terminal, or pass --wizard, for the visual wizard.\n"
        <<"Standalone bundle:// resources can be reused by different primitives.\n\n"
        <<"Options:\n"
        <<"  --kind NAME             Resource type (default: data)\n"
        <<"  --version VERSION       Resource version (default: 1.0.0)\n"
        <<"  --loader NAME           Registered loader (default: json for template, bytes for file; required for directory)\n"
        <<"  --source PATH           Copy a file or directory and calculate file SHA-256 values\n"
        <<"  --package-dir PATH      Embed in a Python/C++ primitive package and register assets\n"
        <<"  --dir PATH              Standalone resource root (default: resources)\n"
        <<"  --option KEY=JSON       Loader option; repeat for device, dtype, etc.\n"
        <<"  --cost INTEGER          Estimated admission cost (default: 1)\n"
        <<"  --force                 Replace this exact generated resource directory\n"
        <<"  --wizard                Open visual wizard with supplied values prefilled\n\n"
        <<"Example: r2r new resource grasp-policy --kind policy --version 2 --loader vla-policy --source ./model --dir resources\n";
}
}
namespace r2r::scaffold {
namespace {
void check_resource(const ResourceDraft& d) {
    auto name=d.name,kind=d.kind,version=d.version,loader=d.loader,source=d.source;
    auto package_dir=d.package_dir,root=d.root;
    auto cost=d.cost;
    if(name.empty()) throw std::invalid_argument("resource name is required");
    if(!d.options.is_object()) throw std::invalid_argument("loader options must be a JSON object");
    for(const auto& item:d.options.items()) if(!std::regex_match(item.key(),std::regex("[A-Za-z_][A-Za-z0-9_]*")))
        throw std::invalid_argument("loader option keys must be ASCII identifiers");
    if(!source.empty()&&!fs::exists(source)) throw std::invalid_argument("source does not exist");
    const bool source_file=!source.empty()&&fs::is_regular_file(fs::path(source));
    if(loader.empty()) {
        if(source.empty()) loader="json";
        else if(source_file) loader="bytes";
        else throw std::invalid_argument("directory sources require --loader NAME registered by the primitive");
    }
    const std::regex valid_name("[A-Za-z0-9][A-Za-z0-9_.-]{0,127}");
    for(const auto& pair:std::vector<std::pair<std::string,std::string>>{{"name",name},{"kind",kind},{"loader",loader},{"version",version}})
        if(!std::regex_match(pair.second,valid_name)) throw std::invalid_argument(pair.first+" must match [A-Za-z0-9][A-Za-z0-9_.-]{0,127}");
    if(!source.empty()&&!source_file&&(loader=="json"||loader=="bytes"))
        throw std::invalid_argument("json/bytes loaders require a file source; register a custom loader for a directory");
    if(d.root.empty()&&package_dir.empty()) throw std::invalid_argument("resource output root is required");
    if(cost>INT64_MAX) throw std::invalid_argument("--cost must not exceed 2^63-1");
    // dump rejects invalid UTF-8 and keeps CLI/TUI option values serializable.
    d.options.dump();
}
}
std::string validate_resource_draft(const ResourceDraft& d) {
    try {check_resource(d);return "";} catch(const std::exception& e) {return e.what();}
}
std::string resource_destination(const ResourceDraft& d) {
    return (d.package_dir.empty()?fs::path(d.root)/d.name/d.version:
        fs::path(d.package_dir)/"assets/resources"/d.name/d.version).lexically_normal().string();
}
std::string write_resource(const ResourceDraft& d) {
    check_resource(d);
    auto name=d.name,kind=d.kind,version=d.version,loader=d.loader,source=d.source;
    auto package_dir=d.package_dir,root=d.root;
    auto cost=d.cost;
    const auto& options=d.options;
    const bool force=d.force;
    const bool source_file=!source.empty()&&fs::is_regular_file(source);
    if(loader.empty()) loader=source.empty()?"json":"bytes";
    fs::path package,destination;
    const bool embedded=!package_dir.empty();
    std::string relative_base;
    if(embedded) {
        package=fs::canonical(package_dir);
        auto manifest=package/"r2r_package.yaml";
        if(fs::is_symlink(manifest)||!fs::is_regular_file(manifest)) throw std::runtime_error("--package-dir requires a regular r2r_package.yaml");
        auto yaml=YAML::LoadFile(manifest.string());
        if(!yaml.IsMap()||!yaml["id"]||(!fs::is_regular_file(package/"__init__.py")&&yaml["lang"].as<std::string>("")!="cpp"))
            throw std::runtime_error("--package-dir must be a Python/C++ primitive package");
        if(yaml["assets"]&&!yaml["assets"].IsSequence()) throw std::runtime_error("r2r_package.yaml assets must be a sequence");
        relative_base="assets/resources/"+name+"/"+version;
        destination=package/relative_base;
    } else destination=fs::absolute(root)/name/version;
    destination=destination.lexically_normal();
    // Reject redirected output ancestors before creating or replacing anything.
    for(auto ancestor=destination;!ancestor.empty();) {
        if(fs::is_symlink(ancestor)) throw std::runtime_error("destination symlinks are not supported: "+ancestor.string());
        auto parent=ancestor.parent_path();if(parent==ancestor) break;ancestor=parent;
    }
    const bool existed=fs::exists(destination);
    if(existed) {
        if(!force) throw std::runtime_error("destination exists; pass --force to replace: "+destination.string());
        std::ifstream old_input(destination/"resource.json");nlohmann::json old;
        if(!old_input||!(old_input>>old)||old.value("schema_version","")!="r2r.resource.v1"||old.value("id","")!=name||old.value("version","")!=version)
            throw std::runtime_error("--force only replaces a resource directory with matching id/version");
    }
    if(!source.empty()) {
        auto source_path=fs::absolute(source).lexically_normal();
        if(fs::is_symlink(source_path)) throw std::runtime_error("source symlinks are not supported");
        if(fs::is_directory(source_path)&&within(fs::weakly_canonical(destination),fs::canonical(source_path)))
            throw std::runtime_error("destination must not be inside --source");
    }
    // Stage in a private sibling so failures preserve an existing resource.
    fs::create_directories(destination.parent_path());
    auto pattern=(destination.parent_path()/".r2r-resource-XXXXXX").string();
    std::vector<char> temp(pattern.begin(),pattern.end());temp.push_back(0);
    if(!::mkdtemp(temp.data())) throw std::runtime_error("cannot create resource staging directory");
    fs::path staging(temp.data());
    struct StageGuard {fs::path path;~StageGuard(){std::error_code ec;fs::remove_all(path,ec);}} stage_guard{staging};
    const auto content=staging/"new";
    fs::create_directories(content/"files");
    std::string payload="files";
    if(source.empty()) {payload+="/config.json";write_file(content/payload,"{}\n");}
    else if(source_file) {
        payload+="/"+fs::path(source).filename().string();
        copy_source(fs::absolute(source),content/payload);
    } else copy_source(fs::absolute(source),content/payload);
    auto files=file_manifest(content/"files");
    if(files.empty()) throw std::runtime_error("resource source is empty");
    auto uri=std::string(embedded?"package://":"bundle://")+uri_path((embedded?relative_base+"/":"")+payload);
    nlohmann::json descriptor={{"schema_version","r2r.resource.v1"},{"id",name},{"kind",kind},
        {"version",version},{"uri",uri},{"loader",loader},{"options",options},{"cost",cost}};
    if(source.empty()||source_file) descriptor["sha256"]=files.front().second;
    else {
        descriptor["files"]=nlohmann::json::object();
        for(const auto& file:files) descriptor["files"][file.first]=file.second;
    }
    write_file(content/"resource.json",descriptor.dump(2)+"\n");
    const auto descriptor_relative=embedded?relative_base+"/resource.json":"resource.json";
    std::string python=embedded
        ? "spec = ResourceSpec.from_file(self.asset_path("+nlohmann::json(descriptor_relative).dump()+"))\nwith self.resources.acquire(spec) as lease:\n    value = lease.value\n"
        : "resource_dir = Path(\"/absolute/path/to/"+name+"/"+version+"\")\nspec = ResourceSpec.from_file(resource_dir / \"resource.json\")\n# The same spec can be acquired by multiple primitives.\nwith ResourceManager(resource_dir) as manager:\n    # Register the custom loader here when required.\n    with manager.acquire(spec) as lease:\n        value = lease.value\n";
    std::string cpp=embedded
        ? "auto root = rr::package_directory();\nauto spec = rr::ResourceSpec::from_file(root / "+nlohmann::json(descriptor_relative).dump()+");\nrr::ResourceManager manager(root);\n// Register the custom loader when required.\nauto lease = manager.acquire(spec);\n"
        : "std::filesystem::path root = \"/absolute/path/to/"+name+"/"+version+"\";\nauto spec = rr::ResourceSpec::from_file(root / \"resource.json\");\nrr::ResourceManager manager(root);\n// Register the custom loader when required.\nauto lease = manager.acquire(spec);\n";
    const std::string readme="# Resource "+name+"@"+version+"\n\n"
        +"Kind: `"+kind+"`  \nLoader: `"+loader+"`  \nURI: `"+uri+"`  \nEstimated cost: `"+std::to_string(cost)+"`\n\n"
        +"Payload is under `files/`. `resource.json` pins file contents with SHA-256. Regenerate from the updated source into a new version before publishing. Built-in loaders: json (JSON file), bytes (binary file). Directory/model/device loaders must be implemented and registered in consuming primitive code. No code is imported from this package.\n\n"
        +"## Python\n\n```python\nfrom pathlib import Path\nfrom r2r.resources import ResourceSpec, ResourceManager\n\n"+python+"```\n\n"
        +"Create `self.resources` once in primitive init() via `self.create_resource_manager()` for embedded resources. Standalone bundle:// URIs are resolved relative to resource.json by ResourceSpec.from_file(); any primitive manager can acquire the resulting spec. package:// URIs still resolve relative to the primitive package.\n\n"
        +"## C++\n\n```cpp\n#include <r2r/resources.hpp>\nnamespace rr = r2r::resources;\n\n"+cpp+"// Use lease.value<T>() while the lease is alive.\n```\n\n"
        +"Keep the manager on the primitive instance to cache across calls. Close leases and managers at the end of their lifetimes. See `docs/developer-guide/primitives/resources.md`.\n\n"
        +(embedded?"Rebuild C++ packages after adding/changing assets, then use r2r pack/install.\n":"Distribute this entire directory with your deployment artifact. r2r pack/install operate on primitive packages. Different primitives can call ResourceSpec.from_file() on this same resource.json and acquire it using their own managers. Files are reused; loaded backend instances remain local to each manager.\n");
    write_file(content/"README.md",readme);
    if(embedded) {
        std::vector<std::string> assets={relative_base+"/resource.json",relative_base+"/README.md"};
        for(const auto& file:files) assets.push_back(relative_base+"/files/"+file.first);
        write_file(staging/"manifest.new",asset_manifest(package,assets,relative_base+"/"));
    }
    bool replaced=false,installed=false;
    try {
        if(existed) {fs::rename(destination,staging/"old");replaced=true;}
        else if(fs::exists(destination)) throw std::runtime_error("destination appeared during generation");
        fs::rename(content,destination);installed=true;
        if(embedded) fs::rename(staging/"manifest.new",package/"r2r_package.yaml");
    } catch(...) {
        if(installed) fs::remove_all(destination);
        if(replaced) fs::rename(staging/"old",destination);
        throw;
    }
    return destination.string();
}
int run_new_resource(const std::vector<std::string>& args) {
    ResourceDraft d;
    bool dir_set=false,wizard=false;
    try {
        for(size_t i=0;i<args.size();++i) {
            const auto& arg=args[i];
            auto value=[&](const char* option) -> std::string {
                if(i+1>=args.size()) throw std::invalid_argument(std::string(option)+" requires a value");
                auto next=args[++i];
                if(next.empty()) throw std::invalid_argument(std::string(option)+" requires a non-empty value");
                return next;
            };
            if(arg=="--help"||arg=="-h") {help();return 0;}
            if(arg=="--kind") d.kind=value("--kind");
            else if(arg=="--version") d.version=value("--version");
            else if(arg=="--loader") d.loader=value("--loader");
            else if(arg=="--source") d.source=value("--source");
            else if(arg=="--package-dir") d.package_dir=value("--package-dir");
            else if(arg=="--dir") {d.root=value("--dir");dir_set=true;}
            else if(arg=="--wizard") wizard=true;
            else if(arg=="--option") {
                auto text=value("--option");auto equals=text.find('=');
                if(equals==std::string::npos) throw std::invalid_argument("--option must be KEY=JSON");
                auto key=text.substr(0,equals);
                if(d.options.contains(key)) throw std::invalid_argument("duplicate resource option: "+key);
                d.options[key]=nlohmann::json::parse(text.substr(equals+1));
            } else if(arg=="--cost") {
                auto text=value("--cost");size_t consumed=0;d.cost=std::stoull(text,&consumed);
                if(consumed!=text.size()||!std::regex_match(text,std::regex("[0-9]+"))) throw std::invalid_argument("--cost must be an integer from 0 to 2^63-1");
            } else if(arg=="--force") d.force=true;
            else if(!arg.empty()&&arg[0]=='-') throw std::invalid_argument("unknown option: "+arg);
            else if(d.name.empty()) d.name=arg;
            else throw std::invalid_argument("unexpected positional argument: "+arg);
        }
        if(dir_set&&!d.package_dir.empty()) throw std::invalid_argument("--dir and --package-dir are mutually exclusive");
        if(d.name.empty()||wizard) {
            if(!isatty(STDIN_FILENO)||!isatty(STDOUT_FILENO)) throw std::invalid_argument("resource name required; --wizard requires a terminal");
            r2r::project::ProjectManifest project;
            std::string project_root;
            if(r2r::project::load_project(fs::current_path().string(),project,project_root)) {
                if(!dir_set) d.root=(fs::path(project_root)/"resources").string();
                // Supplied source paths remain relative to the invocation directory.
                if(!d.source.empty()) d.source=fs::absolute(d.source).string();
                if(!d.package_dir.empty()) d.package_dir=fs::absolute(d.package_dir).string();
            }
            run_resource_wizard(d,project_root);
            return 0;
        }
        auto path=write_resource(d);
        std::cout<<"Created resource package: "<<path<<"\nDescriptor: "<<(fs::path(path)/"resource.json")<<"\n";
        return 0;
    } catch(const std::exception& error) {
        std::cerr<<"Cannot create resource package: "<<error.what()<<"\n";return 2;
    }
}
} // namespace r2r::scaffold
