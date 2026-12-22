#pragma once

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace r2r::core {

// Models match case-sensitively. An omitted product covers the whole vendor.
struct RobotModel {
    std::string vendor;
    std::string product;

    bool empty() const { return vendor.empty() && product.empty(); }
    bool operator==(const RobotModel& o) const { return vendor == o.vendor && product == o.product; }
    std::string to_string() const { return product.empty() ? vendor : vendor + "/" + product; }

    nlohmann::json to_json() const {
        nlohmann::json j = nlohmann::json::object();
        if (!vendor.empty()) j["vendor"] = vendor;
        if (!product.empty()) j["product"] = product;
        return j;
    }

    static RobotModel from_json(const nlohmann::json& j) {
        RobotModel m;
        if (j.is_object()) {
            for (const auto& field : j.items())
                if (field.key() != "vendor" && field.key() != "product")
                    throw std::invalid_argument("robot model: unknown field " + field.key());
            if (!j.contains("vendor") || !j["vendor"].is_string())
                throw std::invalid_argument("robot model: vendor is required and must be a string");
            if (j.contains("product") && !j["product"].is_string())
                throw std::invalid_argument("robot model: product must be a string");
            m.vendor = j["vendor"].get<std::string>();
            m.product = j.value("product", "");
        } else if (j.is_string()) {
            const auto s = j.get<std::string>();
            const auto slash = s.find('/');
            m.vendor = s.substr(0, slash);
            if (slash != std::string::npos) {
                m.product = s.substr(slash + 1);
                if (m.product.empty()) throw std::invalid_argument("robot model: product after '/' must be non-empty");
            }
        } else throw std::invalid_argument("robot model: must be a string or object");
        const auto valid = [](const std::string& text) {
            return !text.empty() && !std::isspace(static_cast<unsigned char>(text.front())) &&
                !std::isspace(static_cast<unsigned char>(text.back())) &&
                std::none_of(text.begin(), text.end(), [](unsigned char c) { return c < 32 || c == 127 || c == '/'; });
        };
        if (!valid(m.vendor)) throw std::invalid_argument("robot model: vendor must be non-empty without surrounding whitespace, controls or '/'");
        if (!m.product.empty() && !valid(m.product)) throw std::invalid_argument("robot model: invalid product");
        return m;
    }
};

// [] explicitly permits any model; every supplied entry must be valid.
inline std::vector<RobotModel> robot_models_from_json(const nlohmann::json& j) {
    std::vector<RobotModel> out;
    if (j.is_array()) {
        for (size_t i = 0; i < j.size(); ++i) {
            try { out.push_back(RobotModel::from_json(j[i])); }
            catch (const std::exception& e) { throw std::invalid_argument("[" + std::to_string(i) + "]: " + e.what()); }
        }
    } else out.push_back(RobotModel::from_json(j));
    return out;
}

inline nlohmann::json robot_models_to_json(const std::vector<RobotModel>& v) {
    nlohmann::json a = nlohmann::json::array();
    for (const auto& m : v) a.push_back(m.to_json());
    return a;
}

// Wire requirements contain either JSON text or a plain Vendor/Product string.
inline std::vector<RobotModel> robot_models_from_requirement(const std::string& s) {
    auto j = nlohmann::json::parse(s, nullptr, false);
    if (j.is_discarded()) {
        if (!s.empty() && (s.front() == '[' || s.front() == '{' || s.front() == '"'))
            throw std::invalid_argument("robot requirement: malformed JSON");
        return robot_models_from_json(nlohmann::json(s));
    }
    return robot_models_from_json(j);
}

inline std::vector<RobotModel> robot_requirement_models(const nlohmann::json& requirement) {
    return requirement.is_string() ? robot_models_from_requirement(requirement.get<std::string>()) : robot_models_from_json(requirement);
}

inline bool robot_compatible(const std::vector<RobotModel>& compat, const RobotModel& node) {
    if (compat.empty()) return true;
    if (node.vendor.empty()) return false;
    for (const auto& c : compat)
        if (c.vendor == node.vendor && (c.product.empty() || c.product == node.product)) return true;
    return false;
}

inline std::vector<RobotModel> intersect_robot_models(const std::vector<RobotModel>& primitive,
                                                     const std::vector<RobotModel>& task) {
    if (primitive.empty()) return task;
    if (task.empty()) return primitive;
    std::vector<RobotModel> out;
    for (const auto& p : primitive) for (const auto& t : task) {
        if (p.vendor != t.vendor || (!p.product.empty() && !t.product.empty() && p.product != t.product)) continue;
        auto model = p.product.empty() ? t : p;
        if (std::find(out.begin(), out.end(), model) == out.end()) out.push_back(model);
    }
    // Empty means unrestricted elsewhere, so a disjoint intersection must fail.
    if (out.empty()) throw std::invalid_argument("robot-model-conflict: primitive compatible " + robot_models_to_json(primitive).dump() +
        " and task requirements.robot " + robot_models_to_json(task).dump() + " have no common model");
    return out;
}

inline void require_robot_admission(const std::vector<RobotModel>& compatible, const RobotModel& node,
                                    const nlohmann::json& requirements = nlohmann::json::object()) {
    if (!requirements.is_object()) throw std::invalid_argument("requirements must be an object");
    auto effective = intersect_robot_models(compatible, requirements.contains("robot") ? robot_requirement_models(requirements["robot"]) : std::vector<RobotModel>{});
    if (!robot_compatible(effective, node))
        throw std::invalid_argument("robot-model-incompatible: node " + (node.empty() ? std::string("<undeclared>") : node.to_string()) +
            " does not match " + robot_models_to_json(effective).dump());
}

}  // namespace r2r::core
