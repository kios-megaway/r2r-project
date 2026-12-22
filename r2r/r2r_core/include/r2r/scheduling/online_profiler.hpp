#pragma once

#include <Eigen/Core>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace r2r::scheduling {
using Features = Eigen::Matrix<double, 5, 1>;

struct Prediction {
    double mean_ms = 0;
    double sigma_ms = 0;
    double upper_ms = 0;
    uint64_t samples = 0;
};

// Call under the runtime scheduler's mutex. Keys include the resolved primitive
// version, contract and environment; reloads must not reuse another model's fit.
class OnlineProfiler {
public:
    explicit OnlineProfiler(double forgetting = .98, double kappa = 1)
        : forgetting_(forgetting), kappa_(kappa) {
        if (!std::isfinite(forgetting) || forgetting <= 0 || forgetting > 1 ||
            !std::isfinite(kappa) || kappa < 0)
            throw std::invalid_argument("Invalid online profiler parameters");
    }

    void anchor(const std::string& key, double execution_ms) {
        positive(execution_ms);
        models_.insert_or_assign(key, Model(execution_ms));
    }
    bool contains(const std::string& key) const { return models_.count(key) != 0; }
    void clear() { models_.clear(); }
    Prediction predict(const std::string& key, const Features& features) const {
        validate(features);
        const auto it = models_.find(key);
        if (it == models_.end()) return {};
        const auto& model = it->second;
        const double mean = model.anchor_ms * (1 + std::max(0.0, model.weights.dot(features)));
        const double sigma = model.anchor_ms * std::sqrt(std::max(0.0,
            model.residual_variance * (1 + features.dot(model.covariance * features))));
        const double upper=mean+kappa_*sigma;
        if(!std::isfinite(mean) || !std::isfinite(sigma) || !std::isfinite(upper))return {};
        return {mean, sigma, upper, model.samples};
    }
    void observe(const std::string& key, const Features& features, double execution_ms) {
        validate(features);
        positive(execution_ms);
        auto it = models_.find(key);
        if (it == models_.end()) {
            anchor(key, execution_ms);
            it = models_.find(key);
        }
        auto& model = it->second;
        const Features pu = model.covariance * features;
        const double denominator = forgetting_ + features.dot(pu);
        if (!std::isfinite(denominator) || denominator <= 0)
            throw std::runtime_error("Invalid RLS covariance");
        const Features gain = pu / denominator;
        const double residual = std::clamp(execution_ms / model.anchor_ms - 1 - model.weights.dot(features), -5.0, 5.0);
        model.weights = (model.weights + gain * residual).cwiseMax(0).cwiseMin(10);
        model.covariance = ((model.covariance - gain * pu.transpose()) / forgetting_).eval();
        model.covariance = ((model.covariance + model.covariance.transpose()) * .5).eval();
        // Forgetting inflates unexcited directions indefinitely; bound the
        // covariance while preserving its symmetry and positive semidefiniteness.
        const double largest=model.covariance.diagonal().maxCoeff();
        if(largest>1e6)model.covariance*=1e6/largest;
        model.residual_variance = std::max(.0004, .95 * model.residual_variance + .05 * residual * residual);
        ++model.samples;
    }
private:
    static void positive(double n) {
        if (!std::isfinite(n) || n <= 0) throw std::invalid_argument("Duration must be finite and positive");
    }
    static void validate(const Features& features) {
        if (!features.allFinite() || (features.array() < 0).any() || (features.array() > 1e6).any())
            throw std::invalid_argument("Profiler features must be finite and between zero and one million");
    }
    struct Model {
        explicit Model(double anchor) : anchor_ms(anchor) {}
        double anchor_ms;
        Features weights = Features::Zero();
        Eigen::Matrix<double, 5, 5> covariance = Eigen::Matrix<double, 5, 5>::Identity() * 50;
        double residual_variance = .0225;
        uint64_t samples = 0;
    };
    double forgetting_, kappa_;
    std::unordered_map<std::string, Model> models_;
};
}  // namespace r2r::scheduling
