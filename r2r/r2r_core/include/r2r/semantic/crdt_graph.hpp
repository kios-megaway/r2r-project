#pragma once

#include "r2r/types.hpp"
#include <map>
#include <mutex>
#include <optional>
#include <vector>
#include <string>

// Change namespace to r2r::semantic (L2 Layer)
namespace r2r::semantic {

/**
 * @brief L2 semantic core: Probability enhancement CRDT scale
 * In response to the White Paper 4.1 section, maintain a unified state of faith across the network.
 */
class CrdtGraph {
public:
    explicit CrdtGraph(const std::string& local_node_id);

    // --- Core Operations ---
    bool merge_node(const r2r::SceneNode& remote_node);
    void update_local(const r2r::SceneNode& node);

    // --- Query and View ---
    std::optional<r2r::SceneNode> get_node(const std::string& uuid) const;
    std::vector<r2r::SceneNode> get_all_nodes() const;
    std::string export_cognitive_view_yaml() const;

private:
    bool merge_topology(r2r::SceneNode& local, const r2r::SceneNode& remote);
    bool merge_semantic(r2r::SceneNode& local, const r2r::SceneNode& remote);
    bool merge_spatial(r2r::SceneNode& local, const r2r::SceneNode& remote);

    bool vector_clock_dominates(const r2r::VectorClock& ca, const r2r::VectorClock& cb) const;

private:
    std::string local_id_;
    std::map<std::string, r2r::SceneNode> nodes_;
    mutable std::mutex mutex_;
};

} // namespace r2r::semantic
