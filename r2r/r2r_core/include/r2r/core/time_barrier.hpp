#pragma once

/**
 * @file time_barrier.hpp
 * @brief Cluster Barrier: Waiting for an absolute moment, a named signal or multiple nodes to meet.
 *
 * wait_until is waiting for cluster time, wait_for is waiting for a name signal, barrier is waiting for a specified number of nodes.
 * wait_until cyclical correction time allows the waiting process to synchronize changes in offset over time.
 */

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <functional>
#include <vector>

namespace r2r::transport {
class ITransportLayer;
}

namespace r2r::core {

class R2RContext;

/**
 * @brief, the unified results of the three waiting orders.
 *
 * Bring out "targets/ actual / deviations / real time-consuming" deliberately. Just go back to the bool.
 * The user can't distinguish between " barrier working normal " and ". It just happens to be short-lived " -- and skew_us and
 * The waited_us inconsistency is evidence that the time school is on its way.
 */
struct BarrierResult {
    bool reached = false;   // Whether or not (false = timeout or damon stop)
    std::string reason;     // Reasons for non-accomplishment, or description of the manner in which this was achieved

    int64_t target_us = 0;  // Target cluster time (only meaningful)
    int64_t actual_us = 0;  // The cluster time when the block is lifted.
    int64_t skew_us = 0;    // Actual - target, sleep precision (positive = late)

    // The real time, taken from steady_clock. ** cannot be counted by ** using cluster time differentials:
    // Cluster time is subject to correction while waiting, and it is wrong to use " to calculate ".
    // waited_us, on the other hand, is not consistent with the cluster time ) at the time of (target -'s entry.
    // And that's exactly what happened on the way to waiting -- that's measurable evidence, not noise.
    int64_t waited_us = 0;

    bool retargeted = false;  // Waiting for cluster time to pass

    // The upper limit of the barrier is the quality of time synchronization.
    // Both at false " cluster time " only makes sense in this node -- it has to be seen by the caller.
    bool ntp_authority = false;
    bool cluster_synced = false;

    // Signal waiting.
    bool latched = false;       // The signal was in the account book at the time of entry.
    int64_t latched_ago_us = 0; // How long ago did the signal arrive?

    // Multinodes meet.
    size_t expected = 0;
    std::vector<std::string> arrived;
    std::vector<std::string> missing;
    size_t pruned_stale = 0;    // Last round of obsolete arrivals cleared when entering
};

class TimeBarrier {
public:
    TimeBarrier(std::shared_ptr<R2RContext> context,
                std::shared_ptr<r2r::transport::ITransportLayer> transport);
    ~TimeBarrier();

    TimeBarrier(const TimeBarrier&) = delete;
    TimeBarrier& operator=(const TimeBarrier&) = delete;

    /**
     * @brief, WAIT FOR SOME CLASS TIME.
     * @param target_us Target Time (cluster time, microseconds epoch)
     *
     * Return to reached=true immediately after target has passed and give skew_us a late arrival rate -
     * It's more "crucial" but harder to use: the caller almost always wants to continue, and it needs to know how late it is.
     */
    BarrierResult wait_until(int64_t target_us, const std::function<bool()>& cancelled = {});

    /**
     * @brief et al. for a named signal (from any cluster node)
     *
     * If the signal is followed by `@ time ` suffix (form of the `trigger` command), the moment of containment will be removed.
     * It's the ** time **, not the time the signal arrived -- so the nodes recovered at the same cluster time.
     * Instead of getting back to each other at the moment they received the message. That's what the trigger was trying to do.
     */
    BarrierResult wait_for_signal(const std::string& name, int64_t timeout_us,
                                  const std::function<bool()>& cancelled = {});

    /**
     * @brief waits for the N nodes to come in.
     * @param excluded number of participants; pass 0 for "all currently known nodes" (peers + yourself)
     */
    BarrierResult barrier(const std::string& name, size_t expected, int64_t timeout_us, const std::function<bool()>& cancelled = {});

    /// Access to the cluster signal bus. Daemon receives every signal that comes in.
    void on_signal(const std::string& uuid, bool ok, const std::string& src);

    /// Wake up all those waiting and refuse to wait any later (call when daemon closes)
    void stop();

    /// One-time waiting limit. Over and above it is almost always miswritten by parameters (like microseconds).
    static constexpr int64_t kMaxWaitUs = 24LL * 3600 * 1000 * 1000;

    /// Removes the name and moment of the `name@target_us`. target sets the 0 when there is no `@`.
    static std::string split_signal_time(const std::string& uuid, int64_t* target_us);

    /// The barrier reaches the signal name of the bulletin, in the form of `__barrier__/<name>/<uuid>`
    static std::string barrier_signal_name(const std::string& name,
                                           const std::string& uuid);
    /// parse the pattern above;does not match to return
    static bool parse_barrier_signal(const std::string& sig, std::string* name,
                                     std::string* uuid);

private:
    // Query the particle size. It only affects the "how often to detect the time correction" and does not affect the final accuracy --
    // The end of the paragraph is the exact sleep to the target.
    static constexpr int kTickMs = 50;
    // The first announcement may be earlier than the other side to enter the barrier (even earlier than it is).
    // daemon Builder, only once will make each other never count us.
    static constexpr int kAnnounceIntervalMs = 500;

    // General hibernation while waiting: interrupted by stop(), by tick fraction
    // @return false means interrupted by stop()
    bool sleep_tick(std::unique_lock<std::mutex>& lock, int64_t max_us);

    void fill_time_authority(BarrierResult& r) const;
    int64_t now_us() const;

    std::shared_ptr<R2RContext> context_;
    std::shared_ptr<r2r::transport::ITransportLayer> transport_;
    std::string local_uid_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> stopping_{false};

    struct SignalState {
        bool latched = false;      // The signal arrived, but no one was waiting.
        int64_t latched_at_us = 0; // Time of arrival (cluster time)
        int64_t release_us = 0;    // `@ at ` at the moment of release, 0= at the moment of release.
        uint64_t seq = 0;          // The number of arrivals, the waiter's judgment is based on it. "That's when I waited."
        size_t waiters = 0;
    };
    // The account book has to last: the signal may well have arrived earlier than the wait_for (this is normal in the distribution)
    // It's not a border situation. If you don't leave a book, it's a race to start first.
    std::map<std::string, SignalState> signals_;

    struct BarrierState {
        // Node uuid -> arrives at the time (cluster time).
        // The name of the barrier will be reused and the second run of the same name will be "all" immediately if it accumulates unconditionally.
        std::map<std::string, int64_t> arrivals;
    };
    std::map<std::string, BarrierState> barriers_;
};

}  // namespace r2r::core
