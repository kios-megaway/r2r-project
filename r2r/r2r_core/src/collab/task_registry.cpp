#include "r2r/collab/task_registry.hpp"
#include <yaml-cpp/yaml.h>
#include <spdlog/spdlog.h>
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <set>

namespace fs = std::filesystem;

namespace r2r::collab {

// -----------------------------------------------------------------------------
// Helper: YAML to JSON Converter
// -----------------------------------------------------------------------------
static nlohmann::json yaml2json(const YAML::Node& node, const std::string& path = "") {
    if (node.IsScalar()) {
        std::string s = node.as<std::string>();
        // Quoted and explicitly tagged strings retain their authored type.
        if (node.Tag() == "!" || node.Tag() == "tag:yaml.org,2002:str") return s;
        // bool
        if (s == "true") return true;
        if (s == "false") return false;
        // number
        try {
            size_t idx;
            double d = std::stod(s, &idx);
            if (idx == s.size()) {
                // check if int
                if (s.find_first_of(".eE") == std::string::npos) return std::stoll(s);
                return d;
            }
        } catch (...) {}
        // string
        return s;
    }
    else if (node.IsSequence()) {
        nlohmann::json j = nlohmann::json::array();
        for (const auto& child : node) {
            j.push_back(yaml2json(child, path + "/" + std::to_string(j.size())));
        }
        return j;
    }
    else if (node.IsMap()) {
        nlohmann::json j = nlohmann::json::object();
        for (auto it = node.begin(); it != node.end(); ++it) {
            std::string key = it->first.as<std::string>();
            if (j.contains(key)) {
                const auto mark = it->first.Mark();
                throw TaskRegistryError("DUPLICATE_YAML_KEY", "duplicate YAML key at " + path + "/" + key +
                    " (line " + std::to_string(mark.line + 1) + ", column " + std::to_string(mark.column + 1) + ")");
            }
            j[key] = yaml2json(it->second, path + "/" + key);
        }
        return j;
    }
    else if (node.IsNull()) {
        return nullptr;
    }
    return nullptr;
}

// -----------------------------------------------------------------------------
// TaskRegistry Implementation
// -----------------------------------------------------------------------------

namespace {
using json=nlohmann::json;
std::map<std::string, TaskPlan> parse_tasks(const json& document) {
    const json* tasks=nullptr;
    json single;
    if(document.is_object() && document.contains("tasks") && document["tasks"].is_array())tasks=&document["tasks"];
    else if(document.is_object() && document.contains("id")) {single=json::array({document});tasks=&single;}
    else throw TaskRegistryError("INVALID_TASK_FILE","expected a tasks array or one task object with id");
    if(tasks->size()>1024)throw TaskRegistryError("TASK_LIMIT","task file exceeds 1024 definitions");
    std::map<std::string,TaskPlan> result;
    for(const auto& task:*tasks) {
        if(!task.is_object() || !task.contains("id") || !task["id"].is_string() || task["id"].get_ref<const std::string&>().empty())
            throw TaskRegistryError("INVALID_TASK","every task requires a nonempty string id");
        if(task.contains("name") && !task["name"].is_string())throw TaskRegistryError("INVALID_TASK","task name must be a string");
        auto id=task["id"].get<std::string>();
        if(result.count(id))throw TaskRegistryError("DUPLICATE_TASK_ID","duplicate task id: "+id);
        result.emplace(std::move(id),task);
    }
    return result;
}
json read_tasks(const fs::path& path) {
    if(fs::file_size(path)>4*1024*1024)throw TaskRegistryError("TASK_FILE_TOO_LARGE","task file exceeds 4 MiB: "+path.string());
    std::string ext=path.extension().string();
    std::transform(ext.begin(),ext.end(),ext.begin(),[](unsigned char c){return std::tolower(c);});
    if(ext==".yaml" || ext==".yml")return yaml2json(YAML::LoadFile(path.string()));
    if(ext==".json") {std::ifstream file(path);return json::parse(file);}
    throw TaskRegistryError("INVALID_TASK_FILE","expected .yaml, .yml or .json: "+path.string());
}
void check_inventory(const std::map<std::string,TaskPlan>& tasks) {
    if(tasks.size()>1024)throw TaskRegistryError("TASK_LIMIT","task registry exceeds 1024 definitions");
    size_t bytes=0;
    for(const auto& [id,plan]:tasks)bytes+=plan.dump().size();
    if(bytes>32*1024*1024)throw TaskRegistryError("TASK_LIMIT","task registry exceeds 32 MiB");
}
bool task_extension(const fs::path& path) {
    auto ext=path.extension().string();
    std::transform(ext.begin(),ext.end(),ext.begin(),[](unsigned char c){return std::tolower(c);});
    return ext==".yaml" || ext==".yml" || ext==".json";
}
}

void TaskRegistry::check_revision(std::optional<uint64_t> expected) const {
    if(expected && *expected!=revision_)throw TaskRegistryError("REVISION_CONFLICT","task registry changed; query task_list before retrying");
}
nlohmann::json TaskRegistry::snapshot_locked(bool include_plans) const {
    auto items=nlohmann::json::array();
    for(const auto& [id,plan]:registry_) {
        nlohmann::json item={{"id",id},{"name",plan.value("name",id)},
                            {"source",origins_.count(id)?origins_.at(id):"runtime"}};
        if(include_plans)item["plan"]=plan;
        items.push_back(std::move(item));
    }
    return {{"revision",revision_},{"tasks",items},{"sources",sources_}};
}
nlohmann::json TaskRegistry::snapshot(bool include_plans) {
    std::lock_guard<std::mutex> lock(mutex_);return snapshot_locked(include_plans);
}
nlohmann::json TaskRegistry::describe(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found=registry_.find(id);
    if(found==registry_.end())throw TaskRegistryError("TASK_NOT_FOUND","unknown task id: "+id);
    return {{"revision",revision_},{"task",{{"id",id},{"name",found->second.value("name",id)},
        {"source",origins_.count(id)?origins_.at(id):"runtime"},{"plan",found->second}}}};
}
nlohmann::json TaskRegistry::load_sources(const std::vector<std::string>& paths,bool replace,
                                         std::optional<uint64_t> expected,bool allow_missing) {
    // Capture the revision before IO so a concurrent edit cannot be overwritten.
    uint64_t before;
    {std::lock_guard<std::mutex> lock(mutex_);check_revision(expected);before=revision_;}
    if(paths.size()>128)throw TaskRegistryError("TASK_LIMIT","task registry exceeds 128 sources");
    std::map<std::string,TaskPlan> fresh;
    std::map<std::string,std::string> origins;
    std::vector<std::string> sources;
    std::set<std::string> seen_files;
    for(const auto& value:paths) {
        auto path=fs::absolute(value).lexically_normal();
        if(std::find(sources.begin(),sources.end(),path.string())==sources.end())sources.push_back(path.string());
        if(!fs::exists(path)) {
            if(allow_missing)continue;
            throw TaskRegistryError("TASK_SOURCE_NOT_FOUND","task source not found: "+path.string());
        }
        std::vector<fs::path> files;
        if(fs::is_regular_file(path))files.push_back(path);
        else if(fs::is_directory(path)) {
            for(const auto& child:fs::recursive_directory_iterator(path)) {
                if(child.is_symlink())throw TaskRegistryError("INVALID_TASK_FILE","task directory contains symlink: "+child.path().string());
                if(child.is_regular_file() && task_extension(child.path()))files.push_back(child.path());
                if(files.size()>1024)throw TaskRegistryError("TASK_LIMIT","task source exceeds 1024 files");
            }
        } else throw TaskRegistryError("INVALID_TASK_FILE","task source must be a file or directory");
        std::sort(files.begin(),files.end());
        for(const auto& file:files) {
            if(!seen_files.insert(fs::weakly_canonical(file).string()).second)continue;
            auto plans=parse_tasks(read_tasks(file));
            for(auto& [id,plan]:plans) {
                if(fresh.count(id))throw TaskRegistryError("DUPLICATE_TASK_ID","duplicate task id across files: "+id);
                fresh[id]=std::move(plan);origins[id]=file.string();
            }
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);check_revision(before);
    auto merged=replace?std::map<std::string,TaskPlan>{}:registry_;
    auto merged_origins=replace?std::map<std::string,std::string>{}:origins_;
    auto merged_sources=replace?std::vector<std::string>{}:sources_;
    for(auto& [id,plan]:fresh) {
        if(!replace && merged.count(id) && merged_origins[id]!="runtime" && merged_origins[id]!=origins[id])
            throw TaskRegistryError("DUPLICATE_TASK_ID","task id already belongs to another file: "+id);
        merged[id]=std::move(plan);merged_origins[id]=origins[id];
    }
    check_inventory(merged);
    for(const auto& source:sources)if(std::find(merged_sources.begin(),merged_sources.end(),source)==merged_sources.end())merged_sources.push_back(source);
    if(merged_sources.size()>128)throw TaskRegistryError("TASK_LIMIT","task registry exceeds 128 sources");
    registry_.swap(merged);origins_.swap(merged_origins);sources_.swap(merged_sources);++revision_;
    return snapshot_locked(false);
}
nlohmann::json TaskRegistry::reload(uint64_t expected) {
    std::vector<std::string> sources;
    {std::lock_guard<std::mutex> lock(mutex_);check_revision(expected);sources=sources_;}
    if(sources.empty())throw TaskRegistryError("TASK_SOURCE_NOT_FOUND","no file sources registered; use task_load first");
    return load_sources(sources,true,expected);
}
nlohmann::json TaskRegistry::put(const TaskPlan& plan,uint64_t expected) {
    auto parsed=parse_tasks(nlohmann::json{{"tasks",nlohmann::json::array({plan})}});
    std::lock_guard<std::mutex> lock(mutex_);check_revision(expected);
    auto id=parsed.begin()->first;
    auto merged=registry_;merged[id]=parsed.begin()->second;check_inventory(merged);
    registry_.swap(merged);origins_[id]="runtime";++revision_;
    return {{"revision",revision_},{"task",{{"id",id},{"plan",plan},{"source","runtime"}}}};
}
nlohmann::json TaskRegistry::remove(const std::string& id,uint64_t expected) {
    std::lock_guard<std::mutex> lock(mutex_);check_revision(expected);
    if(!registry_.erase(id))throw TaskRegistryError("TASK_NOT_FOUND","unknown task id: "+id);
    origins_.erase(id);++revision_;return {{"revision",revision_},{"task_id",id}};
}
bool TaskRegistry::load_config(const std::string& path) {
    try {load_sources({path},false);return true;}
    catch(const std::exception& e){spdlog::error("[TaskRegistry] Load failed: {}",e.what());return false;}
}
bool TaskRegistry::load_from_json_string(const std::string& content) {
    try {
        auto plans=parse_tasks(nlohmann::json::parse(content));
        std::lock_guard<std::mutex> lock(mutex_);
        auto merged=registry_;auto origins=origins_;
        for(auto& [id,plan]:plans){merged[id]=std::move(plan);origins[id]="runtime";}
        check_inventory(merged);registry_.swap(merged);origins_.swap(origins);
        ++revision_;return true;
    }catch(const std::exception& e){spdlog::error("[TaskRegistry] Load failed: {}",e.what());return false;}
}
std::optional<TaskPlan> TaskRegistry::get_plan(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto found=registry_.find(id);if(found==registry_.end())return std::nullopt;return found->second;
}
std::vector<std::string> TaskRegistry::list_tasks() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> ids;for(const auto& item:registry_)ids.push_back(item.first);return ids;
}
void TaskRegistry::clear() {
    std::lock_guard<std::mutex> lock(mutex_);registry_.clear();origins_.clear();sources_.clear();++revision_;
}
} // namespace r2r::collab
