/**
 * @file signal_waiter.cpp
 * @brief signal waiter achieved
 */

#include <r2r/core/signal_waiter.hpp>
#include <spdlog/spdlog.h>
#include <set>

namespace r2r {
namespace core {

nlohmann::json SignalWaiter::wait_signal(const std::string& signal_name, int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);

    auto deadline = (timeout_ms < 0)
        ? std::chrono::time_point<std::chrono::steady_clock>::max()
        : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    while (true) {
        // Check Cancel
        if (cancelled_) {
            throw CancelError("Task cancelled");
        }

        // Check if the signal has arrived.
        if (!signal_queue_[signal_name].empty()) {
            auto signal_data = signal_queue_[signal_name].front();
            signal_queue_[signal_name].pop();

            // Returns objects containing data and metadata
            nlohmann::json result;
            result["data"] = signal_data.data;
            result["metadata"] = signal_data.metadata.to_json();
            return result;
        }

        // Waiting for signal (blockage, release CPU)
        if (timeout_ms < 0) {
            cv_.wait(lock);
        } else {
            auto status = cv_.wait_until(lock, deadline);
            if (status == std::cv_status::timeout) {
                throw TimeoutError("Timeout waiting for signal: " + signal_name);
            }
        }
    }
}

std::pair<std::string, nlohmann::json> SignalWaiter::wait_any_signal(
    const std::vector<std::string>& signal_names,
    int timeout_ms) {

    std::unique_lock<std::mutex> lock(mutex_);

    auto deadline = (timeout_ms < 0)
        ? std::chrono::time_point<std::chrono::steady_clock>::max()
        : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    while (true) {
        // Check Cancel
        if (cancelled_) {
            throw CancelError("Task cancelled");
        }

        // Check if any signals have arrived.
        for (const auto& name : signal_names) {
            if (!signal_queue_[name].empty()) {
                auto signal_data = signal_queue_[name].front();
                signal_queue_[name].pop();

                nlohmann::json result;
                result["data"] = signal_data.data;
                result["metadata"] = signal_data.metadata.to_json();

                return {name, result};
            }
        }

        // Wait for the signal.
        if (timeout_ms < 0) {
            cv_.wait(lock);
        } else {
            auto status = cv_.wait_until(lock, deadline);
            if (status == std::cv_status::timeout) {
                std::string names_str;
                for (size_t i = 0; i < signal_names.size(); i++) {
                    if (i > 0) names_str += ", ";
                    names_str += signal_names[i];
                }
                throw TimeoutError("Timeout waiting for any of: " + names_str);
            }
        }
    }
}

std::map<std::string, nlohmann::json> SignalWaiter::wait_all_signals(
    const std::vector<std::string>& signal_names,
    int timeout_ms) {

    std::unique_lock<std::mutex> lock(mutex_);

    auto deadline = (timeout_ms < 0)
        ? std::chrono::time_point<std::chrono::steady_clock>::max()
        : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

    std::map<std::string, nlohmann::json> collected;
    std::set<std::string> remaining_signals(signal_names.begin(), signal_names.end());

    while (!remaining_signals.empty()) {
        // Check Cancel
        if (cancelled_) {
            throw CancelError("Task cancelled");
        }

        // Collecting incoming signals
        for (auto it = remaining_signals.begin(); it != remaining_signals.end(); ) {
            const auto& name = *it;
            if (!signal_queue_[name].empty()) {
                auto signal_data = signal_queue_[name].front();
                signal_queue_[name].pop();

                nlohmann::json result;
                result["data"] = signal_data.data;
                result["metadata"] = signal_data.metadata.to_json();

                collected[name] = result;
                it = remaining_signals.erase(it);
            } else {
                ++it;
            }
        }

        if (remaining_signals.empty()) {
            return collected;
        }

        // Wait for the signal.
        if (timeout_ms < 0) {
            cv_.wait(lock);
        } else {
            auto status = cv_.wait_until(lock, deadline);
            if (status == std::cv_status::timeout) {
                std::string names_str;
                for (auto it = remaining_signals.begin(); it != remaining_signals.end(); ++it) {
                    if (it != remaining_signals.begin()) names_str += ", ";
                    names_str += *it;
                }
                throw TimeoutError("Timeout waiting for signals: " + names_str);
            }
        }
    }

    return collected;
}

void SignalWaiter::deliver_signal(const std::string& signal_name,
                                  const nlohmann::json& data,
                                  const SignalMessage& metadata) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Record to Queue
    SignalData signal_data;
    signal_data.data = data;
    signal_data.metadata = metadata;
    signal_queue_[signal_name].push(signal_data);

    // Record to History
    signal_log_.push_back(metadata);

    // Log Output
    spdlog::debug("[SignalWaiter] Received signal '{}' from {}.{} (UUID: {})",
                 signal_name,
                 metadata.from_step, metadata.from_signal,
                 metadata.signal_uuid.substr(0, 8));

    // Wake up all those who wait
    cv_.notify_all();
}

void SignalWaiter::cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    cv_.notify_all();
}

std::vector<SignalMessage> SignalWaiter::get_signal_log() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return signal_log_;
}

} // namespace core
} // namespace r2r
