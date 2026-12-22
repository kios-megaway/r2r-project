#include "r2r/core/time_manager.hpp"
#include "r2r/core/worker_time.hpp"
#include <spdlog/spdlog.h>
#include <cstring>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <algorithm>
#include <cstdlib>

namespace r2r::core {

static const uint64_t NTP_TIMESTAMP_DELTA = 2208988800ull;

TimeManager::TimeManager() {
    offset_us_ = 0;
    is_ntp_authority_ = false;

    // Test hook: Man-made initial clock deviation.
    //
    // The reason for this is that E2E needs a distinction: multiple daemon run on the same machine with a system clock.
    // Exactly the same, the calibration calculated by cluster sync must be 0 -- a test like that, regardless of whether the sync is real or not.
    // It's "passed" when it's effective. It's used to inject known deviations into a node to verify that the correction did pull it back.
    //
    // Read only once, effective only at the time of construction, without prejudice to normal deployment (in the absence of the variable, the behaviour remains unchanged).
    // A process release channel for time deviation must be created before fork. TimeManager follows
    // R2RContext is constructed earlier than PythonProcessPool::init(), so this is a safe time.
    WorkerTimeChannel::instance().init();

    const char* skew = std::getenv("R2R_TIME_SKEW_US");
    if (skew) {
        try {
            int64_t v = std::stoll(skew);
            set_offset_us(v);
            spdlog::warn("[Time] 已注入测试用时钟偏差: {} us（R2R_TIME_SKEW_US）", v);
        } catch (...) {
            spdlog::warn("[Time] R2R_TIME_SKEW_US 值无法解析: {}", skew);
        }
    }
}

std::chrono::system_clock::time_point TimeManager::now() const {
    auto sys_now = std::chrono::system_clock::now();
    return sys_now + std::chrono::microseconds(offset_us_.load());
}

int64_t TimeManager::get_time_us() const {
    auto t = now();
    return std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
}

// Modify function signature and add pier_is_authority parameters
void TimeManager::adjust_from_peer(int64_t peer_time_us, int64_t delay_us, bool peer_is_authority) {
    if (is_ntp_authority_) return; // If I'm authority, stick to my opinion (or contrast with Stratum)

    int64_t my_time = get_time_us();
    int64_t peer_est = peer_time_us + delay_us;
    int64_t diff = peer_est - my_time;

    // Policy, A:, which is the source of authority, (NTP) ->, follows ( unconditionally, regardless of how fast ) is.
    if (peer_is_authority) {
        // If the error exceeds tolerance, (, like 5ms), force smooth return.
        if (std::abs(diff) > 5000) {
            int64_t current_offset = offset_us_.load();
            // Note: Here, diff may be negative, plus negative diff will slow the clock and achieve "'s return to ".
            int64_t new_offset = current_offset + static_cast<int64_t>(diff * SMOOTHING_FACTOR);
            set_offset_us(new_offset);
            // debug level: this is a smooth contraction of ** per heartbeat **, SMOOTHING_FACTOR only a small correction each time
            // In part, diff in a steady state has been parked near the threshold for a long time, and almost every shot has been triggered -- using INFO to brush the screen.
            // The debug level is visible when the clock is synchronized.
            spdlog::debug("[Time] Syncing to Authority Peer (diff: {}us)", diff);
        }
    }
    // B:, which is also the normal node, ->, the " is only after the " strategy, ( avoids slowing down the ).
    else {
        if (diff > 5000) {
            int64_t current_offset = offset_us_.load();
            int64_t new_offset = current_offset + static_cast<int64_t>(diff * SMOOTHING_FACTOR);
            set_offset_us(new_offset);
        }
    }
}

// [hard sync / NTP]
std::optional<int64_t> TimeManager::sync_ntp(const std::string& server_host, int timeout_ms) {
    spdlog::info("[Time] Requesting NTP sync from {}...", server_host);

    int sockfd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sockfd < 0) {
        spdlog::error("[Time] Socket error");
        return std::nullopt;
    }

    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof tv);

    struct hostent* server = gethostbyname(server_host.c_str());
    if (!server || !server->h_addr_list || !server->h_addr_list[0]) {
        spdlog::error("[Time] DNS lookup failed");
        close(sockfd);
        return std::nullopt;
    }

    NtpPacket packet = {0};
    std::chrono::system_clock::time_point t1_pt, t4_pt;

    // Try DNS on a case-by-case basis to decipher all the addresses, not just the first one.
    //
    // It's a real flaw, not just a question of testing stability: pool.ntp.org, a sort of address pool.
    // The query returns to several IP, some of which may be blocked by firewalls or not online.
    // Parsing 5 individual IP, of which 162.159.200.123 is not stable - it is achieved only
    // h_addr_list[0], the call for 1/5 has failed directly over time, in the form of an "accidental synchronisation failure".
    // The search is very easily miscalculated as network shaking or code regression.
    //
    // One by one, one in the pool can succeed.
    bool got_reply = false;
    int attempted = 0;
    for (int i = 0; server->h_addr_list[i] != nullptr; ++i) {
        struct sockaddr_in serv_addr;
        std::memset(&serv_addr, 0, sizeof(serv_addr));
        serv_addr.sin_family = AF_INET;
        std::memcpy(&serv_addr.sin_addr.s_addr, server->h_addr_list[i], server->h_length);
        serv_addr.sin_port = htons(123);

        char ip_str[INET_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET, &serv_addr.sin_addr, ip_str, sizeof(ip_str));

        std::memset(&packet, 0, sizeof(packet));
        packet.li_vn_mode = 0x1B;  // Client, v3
        ++attempted;

        t1_pt = std::chrono::system_clock::now();
        if (sendto(sockfd, &packet, sizeof(packet), 0, (struct sockaddr*)&serv_addr,
                   sizeof(serv_addr)) < 0) {
            spdlog::warn("[Time] 向 {} 发送失败，尝试下一个地址", ip_str);
            continue;
        }

        if (recvfrom(sockfd, &packet, sizeof(packet), 0, nullptr, nullptr) < 0) {
            spdlog::warn("[Time] {} 无应答（超时），尝试下一个地址", ip_str);
            continue;
        }

        t4_pt = std::chrono::system_clock::now();
        got_reply = true;
        spdlog::info("[Time] NTP 应答来自 {}（第 {} 个候选地址）", ip_str, attempted);
        break;
    }
    close(sockfd);

    if (!got_reply) {
        spdlog::warn("[Time] NTP timeout：{} 解析出的 {} 个地址均无应答", server_host, attempted);
        return std::nullopt;
    }

    // Parsing Time
    packet.recv_ts_sec = swap_endian(packet.recv_ts_sec);
    packet.recv_ts_frac = swap_endian(packet.recv_ts_frac);
    packet.trans_ts_sec = swap_endian(packet.trans_ts_sec);
    packet.trans_ts_frac = swap_endian(packet.trans_ts_frac);

    uint64_t t1 = std::chrono::duration_cast<std::chrono::microseconds>(t1_pt.time_since_epoch()).count();
    uint64_t t4 = std::chrono::duration_cast<std::chrono::microseconds>(t4_pt.time_since_epoch()).count();
    uint64_t t2 = ntp_to_epoch_us(packet.recv_ts_sec, packet.recv_ts_frac);
    uint64_t t3 = ntp_to_epoch_us(packet.trans_ts_sec, packet.trans_ts_frac);

    // Offset = ((T2 - T1) + (T3 - T4)) / 2
    int64_t offset = ((int64_t)(t2 - t1) + (int64_t)(t3 - t4)) / 2;
    int64_t rtt = (t4 - t1) - (t3 - t2);

    // Update Status
    set_offset_us(offset);
    is_ntp_authority_ = true; // Mark as authoritative source

    spdlog::info("[Time] NTP Success! Offset: {} ms, RTT: {} ms", offset / 1000, rtt / 1000);
    return offset / 1000;
}

void TimeManager::apply_correction(int64_t correction_us, const std::string& source) {
    // Hard sync: add direct increments, do not smooth, do not set thresholds, do not skip because they are authority.
    //
    // The difference with adjust_from_peer is deliberate: it's a heart beat-driven passive contraction.
    // SMOOTHING_FACTOR slowly converges and avoids shaking; here's the synchronous command from the user's display.
    // The semantic word is "immediately." If you do smooth it here, ntp_sync will only be able to eliminate the error.
    // 20%, the user will see the order returned successfully but the time is still not the same.
    int64_t old_offset = offset_us_.load();
    set_offset_us(old_offset + correction_us);

    // Only mark "synced by cluster" and not tag is_ntp_authority_.
    // Putting authority will make this node report ntp=true in the heartbeat, and the rest of the nodes follow it unconditionally --
    // But its time is second-hand, and errors accumulate after multiple transtasks.
    is_cluster_synced_ = true;

    spdlog::info("[Time] 已应用集群校正: {} us（来自权威节点 {}），offset {} -> {} us",
                 correction_us, source, old_offset, old_offset + correction_us);
}

void TimeManager::set_offset_us(int64_t offset_us) {
    offset_us_.store(offset_us);
    // Sync to Worker subprocesses. All offset paths must pass here.
    // The consequences of missing one are hidden: C++ side is normal, only the time stamp from the original Python
    // It's old, and it doesn't say anything wrong.
    WorkerTimeChannel::instance().publish(offset_us);
}

uint32_t TimeManager::swap_endian(uint32_t val) { return ntohl(val); }

uint64_t TimeManager::ntp_to_epoch_us(uint32_t sec, uint32_t frac) {
    uint64_t s = sec - NTP_TIMESTAMP_DELTA;
    uint64_t us = (static_cast<uint64_t>(frac) * 1000000) >> 32;
    return s * 1000000 + us;
}

} // namespace
