#include "r2r/core/time_barrier.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>

#include "r2r/core/r2r_context.hpp"
#include "r2r/transport/transport_layer.hpp"

namespace r2r::core {

namespace {
constexpr char kBarrierPrefix[] = "__barrier__/";

// = 3 double-notation interval.
//
// Why it is needed: the name of the barrier will be reused (the same task runs twice, or CLI knocks twice).
// If the record of arrival adds up unconditionally, the " will enter the second round and arrive at the " -- the barrier will be silently lost.
// And it looks perfectly normal, it's the worst class of bug.
//
// Why "live" instead of "empty when entering the barrier": the opposite ** to ** is the normal pattern in the distribution.
// It's not a border situation. Clearing up when you enter will throw out the legal early arrivals together, and whoever gets there first becomes a race.
// The waiting node is replayed every 500 ms, so the "waiting" node will continue.
// Refresh; only the nodes that have left the barrier (achievement or timeout) are old. There is a basis for cutting.
constexpr int64_t kArrivalTtlUs = 3LL * 500 * 1000;
}  // namespace

TimeBarrier::TimeBarrier(std::shared_ptr<R2RContext> context,
                         std::shared_ptr<r2r::transport::ITransportLayer> transport)
    : context_(std::move(context)), transport_(std::move(transport)) {
    if (context_) local_uid_ = context_->manifest().uuid;
    spdlog::info("[Barrier] 集群屏障已就绪 (node={})", local_uid_);
}

TimeBarrier::~TimeBarrier() { stop(); }

int64_t TimeBarrier::now_us() const {
    if (context_) return context_->time().get_time_us();
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void TimeBarrier::fill_time_authority(BarrierResult& r) const {
    if (!context_) return;
    r.ntp_authority = context_->time().is_ntp_synced();
    r.cluster_synced = context_->time().is_cluster_synced();
}

std::string TimeBarrier::split_signal_time(const std::string& uuid, int64_t* target_us) {
    if (target_us) *target_us = 0;
    auto at = uuid.find('@');
    if (at == std::string::npos) return uuid;
    try {
        int64_t t = std::stoll(uuid.substr(at + 1));
        if (target_us) *target_us = t;
    } catch (...) {
        // The suffix is not a number -- don't swallow the signal as part of the name.
        return uuid;
    }
    return uuid.substr(0, at);
}

std::string TimeBarrier::barrier_signal_name(const std::string& name,
                                             const std::string& uuid) {
    // ** is not ** with time stamp: bulletins are replayed every 500ms, and dispatchers weigh the signal uuid
    // (processed_signals_) The name with the time stamp will give the assembly a chance to grow.
    // When you get to the point where it's locally received, the replay will naturally refresh it.
    return std::string(kBarrierPrefix) + name + "/" + uuid;
}

bool TimeBarrier::parse_barrier_signal(const std::string& sig, std::string* name,
                                       std::string* uuid) {
    const size_t plen = sizeof(kBarrierPrefix) - 1;
    if (sig.size() <= plen || sig.compare(0, plen, kBarrierPrefix) != 0) return false;
    // In the last** ** `/' division, the barrier itself may contain '/ ' (node uuid not)
    auto slash = sig.rfind('/');
    if (slash == std::string::npos || slash <= plen) return false;
    if (name) *name = sig.substr(plen, slash - plen);
    if (uuid) *uuid = sig.substr(slash + 1);
    return true;
}

bool TimeBarrier::sleep_tick(std::unique_lock<std::mutex>& lock, int64_t max_us) {
    if (stopping_.load()) return false;
    auto slice = std::min<int64_t>(max_us, static_cast<int64_t>(kTickMs) * 1000);
    if (slice > 0) cv_.wait_for(lock, std::chrono::microseconds(slice));
    return !stopping_.load();
}

// =============================================================================
// wait_until - until some cluster time
// =============================================================================

BarrierResult TimeBarrier::wait_until(int64_t target_us, const std::function<bool()>& cancelled) {
    BarrierResult r;
    r.target_us = target_us;
    fill_time_authority(r);

    auto steady_start = std::chrono::steady_clock::now();
    auto elapsed_us = [&steady_start]() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - steady_start)
            .count();
    };

    if (stopping_.load() || (cancelled && cancelled())) {
        r.actual_us = now_us();
        r.reason = "daemon 正在停止";
        return r;
    }

    int64_t entry_offset = context_ ? context_->time().get_offset_us() : 0;
    int64_t entry_now = now_us();

    // Target passed: Direct return succeeded and lateness placed in skew_us.
    // Mistakes are harder to use than "'s strict " -- the caller almost always wants to continue, and what he needs is how much " is behind ".
    if (entry_now >= target_us) {
        r.reached = true;
        r.actual_us = entry_now;
        r.skew_us = entry_now - target_us;
        r.waited_us = 0;
        r.reason = "目标时刻已过（迟 " + std::to_string(r.skew_us) + " us）";
        return r;
    }

    if (target_us - entry_now > kMaxWaitUs) {
        r.actual_us = entry_now;
        r.reason = "目标时刻距今超过 24 小时，疑似单位写错（应为微秒 epoch）";
        return r;
    }

    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        int64_t now = now_us();
        int64_t remaining = target_us - now;
        if (remaining <= 0) break;

        if (context_) {
            int64_t off = context_->time().get_offset_us();
            if (off != entry_offset) {
                // This is the reason why the tick questions exist:
                // One-time sleep_for(target - now) realization would completely miss a offset.
                spdlog::info("[Barrier] wait_until 途中时间被校正: offset {} -> {} us，剩余等待已重算",
                             entry_offset, off);
                entry_offset = off;
                r.retargeted = true;
            }
        }

        // The end of the section accurately sleeps to the target, so the tick particle size of the 50ms does not affect the final accuracy -
        // It only determines how often " will detect the correction of ".
        int64_t slice = remaining <= static_cast<int64_t>(kTickMs) * 1000
                            ? remaining
                            : static_cast<int64_t>(kTickMs) * 1000;
        if ((cancelled && cancelled()) || !sleep_tick(lock, slice)) {
            r.actual_us = now_us();
            r.waited_us = elapsed_us();
            r.reason = "被 daemon 停止打断";
            return r;
        }
    }

    r.reached = true;
    r.actual_us = now_us();
    r.skew_us = r.actual_us - target_us;
    r.waited_us = elapsed_us();
    fill_time_authority(r);
    r.reason = "已到达目标集群时刻";
    return r;
}

// =============================================================================
// wait_for_signal - for a named signal
// =============================================================================

BarrierResult TimeBarrier::wait_for_signal(const std::string& name, int64_t timeout_us, const std::function<bool()>& cancelled) {
    BarrierResult r;
    fill_time_authority(r);

    auto steady_start = std::chrono::steady_clock::now();
    auto elapsed_us = [&steady_start]() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - steady_start)
            .count();
    };

    if (timeout_us <= 0) timeout_us = 30LL * 1000 * 1000;
    timeout_us = std::min(timeout_us, kMaxWaitUs);

    int64_t release_us = 0;
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopping_.load() || (cancelled && cancelled())) {
        r.actual_us = now_us();
        r.reason = "daemon 正在停止";
        return r;
    }

    auto& st = signals_[name];
    st.waiters++;

    if (st.latched) {
        // The signal arrives first, waits later. It's normal, not border, in the distribution, so the account book has to...
        // Protracted reservation -- otherwise whoever starts first becomes a race.
        r.latched = true;
        r.latched_ago_us = now_us() - st.latched_at_us;
        release_us = st.release_us;
        spdlog::info("[Barrier] 信号 '{}' 已在账本中（{} us 前到达），无需阻塞", name,
                     r.latched_ago_us);
    } else {
        uint64_t seen = st.seq;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us);
        while (signals_[name].seq == seen && !stopping_.load() && !(cancelled && cancelled())) {
            const auto wake = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(kTickMs));
            cv_.wait_until(lock, wake);
            if (std::chrono::steady_clock::now() >= deadline && signals_[name].seq == seen) {
                signals_[name].waiters--;
                r.actual_us = now_us();
                r.waited_us = elapsed_us();
                r.reason = "等待信号 '" + name + "' 超时";
                return r;
            }
        }
        if (stopping_.load() || (cancelled && cancelled())) {
            signals_[name].waiters--;
            r.actual_us = now_us();
            r.waited_us = elapsed_us();
            r.reason = "被 daemon 停止打断";
            return r;
        }
        release_us = signals_[name].release_us;
    }
    signals_[name].waiters--;
    lock.unlock();

    if (release_us > 0) {
        // Signal belt `@ time ` suffix (form of `trigger` command): The nodes are the same as **
        // Cluster recovery occurs at the moment ** recovers, rather than at the moment they receive the message. This is exactly what trigger is doing.
        // It was meant to be the interface between the barrier and time.
        spdlog::info("[Barrier] 信号 '{}' 带目标时刻 {} us，继续等到该时刻", name, release_us);
        auto tr = wait_until(release_us, cancelled);
        tr.latched = r.latched;
        tr.latched_ago_us = r.latched_ago_us;
        tr.waited_us = elapsed_us();
        tr.reason = tr.reached ? ("信号 '" + name + "' 已收到，并对齐到目标时刻")
                              : ("信号 '" + name + "' 已收到，但对齐时刻失败: " + tr.reason);
        return tr;
    }

    r.reached = true;
    r.actual_us = now_us();
    r.waited_us = elapsed_us();
    fill_time_authority(r);
    r.reason = "收到信号 '" + name + "'";
    return r;
}

// =============================================================================
// barrier - wait for the N nodes to be completed
// =============================================================================

BarrierResult TimeBarrier::barrier(const std::string& name, size_t expected,
                                   int64_t timeout_us, const std::function<bool()>& cancelled) {
    BarrierResult r;
    fill_time_authority(r);

    auto steady_start = std::chrono::steady_clock::now();
    auto elapsed_us = [&steady_start]() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - steady_start)
            .count();
    };

    if (timeout_us <= 0) timeout_us = 30LL * 1000 * 1000;
    timeout_us = std::min(timeout_us, kMaxWaitUs);

    // Expected=0 means "all currently known nodes". Perers are heart beat views and may confiscate the whole --
    // This is therefore a convenient default, and the formal usage should be given a significant amount.
    if (expected == 0) {
        size_t peers = transport_ ? transport_->get_peers().size() : 0;
        expected = peers + 1;
        spdlog::info("[Barrier] '{}' 未指定参与方数量，按当前已知节点数 {} 计", name, expected);
    }
    r.expected = expected;

    std::string announce = barrier_signal_name(name, local_uid_);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& st = barriers_[name];
        int64_t now = now_us();
        for (auto it = st.arrivals.begin(); it != st.arrivals.end();) {
            if (now - it->second > kArrivalTtlUs) {
                it = st.arrivals.erase(it);
                r.pruned_stale++;
            } else {
                ++it;
            }
        }
        if (r.pruned_stale > 0) {
            spdlog::info("[Barrier] '{}' 清掉 {} 条陈旧到达记录（上一轮残留）", name,
                         r.pruned_stale);
        }
    }

    // Immediately announce, and then replay every 500ms.
    // Not once: the first announcement may be earlier than the other end of the barrier, or even before it is completed by the chaining.
    // That way each other will never count us, and both sides will be out of time -- and there's no reason.
    if (transport_) transport_->broadcast_signal(announce, true);

    std::unique_lock<std::mutex> lock(mutex_);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us);
    auto next_announce = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(kAnnounceIntervalMs);

    auto live_arrived = [&]() {
        std::vector<std::string> out{local_uid_};  // I'm sure I'm here.
        int64_t now = now_us();
        for (const auto& [uid, ts] : barriers_[name].arrivals) {
            if (uid == local_uid_) continue;
            if (now - ts <= kArrivalTtlUs) out.push_back(uid);
        }
        return out;
    };

    while (true) {
        auto arrived = live_arrived();
        if (arrived.size() >= expected) {
            r.reached = true;
            r.arrived = arrived;
            r.actual_us = now_us();
            r.waited_us = elapsed_us();
            fill_time_authority(r);
            r.reason = "全部 " + std::to_string(expected) + " 个节点已到齐";
            lock.unlock();
            // After we have reached a date, we can announce again that the nodes may start a little later than we do.
            // If we keep quiet about this, its TTL will cut us off.
            if (transport_) transport_->broadcast_signal(announce, true);
            return r;
        }

        if (stopping_.load() || (cancelled && cancelled())) {
            r.arrived = arrived;
            r.actual_us = now_us();
            r.waited_us = elapsed_us();
            r.reason = "被 daemon 停止打断";
            return r;
        }

        auto now_steady = std::chrono::steady_clock::now();
        if (now_steady >= deadline) {
            r.arrived = arrived;
            r.actual_us = now_us();
            r.waited_us = elapsed_us();
            if (transport_) {
                for (const auto& p : transport_->get_peers()) {
                    if (std::find(arrived.begin(), arrived.end(), p.uuid) == arrived.end()) {
                        r.missing.push_back(p.uuid);
                    }
                }
            }
            r.reason = "屏障 '" + name + "' 超时：到 " + std::to_string(arrived.size()) +
                       "/" + std::to_string(expected);
            return r;
        }

        if (now_steady >= next_announce) {
            lock.unlock();
            if (transport_) transport_->broadcast_signal(announce, true);
            lock.lock();
            next_announce = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(kAnnounceIntervalMs);
            continue;
        }

        auto wake = std::min(deadline, next_announce);
        cv_.wait_until(lock, std::min(wake, std::chrono::steady_clock::now() + std::chrono::milliseconds(kTickMs)));
    }
}

// =============================================================================
// Signal entrance.
// =============================================================================

void TimeBarrier::on_signal(const std::string& uuid, bool ok, const std::string& src) {
    std::string bname, buid;
    if (parse_barrier_signal(uuid, &bname, &buid)) {
        std::lock_guard<std::mutex> lock(mutex_);
        // Override writing instead of just first recording: TTL can be distinguished when replaying
        // " is still waiting for " from the last round of " and ".
        barriers_[bname].arrivals[buid] = now_us();
        cv_.notify_all();
        spdlog::debug("[Barrier] '{}' 收到节点 {} 的到达公告", bname, buid);
        return;
    }

    if (!ok) return;  // Failure signal does not release waiting.

    int64_t release_us = 0;
    std::string name = split_signal_time(uuid, &release_us);

    std::lock_guard<std::mutex> lock(mutex_);
    auto& st = signals_[name];
    st.latched = true;
    st.latched_at_us = now_us();
    st.release_us = release_us;
    st.seq++;
    cv_.notify_all();
    spdlog::debug("[Barrier] 信号 '{}' 已记账 (src={}, release={} us, waiters={})", name, src,
                  release_us, st.waiters);
}

void TimeBarrier::stop() {
    stopping_.store(true);
    std::lock_guard<std::mutex> lock(mutex_);
    cv_.notify_all();
}

}  // namespace r2r::core
