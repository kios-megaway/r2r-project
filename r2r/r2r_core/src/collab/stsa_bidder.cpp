#include "r2r/collab/stsa_bidder.hpp"
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <sstream>
#include <set>

namespace r2r::collab {

using json = nlohmann::json;

// Convert to a JSON tree to support the Manifest path query.

static json cost_to_json(const r2r::core::CostVector& c) {
    return json{{"energy", c.energy}, {"compute", c.compute}, {"latency", c.latency}, {"bandwidth", c.bandwidth}};
}

static json profile_to_json(const r2r::core::PrimitiveProfile& p) {
    json j;
    j["name"] = p.name;
    j["quality"] = p.quality;
    j["params"] = p.params;
    j["costs"] = cost_to_json(p.costs);
    j["constraints"] = p.constraints; // map<string, string> auto-converts
    return j;
}

static json impl_to_json(const r2r::core::PrimitiveImpl& i) {
    json j;
    j["name"] = i.name;
    j["driver"] = i.driver;
    j["profiles"] = json::array();
    for(const auto& p : i.profiles) j["profiles"].push_back(profile_to_json(p));
    return j;
}

static json cap_to_json(const r2r::core::Capability& c) {
    json j;
    j["id"] = c.id;
    j["description"] = c.description;
    j["implementations"] = json::array();
    for(const auto& impl : c.implementations) j["implementations"].push_back(impl_to_json(impl));
    return j;
}

static json brain_to_json(const r2r::core::BrainProfile& b) {
    json j;
    j["hardware_id"] = b.hardware_id;
    j["memory"] = {{"total_vram_mb", b.memory.total_vram_mb}, {"bandwidth_gbs", b.memory.bandwidth_gbs}};
    j["precision_performance"] = b.precision_performance;
    return j;
}

static json manifest_to_json(const r2r::core::Manifest& m) {
    json j;
    j["uuid"] = m.uuid;
    j["brain"] = brain_to_json(m.brain);
    j["capabilities"] = json::array();
    for(const auto& c : m.capabilities) j["capabilities"].push_back(cap_to_json(c));
    return j;
}

// -----------------------------------------------------------------------------
// [Helper] Generic Path Matcher
// -----------------------------------------------------------------------------
// Recursively check if JSON tree meets "A.B.C": ["Val1", "Val2"]
// If an array is encountered, execute the "Exists" semantic (as long as one element meets)
// -----------------------------------------------------------------------------

static std::vector<std::string> split_path(const std::string& path) {
    std::vector<std::string> parts;
    std::stringstream ss(path);
    std::string item;
    while(std::getline(ss, item, '.')) parts.push_back(item);
    return parts;
}

// Support: parsing the list of values in Requirements
static std::vector<std::string> parse_req_values(const std::string& val_str) {
    std::vector<std::string> res;
    if (val_str.size() > 2 && val_str.front() == '[' && val_str.back() == ']') {
        try {
            auto j = json::parse(val_str);
            if (j.is_array()) {
                for (const auto& el : j) {
                    if (el.is_string()) res.push_back(el.get<std::string>());
                    else res.push_back(el.dump());
                }
                return res;
            }
        } catch (...) {}
    }
    res.push_back(val_str);
    return res;
}

// Recursive matching core
static bool json_path_match(const json& j, const std::vector<std::string>& path_parts, size_t depth, const std::vector<std::string>& targets) {
    // Base Case: path completed, check value
    if (depth >= path_parts.size()) {
        std::string val_str = j.is_string() ? j.get<std::string>() : j.dump();
        // Compatibility: if JSON's value is int/double, dump comes out as a string
        for (const auto& t : targets) {
            // A simple string contains a match for (Loose Match) or an exact match
            // Use precision matching for interoperability. If DSL (, like LT(1.3)), needs a stronger solver.
            if (val_str == t) return true;

            // Special support: if target is "*"
            if (t == "*") return true;

            // Special support: a simple numerical comparison of ( if both parties can switch to )
            try {
                double v_num = std::stod(val_str);

                // Process "LT(1.3)" format
                if (t.rfind("LT(", 0) == 0 && t.back() == ')') {
                    double thresh = std::stod(t.substr(3, t.size()-4));
                    if (v_num < thresh) return true;
                }
                else if (t.rfind("GT(", 0) == 0 && t.back() == ')') {
                    double thresh = std::stod(t.substr(3, t.size()-4));
                    if (v_num > thresh) return true;
                }
            } catch (...) {}
        }
        return false;
    }

    std::string key = path_parts[depth];

    // Case 1: is currently an object and contains key
    if (j.is_object() && j.contains(key)) {
        return json_path_match(j[key], path_parts, depth + 1, targets);
    }

    // Case 2: is currently an array of ( automatically running through the semantic )
    // Path "capabilities.id" means "Exists c in caps: c.id match" at j ["capabilities"]
    if (j.is_array()) {
        for (const auto& item : j) {
            // Note: If the current array is, key should apply to item
            // For example, j is caps aray, key is "id." We're going to continue on its ["id"]
            if (item.is_object() && item.contains(key)) {
                if (json_path_match(item[key], path_parts, depth + 1, targets)) return true;
            }
        }
    }

    return false;
}

// -----------------------------------------------------------------------------
// [Main] StsaBidder Implementation
// -----------------------------------------------------------------------------

// Support
static TaskPreference parse_preference(const std::string& pref) {
    if (pref == "SPEED") return TaskPreference::SPEED;
    if (pref == "ACCURACY") return TaskPreference::ACCURACY;
    if (pref == "ENERGY") return TaskPreference::ENERGY;
    return TaskPreference::BALANCED;
}

static std::optional<double> to_double(const std::string& s) {
    try { return std::stod(s); } catch(...) { return std::nullopt; }
}

static bool list_contains(const std::string& list, const std::string& target) {
    if (list.find(target) != std::string::npos) return true;
    return false;
}

StsaBidder::StsaBidder(r2r::core::R2RContext& context, const StsaWeights& weights)
    : context_(context), weights_(weights) {}

void StsaBidder::set_hardware_params(double tflops, double range) {
    hardware_fp16_tflops_ = tflops;
    hardware_comm_range_ = range;
}

MatchResult StsaBidder::calculate_bid(const TaskRequest& request, const ResourceStatus& my_res, const LinkState& link) {
    MatchResult res;

    spdlog::debug("[STSA-Bid] Starting bid calculation for model_selector: {}", request.model_selector);
    spdlog::debug("[STSA-Bid] Battery SOC: {:.2f}, Threshold: {:.2f}", my_res.battery_soc, BATTERY_SAFE_THRESHOLD);

    if (my_res.battery_soc_known() && my_res.battery_soc <= BATTERY_SAFE_THRESHOLD) {
        spdlog::debug("[STSA-Bid] REJECT: Battery too low");
        return res;
    }

    // Global path constraints can be checked across capabilities, implementations, profiles.
    json manifest_j; // Delay Initialization
    bool manifest_loaded = false;

    // Key is recognized as a global path bound by the ( except for the specific reserved word )
    static const std::set<std::string> LOCAL_KEYS = {
        "profile", "source", "preference", "__req_control_method", "uuid", "type", "name"
    };

    spdlog::debug("[STSA-Bid] Step 0: Checking global path constraints in requirements");
    for (const auto& [req_key, req_val] : request.requirements) {
        spdlog::debug("[STSA-Bid]   Requirement: {} = {}", req_key, req_val);

        // --- special treatment : type field (morphology.type) ---
        if (req_key == "type") {
            // "Any" wildcard: Matches any type
            if (req_val == "Any" || req_val == "any" || req_val == "*") {
                spdlog::debug("[STSA-Bid]   'type' = '{}' (wildcard, accepts any type)", req_val);
                continue;
            }

            // Accurate match: read mophology. type from raw_node
            const YAML::Node& raw = context_.manifest().raw_node;
            std::string node_type = "";
            if (raw["morphology"] && raw["morphology"]["type"]) {
                node_type = raw["morphology"]["type"].as<std::string>("");
            }

            if (node_type.empty()) {
                spdlog::debug("[STSA-Bid] REJECT: Node type not defined in manifest");
                return res; // 0 returns.
            }

            if (node_type != req_val) {
                spdlog::debug("[STSA-Bid] REJECT: Node type mismatch (want '{}', have '{}')", req_val, node_type);
                return res; // 0 returns.
            }
            spdlog::debug("[STSA-Bid]   'type' matched: '{}'", node_type);
            continue;
        }

        if (req_key.find('.') != std::string::npos && LOCAL_KEYS.find(req_key) == LOCAL_KEYS.end()) {
            // Lazy Load
            if (!manifest_loaded) {
                manifest_j = manifest_to_json(context_.manifest());
                manifest_loaded = true;
            }

            auto path_parts = split_path(req_key);
            auto targets = parse_req_values(req_val);

            // Execute Recursive Match
            // If root nodes directly include key (e.g. "brain.hardware_id")
            bool match = false;

            // Try directly matching root
            if (json_path_match(manifest_j, path_parts, 0, targets)) {
                match = true;
            }

            if (!match) {
                spdlog::debug("[STSA-Bid] REJECT: Global Path '{}' not found/matched in Manifest.", req_key);
                return res; // 0 returns.
            } else {
                spdlog::debug("[STSA-Bid]   Global Path '{}' matched", req_key);
            }
        }
    }

    spdlog::debug("[STSA-Bid] Step 1: Looking for capability '{}'", request.model_selector);
    const auto& caps = context_.manifest().capabilities;
    auto it = std::find_if(caps.begin(), caps.end(), [&](const r2r::core::Capability& c){
        return c.id == request.model_selector;
    });

    if (it == caps.end()) {
        spdlog::debug("[STSA-Bid] REJECT: Capability '{}' not found in manifest", request.model_selector);
        return res;
    }
    spdlog::debug("[STSA-Bid] Capability '{}' found, checking constraints and scoring", request.model_selector);

    res = check_constraints_and_score(request, *it, my_res);

    spdlog::debug("[STSA-Bid] Step 2: Profile scoring result: {:.3f}", res.score);
    if (res.score <= 0.001) {
        spdlog::debug("[STSA-Bid] REJECT: Score too low after profile check");
        return res;
    }

    double original_score = res.score;
    res.score *= (1.0 - link.packet_loss_rate);
    spdlog::debug("[STSA-Bid] Step 3: Network factor applied. Original: {:.3f}, Final: {:.3f}", original_score, res.score);

    return res;
}

MatchResult StsaBidder::check_constraints_and_score(const TaskRequest& task,
                                                    const r2r::core::Capability& cap,
                                                    const r2r::ResourceStatus& current_status) {
    MatchResult best_res;

    spdlog::debug("[STSA-Score] Checking capability '{}' with {} implementations", cap.id, cap.implementations.size());

    std::string pref_str = "BALANCED";
    if (task.requirements.count("preference")) pref_str = task.requirements.at("preference");
    TaskPreference pref = parse_preference(pref_str);

    spdlog::debug("[STSA-Score] Task preference: {}", pref_str);

    // ♪ Walking through all of it ♪
    int impl_idx = 0;
    for (const auto& impl : cap.implementations) {
        spdlog::debug("[STSA-Score] Checking implementation #{} '{}' with {} profiles", impl_idx++, impl.name, impl.profiles.size());

        int profile_idx = 0;
        for (const auto& profile : impl.profiles) {
            spdlog::debug("[STSA-Score]   Checking profile #{} '{}'", profile_idx++, profile.name);
            bool possible = true;

            // ---A. Visibility/hard resources pre-screening ---
            if (profile.constraints.count("min_vram_mb")) {
                auto req_vram = to_double(profile.constraints.at("min_vram_mb"));
                if (req_vram && current_status.available_vram_mb < *req_vram) {
                    spdlog::debug("[STSA-Score]     SKIP: VRAM requirement not met ({:.0f} MB needed, {:.0f} MB available)",
                                  *req_vram, current_status.available_vram_mb);
                    continue;
                }
            }

            // --- B. Local bound inspection (Profile internal attribute ) ---
            spdlog::debug("[STSA-Score]     Checking {} task requirements against profile", task.requirements.size());
            for (const auto& [req_key, req_val] : task.requirements) {
                // Skip global path bound ) and system fields with ( point
                if (req_key.find('.') != std::string::npos) {
                    spdlog::debug("[STSA-Score]       SKIP requirement '{}' (global path)", req_key);
                    continue;
                }
                if (req_key.find("__") == 0) {
                    spdlog::debug("[STSA-Score]       SKIP requirement '{}' (system field)", req_key);
                    continue;
                }
                if (req_key == "preference" || req_key == "uuid" || req_key == "type" ||
                    req_key == "group" || req_key == "robot" || req_key == "name") {
                    // name Equivalent: Robotic Name Orientation, Equivalent to uuid, has been analyzed at auction stage.
                    // robot Equivalent: The machine compatible list is filtered with handle_bid_request at auction's candidate stage.
                    // group is a node grouping label that has been filtered during the auction candidate phase (see collaboration_manager)
                    // auction_task. It's not profile bound, can't be compared to constraints/params,
                    // Otherwise, REJECT (same as type/uuid, which is nodal rather than capability) will be convicted of being "unidentified".
                    spdlog::debug("[STSA-Score]       SKIP requirement '{}' (node-level field)", req_key);
                    continue;
                }

                spdlog::debug("[STSA-Score]       Checking requirement: {} = {}", req_key, req_val);

                // Specify File Name
                if (req_key == "profile") {
                    if (profile.name != req_val) {
                        spdlog::debug("[STSA-Score]       REJECT: Profile name mismatch (want '{}', have '{}')", req_val, profile.name);
                        possible = false;
                        break;
                    }
                    spdlog::debug("[STSA-Score]       MATCH: Profile name matches");
                    continue;
                }

                // Source Match
                if (req_key == "source") {
                     if (!profile.constraints.count("available_sources") ||
                         !list_contains(profile.constraints.at("available_sources"), req_val)) {
                         spdlog::debug("[STSA-Score]       REJECT: Source '{}' not available", req_val);
                         possible = false;
                         break;
                     }
                     spdlog::debug("[STSA-Score]       MATCH: Source available");
                     continue;
                }

                // General Params/Constraints inspection
                bool key_recognized = false;

                // 1. Check Constraints
                if (profile.constraints.count(req_key)) {
                    key_recognized = true;
                    std::string c_val = profile.constraints.at(req_key);
                    auto c_num = to_double(c_val);
                    auto r_num = to_double(req_val);

                    if (c_num && r_num) {
                        if (req_key.find("max_") != std::string::npos && *c_num < *r_num) {
                            spdlog::debug("[STSA-Score]       REJECT: Constraint '{}' failed (max {:.2f} < required {:.2f})", req_key, *c_num, *r_num);
                            possible = false;
                            break;
                        }
                        if (req_key.find("min_") != std::string::npos && *c_num > *r_num) {
                            spdlog::debug("[STSA-Score]       REJECT: Constraint '{}' failed (min {:.2f} > required {:.2f})", req_key, *c_num, *r_num);
                            possible = false;
                            break;
                        }
                        if (req_key.find("payload") != std::string::npos && *c_num < *r_num) {
                            spdlog::debug("[STSA-Score]       REJECT: Constraint '{}' failed (payload {:.2f} < required {:.2f})", req_key, *c_num, *r_num);
                            possible = false;
                            break;
                        }
                        spdlog::debug("[STSA-Score]       MATCH: Constraint '{}' satisfied", req_key);
                    } else {
                        // String List Matching
                        auto targets = parse_req_values(req_val);
                        bool any_match = false;
                        for(const auto& t : targets) {
                            if (list_contains(c_val, t) || c_val == t) { any_match = true; break; }
                        }
                        if (!any_match) {
                            spdlog::debug("[STSA-Score]       REJECT: Constraint '{}' value '{}' not in '{}'", req_key, req_val, c_val);
                            possible = false;
                            break;
                        }
                        spdlog::debug("[STSA-Score]       MATCH: Constraint '{}' value matched", req_key);
                    }
                }

                // 2. Check for Params ( weaknesses: as long as Key exists, or specific values match )
                if (!key_recognized && profile.params.contains(req_key)) {
                    key_recognized = true;
                    spdlog::debug("[STSA-Score]       MATCH: Param '{}' exists in profile", req_key);
                    // Expand: Check if params values match
                }

                if (!key_recognized) {
                    // Profile Lack of / parameters for this capability, not applicable
                    spdlog::debug("[STSA-Score]       REJECT: Requirement '{}' not recognized (not in constraints or params)", req_key);
                    possible = false;
                    break;
                }
            }

            if (possible) {
                // ---C. Rating ---
                double q = profile.quality;
                double c_l = profile.costs.latency;
                double c_e = profile.costs.energy;
                double score = 0.0;

                spdlog::debug("[STSA-Score]     Profile PASSED constraints. Calculating score (q={:.2f}, latency={:.2f}, energy={:.2f})", q, c_l, c_e);

                switch(pref) {
                    case TaskPreference::SPEED:    score = (1.0-c_l)*0.7 + q*0.2 + (1.0-c_e)*0.1; break;
                    case TaskPreference::ACCURACY: score = q*0.7 + (1.0-c_l)*0.1 + (1.0-c_e)*0.2; break;
                    case TaskPreference::ENERGY:   score = (1.0-c_e)*0.8 + q*0.1 + (1.0-c_l)*0.1; break;
                    default:                       score = q*0.4 + (1.0-c_l)*0.3 + (1.0-c_e)*0.3; break;
                }

                spdlog::debug("[STSA-Score]     Calculated score: {:.3f}", score);

                if (score > best_res.score) {
                    best_res.score = score;
                    best_res.impl_name = impl.name;
                    best_res.profile_name = profile.name;
                    spdlog::debug("[STSA-Score]     NEW BEST: score {:.3f}, impl '{}', profile '{}'", score, impl.name, profile.name);
                }
            } else {
                spdlog::debug("[STSA-Score]     Profile FAILED constraints check");
            }
        }
    }
    return best_res;
}

// ... Utility Implementations ...
double StsaBidder::calc_latency_utility(double rtt, double c, double q) { return std::exp(-LAMBDA_LATENCY*(rtt+c+q)); }
double StsaBidder::calc_energy_utility(double s, double e) { return (s>BATTERY_SAFE_THRESHOLD)?s:0; }
double StsaBidder::calc_semantic_utility(const std::vector<std::string>&, bool h) { return h?1.0:0.5; }
double StsaBidder::calc_mobility_utility(const LinkState& l, double) { return 1.0; }
double StsaBidder::calc_reliability_utility(const LinkState& l) { return 1.0-l.packet_loss_rate; }

} // namespace r2r::collab
