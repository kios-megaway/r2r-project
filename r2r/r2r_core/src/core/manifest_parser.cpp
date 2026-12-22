#include "r2r/core/manifest_parser.hpp"
#include <fstream>
#include <spdlog/spdlog.h>
#include <sstream>
#include <filesystem>

namespace fs = std::filesystem;

namespace r2r::core {

Manifest ManifestParser::load(const std::string& path) {
    try {
        YAML::Node root = load_recursive(path);
        return parse_node(root);
    } catch (const std::exception& e) {
        spdlog::error("[Manifest] Critical failure loading {}: {}", path, e.what());
        throw;
    }
}

YAML::Node ManifestParser::load_recursive(const std::string& path) {
    if (!fs::exists(path)) throw std::runtime_error("Manifest file not found: " + path);

    YAML::Node current = YAML::LoadFile(path);
    if (current["parent"]) {
        std::string parent_rel = current["parent"].as<std::string>();
        fs::path parent_path = fs::path(path).parent_path() / parent_rel;
        spdlog::info("[Manifest] Inheriting from {}", parent_path.string());
        YAML::Node base = load_recursive(parent_path.string());
        merge_yaml_nodes(base, current);
        return base;
    }
    return current;
}

void ManifestParser::merge_yaml_nodes(YAML::Node& target, const YAML::Node& source) {
    for (const auto& node : source) {
        std::string key = node.first.as<std::string>();
        if (target[key] && target[key].IsMap() && node.second.IsMap()) {
            YAML::Node sub = target[key];
            merge_yaml_nodes(sub, node.second);
        } else {
            target[key] = node.second;
        }
    }
}

Manifest ManifestParser::parse_node(const YAML::Node& root) {
    Manifest m;
    m.raw_node = root;
    if (root["uuid"]) m.uuid = root["uuid"].as<std::string>();

    // Node grouping labels: manifest top layer groups list. Support list or single scale (a single item is considered a one-dollar list).
    if (root["groups"]) {
        const auto& g = root["groups"];
        if (g.IsSequence()) {
            for (const auto& item : g) m.groups.push_back(item.as<std::string>());
        } else if (g.IsScalar()) {
            m.groups.push_back(g.as<std::string>());
        }
    }

    // Robotic type: robot: {vendor: X, product: Y}, also accepted standard "X/Y".
    if (root["robot"]) {
        const auto& r = root["robot"];
        if (r.IsMap()) {
            for (const auto& entry : r) {
                const auto key = entry.first.as<std::string>();
                if (key != "vendor" && key != "product" && key != "name" && key != "joints")
                    throw std::invalid_argument("robot: unknown field " + key);
            }
            if (r["vendor"] || r["product"]) {
                nlohmann::json model = nlohmann::json::object();
                for (const auto* field : {"vendor", "product"}) if (r[field]) {
                    if (!r[field].IsScalar() || r[field].IsNull()) throw std::invalid_argument(std::string("robot.") + field + ": must be a string");
                    model[field] = r[field].as<std::string>();
                }
                m.robot = RobotModel::from_json(model);
            }
            if (r["name"]) m.robot_name = r["name"].as<std::string>();
            if (r["joints"] && r["joints"].IsSequence())
                for (const auto& j : r["joints"]) m.robot_joints.push_back(j.as<std::string>());
        } else if (r.IsScalar()) {
            m.robot = RobotModel::from_json(nlohmann::json(r.as<std::string>()));
        } else throw std::invalid_argument("robot: must be a model string or mapping");
    }

    // Brain
    if (root["brain"]) {
        auto b = root["brain"];
        if (b["hardware_id"]) m.brain.hardware_id = b["hardware_id"].as<std::string>();
        if (b["precision_performance"]) {
            for (auto it = b["precision_performance"].begin(); it != b["precision_performance"].end(); ++it) {
                m.brain.precision_performance[it->first.as<std::string>()] = it->second.as<double>();
            }
        }
        if (b["memory"]) {
            if(b["memory"]["total_vram_mb"]) m.brain.memory.total_vram_mb = b["memory"]["total_vram_mb"].as<int>();
            if(b["memory"]["bandwidth_gbs"]) m.brain.memory.bandwidth_gbs = b["memory"]["bandwidth_gbs"].as<double>();
        }
    }

    // Capabilities
    if (root["capabilities"] && root["capabilities"].IsSequence()) {
        for (const auto& cap_node : root["capabilities"]) {
            Capability cap;
            if (cap_node["id"]) cap.id = cap_node["id"].as<std::string>();
            if (cap_node["description"]) cap.description = cap_node["description"].as<std::string>();

            if (cap_node["implementations"] && cap_node["implementations"].IsSequence()) {
                for (const auto& impl_node : cap_node["implementations"]) {
                    PrimitiveImpl impl;
                    impl.name = impl_node["name"].as<std::string>("unknown");
                    impl.driver = impl_node["driver"].as<std::string>("");

                    if (impl_node["profiles"] && impl_node["profiles"].IsSequence()) {
                        for (const auto& prof_node : impl_node["profiles"]) {
                            PrimitiveProfile profile;
                            profile.name = prof_node["name"].as<std::string>("default");
                            profile.quality = prof_node["quality"].as<double>(0.5);

                            // 1. Analysis Costas
                            if (prof_node["costs"]) {
                                auto c = prof_node["costs"];
                                profile.costs.energy = c["energy"].as<double>(0.1);
                                profile.costs.compute = c["compute"].as<double>(0.1);
                                profile.costs.latency = c["latency"].as<double>(0.1);
                                profile.costs.bandwidth = c["bandwidth"].as<double>(0.0);
                            }

                            // 2. Analysis of Constraints
                            if (prof_node["constraints"]) {
                                for (auto it = prof_node["constraints"].begin(); it != prof_node["constraints"].end(); ++it) {
                                    std::string key = it->first.as<std::string>();
                                    std::string val;
                                    try { val = it->second.as<std::string>(); }
                                    catch (...) { std::stringstream ss; ss << it->second; val = ss.str(); }
                                    profile.constraints[key] = val;
                                }
                            }

                            // 3. [ Key Repair ] Parsing Params ( Support List / array )
                            if (prof_node["params"]) {
                                for(auto it = prof_node["params"].begin(); it != prof_node["params"].end(); ++it) {
                                    std::string k = it->first.as<std::string>();
                                    const YAML::Node& v = it->second;

                                    // Case A: List (Sequence) -> corresponds to target: [0,0,0]
                                    if (v.IsSequence()) {
                                        // Try to parse as a doule array
                                        std::vector<double> vec_d;
                                        bool is_double = true;
                                        for(const auto& item : v) {
                                            try { vec_d.push_back(item.as<double>()); }
                                            catch(...) { is_double = false; break; }
                                        }

                                        if (is_double) {
                                            profile.params[k] = vec_d;
                                        } else {
                                            // Back to string array
                                            std::vector<std::string> vec_s;
                                            for(const auto& item : v) vec_s.push_back(item.as<std::string>());
                                            profile.params[k] = vec_s;
                                        }
                                    }
                                    // Case B: Standard (Scalar)
                                    else {
                                        try { profile.params[k] = v.as<int>(); }
                                        catch(...) {
                                            try { profile.params[k] = v.as<double>(); }
                                            catch(...) { profile.params[k] = v.as<std::string>(); }
                                        }
                                    }
                                }
                            }
                            impl.profiles.push_back(profile);
                        }
                    }
                    cap.implementations.push_back(impl);
                }
            }
            m.capabilities.push_back(cap);
        }
    }
    return m;
}

} // namespace
