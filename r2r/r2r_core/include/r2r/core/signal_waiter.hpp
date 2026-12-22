/**
 * @file signal_waiter.hpp
 * @brief signal waiter (C++ version)
 *
 * Provide efficient signal waiting mechanisms, use condition variables to block waiting, and do not occupy CPU resources.
 */

#pragma once

#include <r2r/core/signal_message.hpp>
#include <condition_variable>
#include <mutex>
#include <map>
#include <queue>
#include <chrono>
#include <stdexcept>

namespace r2r {
namespace core {

/**
 * @brief overtime anomaly
 */
class TimeoutError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/**
 * @brief Cancel anomalies
 */
class CancelError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/**
 * @brief signal waiter
 *
 * For waiting signals in C++'s primitive, blockage for low resource occupancy using condition variables.
 */
class SignalWaiter {
public:
    SignalWaiter() = default;
    ~SignalWaiter() = default;

    // No copy allowed
    SignalWaiter(const SignalWaiter&) = delete;
    SignalWaiter& operator=(const SignalWaiter&) = delete;

    /**
     * @brief awaits a single signal
     * @param signal_name signal name
     * @param timeout_ms timeout (ms), -1 means unlimited waiting
     * @return signal carries data
     * @throws TimeoutError waiting for timeout
     * @throws CancelError task cancelled.
     */
    nlohmann::json wait_signal(const std::string& signal_name, int timeout_ms = -1);

    /**
     * @brief Waits for any of the multiple signals (OR)
     * @param signature_names List of signal names
     * @param timeout_ms timeout (ms)
     * @return (signal_name, data)
     */
    std::pair<std::string, nlohmann::json> wait_any_signal(
        const std::vector<std::string>& signal_names,
        int timeout_ms = -1);

    /**
     * @brief waiting for all signals to arrive (AND)
     * @param signature_names List of signal names
     * @param timeout_ms timeout (ms)
     * @return {signal_name: data, ...}
     */
    std::map<std::string, nlohmann::json> wait_all_signals(
        const std::vector<std::string>& signal_names,
        int timeout_ms = -1);

    /**
     * @brief delivery signal (as called externally)
     * @param signal_name signal name
     * @param data signal data
     * @param metadata Signal Metadata
     */
    void deliver_signal(const std::string& signal_name,
                       const nlohmann::json& data,
                       const SignalMessage& metadata);

    /**
     * @brief Cancel All Waiting
     */
    void cancel();

    /**
     * @brief Retrieving signal history
     */
    std::vector<SignalMessage> get_signal_log() const;

private:
    struct SignalData {
        nlohmann::json data;
        SignalMessage metadata;
    };

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::map<std::string, std::queue<SignalData>> signal_queue_;
    std::vector<SignalMessage> signal_log_;
    bool cancelled_ = false;
};

} // namespace core
} // namespace r2r
