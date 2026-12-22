#pragma once

#include <string>
#include <atomic>
#include <mutex>
#include <chrono>
#include <optional>

namespace r2r::core {

// NTP Package Definition
struct NtpPacket {
    uint8_t li_vn_mode;
    uint8_t stratum;
    uint8_t poll;
    uint8_t precision;
    uint32_t root_delay;
    uint32_t root_dispersion;
    uint32_t ref_id;
    uint32_t ref_ts_sec;
    uint32_t ref_ts_frac;
    uint32_t orig_ts_sec;
    uint32_t orig_ts_frac;
    uint32_t recv_ts_sec;
    uint32_t recv_ts_frac;
    uint32_t trans_ts_sec;
    uint32_t trans_ts_frac;
};

class TimeManager {
public:
    TimeManager();
    ~TimeManager() = default;

    // Retrieving current calibration time
    std::chrono::system_clock::time_point now() const;
    int64_t get_time_us() const;

    // [Soft Sync] Passive calibration: adjusted to the time from the neighbor
    // If I have synchronised through NTP, then soft calibration is ignored.
    void adjust_from_peer(int64_t peer_time_us, int64_t delay_us, bool peer_is_authority);

    // [Hard Sync] Active calibration: Request NTP server
    // Returns offsets after sync (ms), failed to return Nullopt
    std::optional<int64_t> sync_ntp(const std::string& server_host = "pool.ntp.org", int timeout_ms = 1000);

    /**
     * @brief [ cluster hard-synchronized ] applying a correction increment calculated by an authoritative node
     *
     * Why call " incremental " instead of " absolute time "?
     * ----------------------------
     * The system clocks at the nodes are different, and it's wrong to copy the authoritative nodes -- it's just...
     * It's more meaningful than its own system clock. And it's absolutely time for " to become old ": from authoritative nodes.
     * Calculating the time between applications to this node (RPC round-trip, scheduling delays) cannot be accurately deducted on the receiving side.
     *
     * Incremental is not the problem: it means, "How much later is your calibration clock?
     * Whether the clock drifts in the window is negligible (mx window to upper ppm crystallized, negligible),
     * The increase remains valid for some time after the calculation.
     *
     * Different from adjust_from_peer: Here's hard sync - no smoothing, no threshold,
     * It does not skip because this node is already authoritative. It responds to the user’s explicit simultaneous commands, which have been issued by the user.
     * The semantic is that " immediately aligns ", while soft calibration is passive contraction in the heartbeat.
     *
     * @param correction_us needs to add to the current offset increment (which is positive and negative)
     * @param source authoritative node identification, only for logs
     */
    void apply_correction(int64_t correction_us, const std::string& source);

    bool is_ntp_synced() const { return is_ntp_authority_; }

    /**
     * @brief has been hard-synchronized by clusters (as distinct from being directly linked to NTP)
     *
     * is_ntp_synced(): Only the NTP server's node is the source of authority.
     * The nodes that are being synchronized by clusters are still reported in the heartbeat of ntp=false, otherwise it will claim authority from the outside.
     * The other nodes will follow it unconditionally -- and its time is only second-hand.
     */
    bool is_cluster_synced() const { return is_cluster_synced_; }

    int64_t get_offset_us() const { return offset_us_.load(); }

private:
    uint32_t swap_endian(uint32_t val);
    uint64_t ntp_to_epoch_us(uint32_t sec, uint32_t frac);

    /**
     * @brief's only entry for offset: Store local + into the Worker shared channel
     *
     * All places to change offset_us_ must go here. Direct store will make multi-process Python
     * The primitive continues to see old deviations -- the gap is hidden: C++ side is normal, only Python
     * The time stamp is not correct, and no errors are reported.
     */
    void set_offset_us(int64_t offset_us);

private:
    // Time offset (Corrected = System + Offset)
    std::atomic<int64_t> offset_us_{0};

    // Whether or not it has become an authoritative NTP time source (only if the NTP is successful)
    std::atomic<bool> is_ntp_authority_{false};

    // Is_ntp_authority_.
    // To prevent second-hand time from impersonating authority in the heartbeat (see is_cluster_synced comment).
    std::atomic<bool> is_cluster_synced_{false};

    // Smoothing factor
    const double SMOOTHING_FACTOR = 0.2;
    mutable std::mutex mutex_;
};

} // namespace r2r::core
