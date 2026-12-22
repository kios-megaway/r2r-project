#pragma once

#include "r2r/types.hpp"
#include "r2r/core/r2r_context.hpp"
#include "r2r/core/manifest_parser.hpp"
#include <vector>
#include <string>

namespace r2r::collab {

using r2r::core::Capability;

// Task preference list
enum class TaskPreference { BALANCED, SPEED, ACCURACY, ENERGY };

// [ has removed ] StsaWeights ( from the types.hpp definition of )

// Match Result Details
struct MatchResult {
    double score = 0.0;
    std::string impl_name;
    std::string profile_name;
};

class StsaBidder {
public:
    // Use r2r: :collab: :StsaWeights from types.hpp
    explicit StsaBidder(r2r::core::R2RContext& context, const StsaWeights& weights = StsaWeights{});

    void set_hardware_params(double fp16_tflops, double comm_range_phy);

    MatchResult calculate_bid(const TaskRequest& request,
                              const ResourceStatus& my_res,
                              const LinkState& link);

private:
    MatchResult check_constraints_and_score(const TaskRequest& task,
                                            const Capability& cap,
                                            const r2r::ResourceStatus& current_status);

    double calc_latency_utility(double rtt, double compute_time, double queue_time);
    double calc_energy_utility(double current_soc, double task_energy);
    double calc_semantic_utility(const std::vector<std::string>& task_tags, bool is_hot_start);
    double calc_mobility_utility(const LinkState& link, double total_time);
    double calc_reliability_utility(const LinkState& link);

private:
    r2r::core::R2RContext& context_;
    StsaWeights weights_;
    double hardware_fp16_tflops_ = 10.0;
    double hardware_comm_range_ = 100.0;

    const double BATTERY_SAFE_THRESHOLD = 0.15;
    const double LAMBDA_LATENCY = 0.005;
    const double KAPPA_ENERGY = 10.0;
};

} // namespace r2r::collab
