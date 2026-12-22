#include "r2r/semantic/crdt_graph.hpp"
#include <spdlog/spdlog.h>
#include <yaml-cpp/yaml.h>  // [Recovery] Include YamL header files
#include <sstream>
#include <cmath>
#include <algorithm>
#include <ctime>

namespace r2r::semantic {

using namespace r2r;

CrdtGraph::CrdtGraph(const std::string& local_node_id)
    : local_id_(local_node_id) {}

bool CrdtGraph::merge_node(const SceneNode& remote) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = nodes_.find(remote.uuid);
    if (it == nodes_.end()) {
        nodes_[remote.uuid] = remote;
        spdlog::debug("[L2-Semantic] New node discovered: {}", remote.uuid);
        return true;
    }

    SceneNode& local = it->second;
    bool changed = false;

    changed |= merge_topology(local, remote);

    if (!local.is_deleted) {
        changed |= merge_semantic(local, remote);
        changed |= merge_spatial(local, remote);
    }

    return changed;
}

void CrdtGraph::update_local(const SceneNode& node) {
    std::lock_guard<std::mutex> lock(mutex_);

    SceneNode new_node = node;
    new_node.vector_clock[local_id_]++;

    if (nodes_.find(node.uuid) != nodes_.end()) {
        auto& current = nodes_[node.uuid];
        for(const auto& [k, v] : current.vector_clock) {
            if(new_node.vector_clock.find(k) == new_node.vector_clock.end()) {
                new_node.vector_clock[k] = v;
            } else {
                new_node.vector_clock[k] = std::max(new_node.vector_clock[k], v);
            }
        }
        nodes_[node.uuid] = new_node;
    } else {
        nodes_[node.uuid] = new_node;
    }
}

bool CrdtGraph::merge_topology(SceneNode& local, const SceneNode& remote) {
    bool changed = false;
    for (const auto& [id, count] : remote.vector_clock) {
        if (count > local.vector_clock[id]) {
            local.vector_clock[id] = count;
            changed = true;
        }
    }

    if (remote.is_deleted && !local.is_deleted) {
        if (vector_clock_dominates(remote.vector_clock, local.vector_clock)) {
            local.is_deleted = true;
            changed = true;
            spdlog::debug("[L2-Semantic] Node deleted via gossip: {}", local.uuid);
        }
    }
    else if (!remote.is_deleted && local.is_deleted) {
        if (vector_clock_dominates(remote.vector_clock, local.vector_clock)) {
            local.is_deleted = false;
            changed = true;
            spdlog::debug("[L2-Semantic] Node resurrected via gossip: {}", local.uuid);
        }
    }
    return changed;
}

bool CrdtGraph::merge_semantic(SceneNode& local, const SceneNode& remote) {
    bool changed = false;
    for (const auto& [label, alpha_r] : remote.semantic_alpha) {
        double alpha_l = local.semantic_alpha[label];
        if (alpha_r > alpha_l) {
            local.semantic_alpha[label] = alpha_r;
            changed = true;
        }
    }
    return changed;
}

bool CrdtGraph::merge_spatial(SceneNode& local, const SceneNode& remote) {
    if ((local.pose.position - remote.pose.position).norm() < 1e-3) return false;

    double w = 0.5;
    Matrix3 P_a = local.pose.covariance.block<3,3>(0,0) + Matrix3::Identity() * 1e-6;
    Matrix3 P_b = remote.pose.covariance.block<3,3>(0,0) + Matrix3::Identity() * 1e-6;

    Matrix3 P_a_inv = P_a.inverse();
    Matrix3 P_b_inv = P_b.inverse();

    Matrix3 P_ci_inv = w * P_a_inv + (1.0 - w) * P_b_inv;
    Matrix3 P_ci = P_ci_inv.inverse();

    Vector3 mu_ci = P_ci * (w * P_a_inv * local.pose.position + (1.0 - w) * P_b_inv * remote.pose.position);

    local.pose.position = mu_ci;
    local.pose.covariance.block<3,3>(0,0) = P_ci;

    return true;
}

bool CrdtGraph::vector_clock_dominates(const VectorClock& ca, const VectorClock& cb) const {
    for (const auto& [node, count] : cb) {
        auto it = ca.find(node);
        if (it == ca.end() || it->second < count) {
            return false;
        }
    }
    return true;
}

std::optional<SceneNode> CrdtGraph::get_node(const std::string& uuid) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = nodes_.find(uuid);
    if (it != nodes_.end() && !it->second.is_deleted) {
        return it->second;
    }
    return std::nullopt;
}

std::vector<SceneNode> CrdtGraph::get_all_nodes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<SceneNode> result;
    for (const auto& kv : nodes_) {
        if (!kv.second.is_deleted) {
            result.push_back(kv.second);
        }
    }
    return result;
}

std::string CrdtGraph::export_cognitive_view_yaml() const {
    std::lock_guard<std::mutex> lock(mutex_);
    YAML::Node root;
    root["scene_context"]["timestamp"] = std::time(nullptr);

    for (const auto& [uuid, node] : nodes_) {
        if (node.is_deleted) continue;

        YAML::Node obj;
        obj["id"] = uuid;
        obj["type"] = node.get_top_label();

        obj["location"]["x"] = node.pose.position.x();
        obj["location"]["y"] = node.pose.position.y();

        double trace = node.pose.covariance.trace();
        if (trace < 0.1) obj["spatial_confidence"] = "high";
        else if (trace < 1.0) obj["spatial_confidence"] = "medium";
        else obj["spatial_confidence"] = "low";

        root["scene_context"]["objects"].push_back(obj);
    }

    std::stringstream ss;
    ss << root;
    return ss.str();
}

} // namespace r2r::semantic
