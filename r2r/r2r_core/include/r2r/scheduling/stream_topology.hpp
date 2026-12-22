#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace r2r::scheduling {

enum class StreamInputMode { Partitioned, Broadcast };

struct StreamRoute {
    uint64_t generation = 0;
    std::string aggregator;
    std::vector<std::string> instances;
    std::vector<std::string> draining;
    std::string recovery_peer;
};

// Describes the data-plane topology of a replicated stream service. It is
// intentionally independent of the coordinator transport: the elected
// aggregator owns data-plane routing, while the coordinator commits membership
// generations after workers report that their service resources are ready.
class StreamTopology {
public:
    explicit StreamTopology(std::string root) : root_(std::move(root)) {
        if (root_.empty()) throw std::invalid_argument("stream topology root is required");
    }

    void prepare(const std::string& instance) {
        require_id(instance);
        if (active_.count(instance)) return;
        preparing_.insert(instance);
    }

    StreamRoute ready(const std::string& instance) {
        if (!preparing_.erase(instance) && !active_.count(instance))
            throw std::logic_error("stream instance was not prepared");
        const bool changed = active_.insert(instance).second;
        if (changed) ready_order_.push_back(instance);
        if (aggregator_.empty()) aggregator_ = instance;
        if (changed) ++generation_;
        return route();
    }

    void route_compute_to(const std::string& target) {
        if (!target.empty() && (!active_.count(target) || draining_.count(target)))
            throw std::invalid_argument("Stream compute target must be an active replica");
        if (compute_target_ != target) {
            compute_target_ = target;
            ++generation_;
        }
    }

    const std::string& compute_target() const { return compute_target_; }

    StreamRoute begin_remove(const std::string& instance) {
        if (!active_.count(instance)) throw std::invalid_argument("stream instance is not active");
        if (draining_.insert(instance).second) ++generation_;
        return route();
    }

    StreamRoute remove_drained(const std::string& instance) {
        if (!draining_.count(instance)) throw std::logic_error("stream instance is not draining");
        active_.erase(instance);
        if (compute_target_ == instance) compute_target_.clear();
        draining_.erase(instance);
        if (aggregator_ == instance) {
            aggregator_.clear();
            for (const auto& ready : ready_order_) {
                if (active_.count(ready) && !draining_.count(ready)) {
                    aggregator_ = ready;
                    break;
                }
            }
        }
        ready_order_.erase(std::remove(ready_order_.begin(), ready_order_.end(), instance), ready_order_.end());
        ++generation_;
        return route();
    }

    StreamRoute route() const {
        StreamRoute value;
        value.generation = generation_;
        value.aggregator = aggregator_;
        for (const auto& instance : active_) {
            if (!draining_.count(instance)) value.instances.push_back(instance);
            else value.draining.push_back(instance);
        }
        for (const auto& id : ready_order_) {
            if (id != aggregator_ && active_.count(id) && !draining_.count(id)) {
                value.recovery_peer = id;
                break;
            }
        }
        return value;
    }

    const std::vector<std::string>& ready_order() const { return ready_order_; }
    void restore(uint64_t generation, const std::string& aggregator, const std::string& target,
                 const std::vector<std::string>& order, const std::vector<std::string>& draining) {
        for (const auto& id:order) require_id(id);
        const std::set<std::string> active(order.begin(),order.end()), removed(draining.begin(),draining.end());
        if (active.size()!=order.size() || removed.size()!=draining.size() ||
            !std::includes(active.begin(),active.end(),removed.begin(),removed.end()) ||
            (!active.empty() && aggregator.empty()) || (!aggregator.empty() && !active.count(aggregator)) ||
            (!target.empty() && !active.count(target)) || removed.count(aggregator) || removed.count(target))
            throw std::invalid_argument("invalid recovered Stream topology");
        active_=active;draining_=removed;
        aggregator_=aggregator;compute_target_=target;ready_order_=order;generation_=generation;
    }

    std::string ingress_topic(const std::string& port) const {
        require_id(port);
        return root_ + "/ingress/" + port;
    }

    std::string replica_input_topic(const std::string& instance, const std::string& port) const {
        require_id(instance); require_id(port);
        return root_ + "/g" + std::to_string(generation_) + "/replica/" + instance + "/in/" + port;
    }

    std::string replica_output_topic(const std::string& instance, const std::string& port) const {
        require_id(instance); require_id(port);
        return root_ + "/g" + std::to_string(generation_) + "/replica/" + instance + "/out/" + port;
    }

    std::string egress_topic(const std::string& port) const {
        require_id(port);
        return root_ + "/egress/" + port;
    }

    static std::vector<std::string> select(StreamInputMode mode,
                                            const std::string& partition_key,
                                            const std::vector<std::string>& instances) {
        if (instances.empty()) return {};
        auto ordered = instances;
        std::sort(ordered.begin(), ordered.end());
        ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());
        if (mode == StreamInputMode::Broadcast) return ordered;
        if (partition_key.empty()) throw std::invalid_argument("partitioned stream requires a key");
        // Rendezvous hashing minimizes reassignment when the active set changes.
        auto score = [&](const std::string& id) {
            return std::hash<std::string>{}(partition_key + "|" + id);
        };
        const auto selected = *std::max_element(ordered.begin(), ordered.end(),
            [&](const auto& left, const auto& right) {
                const auto l = score(left), r = score(right);
                return l == r ? left > right : l < r;
            });
        return {selected};
    }

private:
    static void require_id(const std::string& value) {
        if (value.empty() || value.size() > 128 ||
            value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos)
            throw std::invalid_argument("invalid stream topology identifier");
    }
    std::string root_, aggregator_, compute_target_;
    uint64_t generation_ = 0;
    std::set<std::string> active_, preparing_, draining_;
    std::vector<std::string> ready_order_;
};

} // namespace r2r::scheduling
