// Same-host C++ stream & 1-to-N fanout benchmark (Experiments A1 & A2).
// Compares R2R Task-Graph 1-to-1 ShmRingBuffer, R2R Zenoh TCP, and ROS 2 C++
// (Fast DDS / Cyclone DDS) using identical fixed-size binary payloads
// (UInt8MultiArray on ROS 2, opaque bytes on R2R) and identical payload
// validation.
//
// Payload layout (>= 24 bytes):
//   [0..7]   uint64_t seq         (0..warmup-1 warmup, warmup..warmup+samples-1 timed)
//   [8..15]  int64_t  t_send_ns   (CLOCK_MONOTONIC nanoseconds)
//   [16..23] uint64_t flags       (0 = data frame, 1 = readiness probe, 2 = end sentinel)
//   [24..N-1] deterministic byte pattern ((seq + i) & 0xFF at sampled offsets, 'x' fill)

#include <r2r/core/shm_ring_buffer.hpp>
#include <r2r/core/worker_zenoh_bridge.hpp>
#include <nlohmann/json.hpp>
#include <rclcpp/rclcpp.hpp>
#include <rmw/rmw.h>
#include <spdlog/spdlog.h>
#include <std_msgs/msg/u_int8_multi_array.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

using Json = nlohmann::json;
using Message = std_msgs::msg::UInt8MultiArray;
using Ring = r2r::core::ShmRingBuffer;
using Bridge = r2r::core::WorkerZenohBridge;

namespace {

volatile std::sig_atomic_t g_stopping = 0;
void handle_signal(int) { g_stopping = 1; }

constexpr uint64_t kFlagData = 0;
constexpr uint64_t kFlagProbe = 1;
constexpr uint64_t kFlagStop = 2;

void require(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error(msg);
}

int64_t monotonic_ns() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

void sleep_until_monotonic_ns(int64_t target_ns) {
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(target_ns / 1000000000LL);
    ts.tv_nsec = static_cast<long>(target_ns % 1000000000LL);
    while (::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
        if (g_stopping) break;
    }
}

struct FrameHeader {
    uint64_t seq;
    int64_t t_send_ns;
    uint64_t flags;
};

static_assert(sizeof(FrameHeader) == 24, "FrameHeader must be 24 bytes");

inline uint8_t pattern_byte(uint64_t seq, size_t pos) {
    return static_cast<uint8_t>((seq * 1315423911ULL + pos * 2654435761ULL) & 0xFFu);
}

// Fill payload with deterministic base fill plus 16 sampled positions (head, tail,
// evenly spaced) stamped per-sequence so full-frame corruption or truncation is caught
// identically on both R2R and ROS 2 without dominating large-payload timing.
void fill_payload(uint8_t* data, size_t size, uint64_t seq, int64_t t_send_ns, uint64_t flags) {
    FrameHeader hdr{seq, t_send_ns, flags};
    std::memcpy(data, &hdr, sizeof(hdr));
    if (size > sizeof(hdr)) {
        const size_t body = size - sizeof(hdr);
        // Touch head, tail, and 14 evenly spaced checkpoints across the entire frame.
        data[sizeof(hdr)] = pattern_byte(seq, sizeof(hdr));
        data[size - 1] = pattern_byte(seq, size - 1);
        for (size_t k = 1; k <= 14; ++k) {
            size_t pos = sizeof(hdr) + (body * k) / 15;
            if (pos < size) data[pos] = pattern_byte(seq, pos);
        }
    }
}

bool validate_payload(const uint8_t* data, size_t size, size_t expected_size, FrameHeader& out_hdr) {
    if (size != expected_size || size < sizeof(FrameHeader)) return false;
    std::memcpy(&out_hdr, data, sizeof(out_hdr));
    if (size > sizeof(FrameHeader)) {
        const size_t body = size - sizeof(FrameHeader);
        if (data[sizeof(FrameHeader)] != pattern_byte(out_hdr.seq, sizeof(FrameHeader))) return false;
        if (data[size - 1] != pattern_byte(out_hdr.seq, size - 1)) return false;
        for (size_t k = 1; k <= 14; ++k) {
            size_t pos = sizeof(FrameHeader) + (body * k) / 15;
            if (pos < size && data[pos] != pattern_byte(out_hdr.seq, pos)) return false;
        }
    }
    return true;
}

struct ProcResources {
    double cpu_s = 0.0;
    double rss_mib = 0.0;
};

ProcResources read_proc_resources(int pid) {
    ProcResources res;
    if (pid <= 0) return res;
    if (pid == ::getpid()) {
        rusage u{};
        if (::getrusage(RUSAGE_SELF, &u) == 0) {
            res.cpu_s = static_cast<double>(u.ru_utime.tv_sec) + static_cast<double>(u.ru_utime.tv_usec) / 1e6 +
                        static_cast<double>(u.ru_stime.tv_sec) + static_cast<double>(u.ru_stime.tv_usec) / 1e6;
        }
    }
    std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
    if (!f) return res;
    std::string line;
    std::getline(f, line);
    auto rparen = line.rfind(')');
    if (rparen == std::string::npos || rparen + 2 >= line.size()) return res;
    std::istringstream iss(line.substr(rparen + 2));
    std::vector<std::string> fields;
    std::string tok;
    while (iss >> tok) fields.push_back(tok);
    if (fields.size() > 21) {
        long clk = ::sysconf(_SC_CLK_TCK);
        long pagesize = ::sysconf(_SC_PAGESIZE);
        if (pid != ::getpid()) {
            uint64_t utime = std::stoull(fields[11]);
            uint64_t stime = std::stoull(fields[12]);
            res.cpu_s = static_cast<double>(utime + stime) / static_cast<double>(clk);
        }
        int64_t rss_pages = std::stoll(fields[21]);
        res.rss_mib = static_cast<double>(rss_pages * pagesize) / (1024.0 * 1024.0);
    }
    return res;
}

double quantile_sorted(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) return 0.0;
    double idx = static_cast<double>(sorted.size() - 1) * q;
    size_t lo = static_cast<size_t>(std::floor(idx));
    size_t hi = static_cast<size_t>(std::ceil(idx));
    double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

void write_json_file(const std::string& path, const Json& j) {
    if (path.empty()) {
        std::cout << j.dump() << "\n" << std::flush;
        return;
    }
    std::string tmp = path + ".tmp";
    std::ofstream ofs(tmp);
    require(bool(ofs), "Failed to open output file: " + tmp);
    ofs << j.dump(2) << "\n";
    ofs.close();
    require(bool(ofs), "Failed to write output file: " + tmp);
    require(::rename(tmp.c_str(), path.c_str()) == 0, "Failed to rename output file: " + path);
}

void write_ready_file(const std::string& path) {
    if (path.empty()) return;
    std::string tmp = path + ".tmp";
    std::ofstream ofs(tmp);
    require(bool(ofs), "Failed to open ready file: " + tmp);
    ofs << ::getpid() << "\n";
    ofs.close();
    require(::rename(tmp.c_str(), path.c_str()) == 0, "Failed to rename ready file: " + path);
}

size_t select_shm_capacity(size_t payload_bytes, size_t explicit_mb) {
    if (explicit_mb > 0) return explicit_mb << 20;
    // Quality gate: capacity >= 2 * payload + 8, rounded up to power of 2,
    // with 16 MiB for 4 MiB frames and 64 MiB for 12-16 MiB frames.
    if (payload_bytes >= (8u << 20)) return 64u << 20;
    if (payload_bytes >= (2u << 20)) return 16u << 20;
    if (payload_bytes >= (512u << 10)) return 8u << 20;
    return 4u << 20;
}

struct Options {
    std::string transport;  // shm | zenoh | ros
    std::string mode;       // rtt | periodic
    std::string role;       // producer | consumer
    std::string prefix;
    std::string endpoint;   // tcp/127.0.0.1:PORT for zenoh
    std::string ready_path;
    std::string out_path;
    std::string topic_congestion = "block";  // block | drop
    size_t bytes = 65536;
    size_t samples = 300;
    size_t warmup = 100;
    double rate_hz = 30.0;
    size_t fanout = 1;
    size_t consumer_index = 0;
    size_t shm_capacity_mb = 0;
    int drain_timeout_ms = 3000;

    explicit Options(int argc, char** argv) {
        std::map<std::string, std::string> kv;
        for (int i = 1; i < argc; i += 2) {
            require(i + 1 < argc, "Expected --opt value");
            kv[argv[i]] = argv[i + 1];
        }
        auto get = [&](const char* k, const std::string& def = "") {
            auto it = kv.find(k);
            return it == kv.end() ? def : it->second;
        };
        transport = get("--transport");
        mode = get("--mode");
        role = get("--role");
        prefix = get("--prefix");
        endpoint = get("--endpoint");
        ready_path = get("--ready");
        out_path = get("--out");
        topic_congestion = get("--topic-congestion", "block");
        bytes = std::stoull(get("--bytes", "65536"));
        samples = std::stoull(get("--samples", "300"));
        warmup = std::stoull(get("--warmup", "100"));
        rate_hz = std::stod(get("--rate-hz", "30"));
        fanout = std::stoull(get("--fanout", "1"));
        consumer_index = std::stoull(get("--consumer-index", "0"));
        shm_capacity_mb = std::stoull(get("--shm-capacity-mb", "0"));
        drain_timeout_ms = std::stoi(get("--drain-timeout-ms", "3000"));

        require(transport == "shm" || transport == "zenoh" || transport == "ros",
                "Invalid --transport");
        require(mode == "rtt" || mode == "periodic", "Invalid --mode");
        require(role == "producer" || role == "consumer", "Invalid --role");
        require(bytes >= sizeof(FrameHeader), "Bytes must be >= 24");
        require(!prefix.empty(), "--prefix required");
        if (transport == "shm") {
            require(fanout == 1, "ShmRingBuffer is 1-to-1 only");
        }
        if (transport == "zenoh") {
            require(!endpoint.empty(), "--endpoint required for zenoh");
        }
    }
};

// -------------------- SHM 1-to-1 --------------------

int run_shm_rtt(const Options& opt) {
    const bool is_prod = (opt.role == "producer");
    Ring out_ring, in_ring;
    std::string err;
    const size_t cap = select_shm_capacity(opt.bytes, opt.shm_capacity_mb);
    const std::string name_a = Ring::make_name(opt.prefix + "/a");
    const std::string name_b = Ring::make_name(opt.prefix + "/b");

    if (is_prod) {
        require(out_ring.open(name_a, cap, Ring::Role::PRODUCER, &err), "SHM open a: " + err);
        require(in_ring.open(name_b, cap, Ring::Role::CONSUMER, &err), "SHM open b: " + err);
    } else {
        require(in_ring.open(name_a, cap, Ring::Role::CONSUMER, &err), "SHM open a: " + err);
        require(out_ring.open(name_b, cap, Ring::Role::PRODUCER, &err), "SHM open b: " + err);
        write_ready_file(opt.ready_path);
    }

    std::vector<uint8_t> buf(opt.bytes, 'x');
    std::vector<char> reply;
    reply.reserve(opt.bytes);

    if (!is_prod) {
        auto r0 = read_proc_resources(::getpid());
        int64_t t0 = monotonic_ns();
        uint64_t echoed = 0;
        while (!g_stopping) {
            if (!in_ring.read(reply, 200)) continue;
            FrameHeader hdr{};
            if (reply.size() >= sizeof(FrameHeader)) {
                std::memcpy(&hdr, reply.data(), sizeof(hdr));
                if (hdr.flags == kFlagStop) break;
            }
            require(out_ring.write(reply.data(), reply.size(), 5000, &err), "SHM echo write: " + err);
            ++echoed;
        }
        auto r1 = read_proc_resources(::getpid());
        double elapsed = static_cast<double>(monotonic_ns() - t0) / 1e9;
        Json j = {
            {"role", "consumer"}, {"transport", "shm"}, {"mode", "rtt"},
            {"bytes", opt.bytes}, {"shm_capacity", cap}, {"echoed", echoed},
            {"cpu_s", r1.cpu_s - r0.cpu_s}, {"rss_before_mib", r0.rss_mib},
            {"rss_after_mib", r1.rss_mib}, {"elapsed_s", elapsed},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        in_ring.close(true);
        out_ring.close(true);
        return 0;
    }

    // Producer: wait for consumer to attach (probe handshake).
    auto deadline = monotonic_ns() + 10LL * 1000000000LL;
    while (monotonic_ns() < deadline) {
        fill_payload(buf.data(), opt.bytes, 0, monotonic_ns(), kFlagProbe);
        if (out_ring.write(buf.data(), opt.bytes, 500, &err) && in_ring.read(reply, 500)) {
            FrameHeader hdr{};
            if (validate_payload(reinterpret_cast<const uint8_t*>(reply.data()), reply.size(), opt.bytes, hdr) &&
                hdr.flags == kFlagProbe) {
                break;
            }
        }
    }

    std::vector<double> half_rtt_us;
    half_rtt_us.reserve(opt.samples);
    uint64_t corrupted = 0;
    ProcResources r0{};
    int64_t begin_ns = 0;

    for (size_t i = 0; i < opt.warmup + opt.samples; ++i) {
        if (i == opt.warmup) {
            r0 = read_proc_resources(::getpid());
            begin_ns = monotonic_ns();
        }
        int64_t t_send = monotonic_ns();
        fill_payload(buf.data(), opt.bytes, i, t_send, kFlagData);
        require(out_ring.write(buf.data(), opt.bytes, 5000, &err), "SHM write timeout: " + err);
        require(in_ring.read(reply, 5000), "SHM read timeout");
        int64_t t_recv = monotonic_ns();
        FrameHeader hdr{};
        bool ok = validate_payload(reinterpret_cast<const uint8_t*>(reply.data()), reply.size(), opt.bytes, hdr) &&
                  hdr.seq == i && hdr.flags == kFlagData;
        if (!ok) ++corrupted;
        if (i >= opt.warmup) {
            half_rtt_us.push_back(static_cast<double>(t_recv - t_send) / 2000.0);
        }
    }
    int64_t end_ns = monotonic_ns();
    auto r1 = read_proc_resources(::getpid());

    // Signal stop.
    fill_payload(buf.data(), opt.bytes, opt.warmup + opt.samples, monotonic_ns(), kFlagStop);
    out_ring.write(buf.data(), opt.bytes, 1000, &err);

    std::vector<double> sorted = half_rtt_us;
    std::sort(sorted.begin(), sorted.end());
    double elapsed_s = static_cast<double>(end_ns - begin_ns) / 1e9;
    double mean_us = std::accumulate(sorted.begin(), sorted.end(), 0.0) / static_cast<double>(sorted.size());

    Json j = {
        {"role", "producer"}, {"transport", "shm"}, {"mode", "rtt"},
        {"bytes", opt.bytes}, {"shm_capacity", cap},
        {"warmup", opt.warmup}, {"samples", opt.samples},
        {"sent_count", opt.samples}, {"received_count", half_rtt_us.size()},
        {"corrupted_count", corrupted},
        {"half_rtt_us_mean", mean_us},
        {"half_rtt_us_p50", quantile_sorted(sorted, 0.50)},
        {"half_rtt_us_p95", quantile_sorted(sorted, 0.95)},
        {"half_rtt_us_p99", quantile_sorted(sorted, 0.99)},
        {"half_rtt_us_p999", quantile_sorted(sorted, 0.999)},
        {"half_rtt_us_max", sorted.empty() ? 0.0 : sorted.back()},
        {"throughput_mib_s", static_cast<double>(opt.bytes) * 2.0 * static_cast<double>(opt.samples) / elapsed_s / (1024.0 * 1024.0)},
        {"elapsed_s", elapsed_s},
        {"cpu_s", r1.cpu_s - r0.cpu_s},
        {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
        {"pid", ::getpid()}
    };
    write_json_file(opt.out_path, j);
    out_ring.close(true);
    in_ring.close(true);
    return 0;
}

int run_shm_periodic(const Options& opt) {
    const bool is_prod = (opt.role == "producer");
    Ring ring;
    std::string err;
    const size_t cap = select_shm_capacity(opt.bytes, opt.shm_capacity_mb);
    const std::string name_a = Ring::make_name(opt.prefix + "/stream");
    const double period_ns_d = 1e9 / opt.rate_hz;
    const int64_t period_ns = static_cast<int64_t>(std::llround(period_ns_d));

    if (!is_prod) {
        require(ring.open(name_a, cap, Ring::Role::CONSUMER, &err), "SHM open stream: " + err);
        write_ready_file(opt.ready_path);

        std::vector<char> frame;
        frame.reserve(opt.bytes);
        std::vector<double> one_way_us;
        std::vector<double> jitter_us;
        one_way_us.reserve(opt.samples);
        jitter_us.reserve(opt.samples);
        uint64_t received = 0, corrupted = 0, deadline_miss = 0;
        int64_t prev_recv_ns = -1;
        ProcResources r0{};
        int64_t first_timed_ns = 0, last_timed_ns = 0;
        bool timed_started = false;

        int idle_ms = 0;
        while (!g_stopping) {
            if (!ring.read(frame, 100)) {
                idle_ms += 100;
                if (timed_started && idle_ms >= opt.drain_timeout_ms) break;
                if (!timed_started && idle_ms >= 30000) break;
                continue;
            }
            idle_ms = 0;
            int64_t t_recv = monotonic_ns();
            FrameHeader hdr{};
            bool ok = validate_payload(reinterpret_cast<const uint8_t*>(frame.data()), frame.size(), opt.bytes, hdr);
            if (ok && hdr.flags == kFlagStop) break;
            if (ok && hdr.flags == kFlagProbe) continue;
            if (!ok) {
                ++corrupted;
                continue;
            }
            if (hdr.seq < opt.warmup) continue;
            if (!timed_started) {
                r0 = read_proc_resources(::getpid());
                first_timed_ns = t_recv;
                timed_started = true;
            }
            last_timed_ns = t_recv;
            ++received;
            int64_t lat_ns = t_recv - hdr.t_send_ns;
            one_way_us.push_back(static_cast<double>(lat_ns) / 1000.0);
            if (lat_ns > period_ns) ++deadline_miss;
            if (prev_recv_ns >= 0) {
                double delta_ns = static_cast<double>(t_recv - prev_recv_ns);
                jitter_us.push_back(std::abs(delta_ns - period_ns_d) / 1000.0);
            }
            prev_recv_ns = t_recv;
        }
        auto r1 = read_proc_resources(::getpid());
        auto st = ring.stats();
        std::vector<double> s_lat = one_way_us, s_jit = jitter_us;
        std::sort(s_lat.begin(), s_lat.end());
        std::sort(s_jit.begin(), s_jit.end());
        double elapsed_s = (last_timed_ns > first_timed_ns) ? static_cast<double>(last_timed_ns - first_timed_ns) / 1e9 : 0.0;
        uint64_t dropped = (opt.samples > received) ? (opt.samples - received) : 0;
        uint64_t total_violations = deadline_miss + dropped + corrupted;

        Json j = {
            {"role", "consumer"}, {"consumer_index", opt.consumer_index},
            {"transport", "shm"}, {"mode", "periodic"},
            {"bytes", opt.bytes}, {"shm_capacity", cap},
            {"rate_hz", opt.rate_hz}, {"period_us", period_ns_d / 1000.0},
            {"warmup", opt.warmup}, {"expected_samples", opt.samples},
            {"received_count", received}, {"dropped_count", dropped},
            {"corrupted_count", corrupted}, {"deadline_miss_count", deadline_miss},
            {"deadline_violation_rate", static_cast<double>(total_violations) / static_cast<double>(opt.samples)},
            {"on_time_rate", static_cast<double>(opt.samples > total_violations ? opt.samples - total_violations : 0) / static_cast<double>(opt.samples)},
            {"shm_ring_dropped", st.dropped},
            {"one_way_us_mean", s_lat.empty() ? 0.0 : std::accumulate(s_lat.begin(), s_lat.end(), 0.0) / static_cast<double>(s_lat.size())},
            {"one_way_us_p50", quantile_sorted(s_lat, 0.50)},
            {"one_way_us_p95", quantile_sorted(s_lat, 0.95)},
            {"one_way_us_p99", quantile_sorted(s_lat, 0.99)},
            {"one_way_us_p999", quantile_sorted(s_lat, 0.999)},
            {"one_way_us_max", s_lat.empty() ? 0.0 : s_lat.back()},
            {"jitter_us_p50", quantile_sorted(s_jit, 0.50)},
            {"jitter_us_p95", quantile_sorted(s_jit, 0.95)},
            {"jitter_us_p99", quantile_sorted(s_jit, 0.99)},
            {"effective_fps", elapsed_s > 0.0 ? static_cast<double>(received > 1 ? received - 1 : received) / elapsed_s : 0.0},
            {"effective_mib_s", elapsed_s > 0.0 ? static_cast<double>(received) * static_cast<double>(opt.bytes) / elapsed_s / (1024.0 * 1024.0) : 0.0},
            {"elapsed_s", elapsed_s},
            {"cpu_s", r1.cpu_s - r0.cpu_s},
            {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        ring.close(true);
        return 0;
    }

    // Producer periodic SHM
    require(ring.open(name_a, cap, Ring::Role::PRODUCER, &err), "SHM open stream: " + err);
    std::vector<uint8_t> buf(opt.bytes, 'x');
    uint64_t send_failures = 0;
    ProcResources r0{};
    int64_t start_ns = monotonic_ns() + 20000000LL;  // +20ms alignment
    int64_t timed_begin_ns = 0;
    for (size_t i = 0; i < opt.warmup + opt.samples; ++i) {
        int64_t sched_ns = start_ns + static_cast<int64_t>(i) * period_ns;
        sleep_until_monotonic_ns(sched_ns);
        if (i == opt.warmup) {
            r0 = read_proc_resources(::getpid());
            timed_begin_ns = monotonic_ns();
        }
        int64_t t_send = monotonic_ns();
        fill_payload(buf.data(), opt.bytes, i, t_send, kFlagData);
        // Bounded write timeout equal to one period to avoid stalling the schedule indefinitely
        int wto = std::max(10, static_cast<int>(period_ns / 1000000LL));
        if (!ring.write(buf.data(), opt.bytes, wto, &err)) {
            if (i >= opt.warmup) ++send_failures;
        }
    }
    int64_t timed_end_ns = monotonic_ns();
    auto r1 = read_proc_resources(::getpid());

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    fill_payload(buf.data(), opt.bytes, opt.warmup + opt.samples, monotonic_ns(), kFlagStop);
    ring.write(buf.data(), opt.bytes, 1000, &err);

    double elapsed_s = static_cast<double>(timed_end_ns - timed_begin_ns) / 1e9;
    auto st = ring.stats();
    Json j = {
        {"role", "producer"}, {"transport", "shm"}, {"mode", "periodic"},
        {"bytes", opt.bytes}, {"shm_capacity", cap},
        {"rate_hz", opt.rate_hz}, {"warmup", opt.warmup}, {"samples", opt.samples},
        {"sent_count", opt.samples - send_failures}, {"send_failures", send_failures},
        {"shm_ring_dropped", st.dropped},
        {"elapsed_s", elapsed_s},
        {"cpu_s", r1.cpu_s - r0.cpu_s},
        {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
        {"pid", ::getpid()}
    };
    write_json_file(opt.out_path, j);
    // Allow consumer to drain before unlinking
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    ring.close(true);
    return 0;
}

// -------------------- Zenoh (1-to-1 and 1-to-N) --------------------

std::string make_zenoh_config(bool listen, const std::string& endpoint) {
    Json cfg = {
        {"mode", "peer"},
        {"scouting", {
            {"multicast", {{"enabled", false}}},
            {"gossip", {{"enabled", false}}},
            {"delay", 0}
        }}
    };
    if (listen) {
        cfg["listen"] = {{"endpoints", Json::array({endpoint})}};
        cfg["connect"] = {{"endpoints", Json::array()}};
    } else {
        cfg["connect"] = {{"endpoints", Json::array({endpoint})}};
        cfg["listen"] = {{"endpoints", Json::array()}};
    }
    return cfg.dump();
}

int run_zenoh_rtt(const Options& opt) {
    const bool is_prod = (opt.role == "producer");
    Bridge bridge;
    std::string err;
    // Consumer listens (server), producer connects (client/peer)
    require(bridge.open(make_zenoh_config(!is_prod, opt.endpoint), &err), "Zenoh open: " + err);

    Bridge::StreamOptions pub_opts;
    pub_opts.congestion_control = (opt.topic_congestion == "drop")
        ? Bridge::CongestionControl::Drop : Bridge::CongestionControl::Block;
    Bridge::StreamOptions sub_opts;
    sub_opts.queue_max_messages = 64;
    sub_opts.queue_max_bytes = std::max<size_t>(64ULL << 20, opt.bytes * 8);
    sub_opts.overflow_policy = Bridge::OverflowPolicy::DropOldest;

    const std::string topic_a = "r2r/bench/" + opt.prefix + "/a";
    const std::string topic_b = "r2r/bench/" + opt.prefix + "/b";

    if (!is_prod) {
        require(bridge.declare_publisher("out", topic_b, pub_opts, &err), "declare pub: " + err);
        require(bridge.declare_subscriber("in", topic_a, sub_opts, &err), "declare sub: " + err);
        write_ready_file(opt.ready_path);

        Bridge::ReceivedData received;
        auto r0 = read_proc_resources(::getpid());
        int64_t t0 = monotonic_ns();
        uint64_t echoed = 0;
        while (!g_stopping) {
            if (!bridge.read_owned("in", 200, received)) continue;
            auto v = received.view();
            if (v.size() >= sizeof(FrameHeader)) {
                FrameHeader hdr{};
                std::memcpy(&hdr, v.data(), sizeof(hdr));
                if (hdr.flags == kFlagStop) break;
            }
            require(bridge.publish("out", v.data(), v.size(), &err), "Zenoh echo pub: " + err);
            ++echoed;
        }
        auto r1 = read_proc_resources(::getpid());
        double elapsed = static_cast<double>(monotonic_ns() - t0) / 1e9;
        Json j = {
            {"role", "consumer"}, {"transport", "zenoh"}, {"mode", "rtt"},
            {"bytes", opt.bytes}, {"echoed", echoed},
            {"cpu_s", r1.cpu_s - r0.cpu_s}, {"rss_before_mib", r0.rss_mib},
            {"rss_after_mib", r1.rss_mib}, {"elapsed_s", elapsed},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        bridge.close();
        return 0;
    }

    require(bridge.declare_publisher("out", topic_a, pub_opts, &err), "declare pub: " + err);
    require(bridge.declare_subscriber("in", topic_b, sub_opts, &err), "declare sub: " + err);

    std::vector<uint8_t> buf(opt.bytes, 'x');
    Bridge::ReceivedData reply;
    // Readiness handshake loop
    auto deadline = monotonic_ns() + 15LL * 1000000000LL;
    bool ready = false;
    while (monotonic_ns() < deadline) {
        fill_payload(buf.data(), opt.bytes, 0, monotonic_ns(), kFlagProbe);
        bridge.publish("out", reinterpret_cast<const char*>(buf.data()), opt.bytes, &err);
        if (bridge.read_owned("in", 100, reply)) {
            FrameHeader hdr{};
            auto v = reply.view();
            if (validate_payload(reinterpret_cast<const uint8_t*>(v.data()), v.size(), opt.bytes, hdr) &&
                hdr.flags == kFlagProbe) {
                ready = true;
                break;
            }
        }
    }
    require(ready, "Zenoh RTT readiness timeout");

    std::vector<double> half_rtt_us;
    half_rtt_us.reserve(opt.samples);
    uint64_t corrupted = 0;
    ProcResources r0{};
    int64_t begin_ns = 0;

    for (size_t i = 0; i < opt.warmup + opt.samples; ++i) {
        if (i == opt.warmup) {
            r0 = read_proc_resources(::getpid());
            begin_ns = monotonic_ns();
        }
        int64_t t_send = monotonic_ns();
        fill_payload(buf.data(), opt.bytes, i, t_send, kFlagData);
        require(bridge.publish("out", reinterpret_cast<const char*>(buf.data()), opt.bytes, &err),
                "Zenoh publish failed: " + err);
        require(bridge.read_owned("in", 10000, reply), "Zenoh reply timeout");
        int64_t t_recv = monotonic_ns();
        auto v = reply.view();
        FrameHeader hdr{};
        bool ok = validate_payload(reinterpret_cast<const uint8_t*>(v.data()), v.size(), opt.bytes, hdr) &&
                  hdr.seq == i && hdr.flags == kFlagData;
        if (!ok) ++corrupted;
        if (i >= opt.warmup) {
            half_rtt_us.push_back(static_cast<double>(t_recv - t_send) / 2000.0);
        }
    }
    int64_t end_ns = monotonic_ns();
    auto r1 = read_proc_resources(::getpid());

    fill_payload(buf.data(), opt.bytes, opt.warmup + opt.samples, monotonic_ns(), kFlagStop);
    bridge.publish("out", reinterpret_cast<const char*>(buf.data()), opt.bytes, &err);

    std::vector<double> sorted = half_rtt_us;
    std::sort(sorted.begin(), sorted.end());
    double elapsed_s = static_cast<double>(end_ns - begin_ns) / 1e9;
    double mean_us = std::accumulate(sorted.begin(), sorted.end(), 0.0) / static_cast<double>(sorted.size());

    Json j = {
        {"role", "producer"}, {"transport", "zenoh"}, {"mode", "rtt"},
        {"topic_congestion", opt.topic_congestion},
        {"bytes", opt.bytes}, {"warmup", opt.warmup}, {"samples", opt.samples},
        {"sent_count", opt.samples}, {"received_count", half_rtt_us.size()},
        {"corrupted_count", corrupted},
        {"half_rtt_us_mean", mean_us},
        {"half_rtt_us_p50", quantile_sorted(sorted, 0.50)},
        {"half_rtt_us_p95", quantile_sorted(sorted, 0.95)},
        {"half_rtt_us_p99", quantile_sorted(sorted, 0.99)},
        {"half_rtt_us_p999", quantile_sorted(sorted, 0.999)},
        {"half_rtt_us_max", sorted.empty() ? 0.0 : sorted.back()},
        {"throughput_mib_s", static_cast<double>(opt.bytes) * 2.0 * static_cast<double>(opt.samples) / elapsed_s / (1024.0 * 1024.0)},
        {"elapsed_s", elapsed_s},
        {"cpu_s", r1.cpu_s - r0.cpu_s},
        {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
        {"pid", ::getpid()}
    };
    write_json_file(opt.out_path, j);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    bridge.close();
    return 0;
}

int run_zenoh_periodic(const Options& opt) {
    // For 1-to-N fanout, producer listens on opt.endpoint and all N consumers connect to it.
    const bool is_prod = (opt.role == "producer");
    Bridge bridge;
    std::string err;
    require(bridge.open(make_zenoh_config(is_prod, opt.endpoint), &err), "Zenoh open: " + err);

    const std::string topic_data = "r2r/bench/" + opt.prefix + "/stream";
    const std::string topic_ack = "r2r/bench/" + opt.prefix + "/ack";
    const double period_ns_d = 1e9 / opt.rate_hz;
    const int64_t period_ns = static_cast<int64_t>(std::llround(period_ns_d));

    if (!is_prod) {
        Bridge::StreamOptions sub_opts;
        sub_opts.queue_max_messages = 64;
        sub_opts.queue_max_bytes = std::max<size_t>(128ULL << 20, opt.bytes * 16);
        sub_opts.overflow_policy = Bridge::OverflowPolicy::DropOldest;

        Bridge::StreamOptions ack_opts;
        ack_opts.congestion_control = Bridge::CongestionControl::Block;

        require(bridge.declare_subscriber("in", topic_data, sub_opts, &err), "sub data: " + err);
        require(bridge.declare_publisher("ack", topic_ack, ack_opts, &err), "pub ack: " + err);
        write_ready_file(opt.ready_path);

        // Respond to probe messages with consumer_index so producer knows all N consumers are subscribed.
        std::string ack_payload = std::to_string(opt.consumer_index);
        Bridge::ReceivedData received;
        std::vector<double> one_way_us;
        std::vector<double> jitter_us;
        one_way_us.reserve(opt.samples);
        jitter_us.reserve(opt.samples);
        uint64_t received_cnt = 0, corrupted = 0, deadline_miss = 0;
        int64_t prev_recv_ns = -1;
        ProcResources r0{};
        int64_t first_timed_ns = 0, last_timed_ns = 0;
        bool timed_started = false;
        int idle_ms = 0;

        while (!g_stopping) {
            if (!bridge.read_owned("in", 100, received)) {
                idle_ms += 100;
                if (timed_started && idle_ms >= opt.drain_timeout_ms) break;
                if (!timed_started && idle_ms >= 30000) break;
                continue;
            }
            idle_ms = 0;
            int64_t t_recv = monotonic_ns();
            auto v = received.view();
            FrameHeader hdr{};
            bool ok = validate_payload(reinterpret_cast<const uint8_t*>(v.data()), v.size(), opt.bytes, hdr);
            if (ok && hdr.flags == kFlagProbe) {
                bridge.publish("ack", ack_payload.data(), ack_payload.size(), &err);
                continue;
            }
            if (ok && hdr.flags == kFlagStop) break;
            if (!ok) {
                ++corrupted;
                continue;
            }
            if (hdr.seq < opt.warmup) continue;
            if (!timed_started) {
                r0 = read_proc_resources(::getpid());
                first_timed_ns = t_recv;
                timed_started = true;
            }
            last_timed_ns = t_recv;
            ++received_cnt;
            int64_t lat_ns = t_recv - hdr.t_send_ns;
            one_way_us.push_back(static_cast<double>(lat_ns) / 1000.0);
            if (lat_ns > period_ns) ++deadline_miss;
            if (prev_recv_ns >= 0) {
                double delta_ns = static_cast<double>(t_recv - prev_recv_ns);
                jitter_us.push_back(std::abs(delta_ns - period_ns_d) / 1000.0);
            }
            prev_recv_ns = t_recv;
        }
        auto r1 = read_proc_resources(::getpid());
        auto qstats = bridge.input_queue_stats();
        size_t q_dropped = qstats.count("in") ? qstats["in"].dropped : 0;

        std::vector<double> s_lat = one_way_us, s_jit = jitter_us;
        std::sort(s_lat.begin(), s_lat.end());
        std::sort(s_jit.begin(), s_jit.end());
        double elapsed_s = (last_timed_ns > first_timed_ns) ? static_cast<double>(last_timed_ns - first_timed_ns) / 1e9 : 0.0;
        uint64_t dropped = (opt.samples > received_cnt) ? (opt.samples - received_cnt) : 0;
        uint64_t total_violations = deadline_miss + dropped + corrupted;

        Json j = {
            {"role", "consumer"}, {"consumer_index", opt.consumer_index},
            {"transport", "zenoh"}, {"mode", "periodic"},
            {"bytes", opt.bytes}, {"fanout", opt.fanout},
            {"rate_hz", opt.rate_hz}, {"period_us", period_ns_d / 1000.0},
            {"warmup", opt.warmup}, {"expected_samples", opt.samples},
            {"received_count", received_cnt}, {"dropped_count", dropped},
            {"corrupted_count", corrupted}, {"deadline_miss_count", deadline_miss},
            {"queue_dropped", q_dropped},
            {"deadline_violation_rate", static_cast<double>(total_violations) / static_cast<double>(opt.samples)},
            {"on_time_rate", static_cast<double>(opt.samples > total_violations ? opt.samples - total_violations : 0) / static_cast<double>(opt.samples)},
            {"one_way_us_mean", s_lat.empty() ? 0.0 : std::accumulate(s_lat.begin(), s_lat.end(), 0.0) / static_cast<double>(s_lat.size())},
            {"one_way_us_p50", quantile_sorted(s_lat, 0.50)},
            {"one_way_us_p95", quantile_sorted(s_lat, 0.95)},
            {"one_way_us_p99", quantile_sorted(s_lat, 0.99)},
            {"one_way_us_p999", quantile_sorted(s_lat, 0.999)},
            {"one_way_us_max", s_lat.empty() ? 0.0 : s_lat.back()},
            {"jitter_us_p50", quantile_sorted(s_jit, 0.50)},
            {"jitter_us_p95", quantile_sorted(s_jit, 0.95)},
            {"jitter_us_p99", quantile_sorted(s_jit, 0.99)},
            {"effective_fps", elapsed_s > 0.0 ? static_cast<double>(received_cnt > 1 ? received_cnt - 1 : received_cnt) / elapsed_s : 0.0},
            {"effective_mib_s", elapsed_s > 0.0 ? static_cast<double>(received_cnt) * static_cast<double>(opt.bytes) / elapsed_s / (1024.0 * 1024.0) : 0.0},
            {"elapsed_s", elapsed_s},
            {"cpu_s", r1.cpu_s - r0.cpu_s},
            {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        bridge.close();
        return 0;
    }

    // Producer periodic Zenoh (listens on endpoint, waits for all N consumers to ACK probe)
    Bridge::StreamOptions pub_opts;
    pub_opts.congestion_control = (opt.topic_congestion == "drop")
        ? Bridge::CongestionControl::Drop : Bridge::CongestionControl::Block;
    Bridge::StreamOptions ack_sub_opts;
    ack_sub_opts.queue_max_messages = 128;

    require(bridge.declare_publisher("out", topic_data, pub_opts, &err), "pub data: " + err);
    require(bridge.declare_subscriber("ack", topic_ack, ack_sub_opts, &err), "sub ack: " + err);
    write_ready_file(opt.ready_path);

    std::vector<uint8_t> buf(opt.bytes, 'x');
    std::set<std::string> acked;
    auto deadline = monotonic_ns() + 20LL * 1000000000LL;
    Bridge::ReceivedData ack_msg;
    while (acked.size() < opt.fanout && monotonic_ns() < deadline) {
        fill_payload(buf.data(), opt.bytes, 0, monotonic_ns(), kFlagProbe);
        bridge.publish("out", reinterpret_cast<const char*>(buf.data()), opt.bytes, &err);
        auto poll_end = monotonic_ns() + 100000000LL;  // 100ms
        while (acked.size() < opt.fanout && monotonic_ns() < poll_end) {
            if (bridge.read_owned("ack", 20, ack_msg)) {
                acked.emplace(ack_msg.view());
            }
        }
    }
    require(acked.size() == opt.fanout,
            "Zenoh fanout readiness timeout: acked=" + std::to_string(acked.size()) +
            "/" + std::to_string(opt.fanout));

    // Brief settle
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    uint64_t send_failures = 0;
    ProcResources r0{};
    int64_t start_ns = monotonic_ns() + 20000000LL;
    int64_t timed_begin_ns = 0;
    for (size_t i = 0; i < opt.warmup + opt.samples; ++i) {
        int64_t sched_ns = start_ns + static_cast<int64_t>(i) * period_ns;
        sleep_until_monotonic_ns(sched_ns);
        if (i == opt.warmup) {
            r0 = read_proc_resources(::getpid());
            timed_begin_ns = monotonic_ns();
        }
        int64_t t_send = monotonic_ns();
        fill_payload(buf.data(), opt.bytes, i, t_send, kFlagData);
        if (!bridge.publish("out", reinterpret_cast<const char*>(buf.data()), opt.bytes, &err)) {
            if (i >= opt.warmup) ++send_failures;
        }
    }
    int64_t timed_end_ns = monotonic_ns();
    auto r1 = read_proc_resources(::getpid());

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    for (int k = 0; k < 3; ++k) {
        fill_payload(buf.data(), opt.bytes, opt.warmup + opt.samples, monotonic_ns(), kFlagStop);
        bridge.publish("out", reinterpret_cast<const char*>(buf.data()), opt.bytes, &err);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    double elapsed_s = static_cast<double>(timed_end_ns - timed_begin_ns) / 1e9;
    Json j = {
        {"role", "producer"}, {"transport", "zenoh"}, {"mode", "periodic"},
        {"topic_congestion", opt.topic_congestion},
        {"bytes", opt.bytes}, {"fanout", opt.fanout},
        {"rate_hz", opt.rate_hz}, {"warmup", opt.warmup}, {"samples", opt.samples},
        {"sent_count", opt.samples - send_failures}, {"send_failures", send_failures},
        {"elapsed_s", elapsed_s},
        {"cpu_s", r1.cpu_s - r0.cpu_s},
        {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
        {"pid", ::getpid()}
    };
    write_json_file(opt.out_path, j);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    bridge.close();
    return 0;
}

// -------------------- ROS 2 (1-to-1 and 1-to-N) --------------------

int run_ros_rtt(const Options& opt) {
    const bool is_prod = (opt.role == "producer");
    rclcpp::init(0, nullptr, rclcpp::InitOptions(), rclcpp::SignalHandlerOptions::None);
    auto node = std::make_shared<rclcpp::Node>("ae_" + opt.prefix + "_" + opt.role);
    auto qos = rclcpp::QoS(10).reliable().durability_volatile();
    const std::string topic_a = "/" + opt.prefix + "/a";
    const std::string topic_b = "/" + opt.prefix + "/b";
    const std::string rmw_id = rmw_get_implementation_identifier();

    if (!is_prod) {
        auto pub = node->create_publisher<Message>(topic_b, qos);
        std::atomic<bool> stop_seen{false};
        std::atomic<uint64_t> echoed{0};
        auto sub = node->create_subscription<Message>(
            topic_a, qos, [&](Message::UniquePtr msg) {
                if (msg->data.size() >= sizeof(FrameHeader)) {
                    FrameHeader hdr{};
                    std::memcpy(&hdr, msg->data.data(), sizeof(hdr));
                    if (hdr.flags == kFlagStop) {
                        stop_seen.store(true, std::memory_order_release);
                        return;
                    }
                }
                pub->publish(std::move(msg));
                echoed.fetch_add(1, std::memory_order_relaxed);
            });
        rclcpp::executors::SingleThreadedExecutor exec;
        exec.add_node(node);
        std::thread spin([&] { exec.spin(); });
        write_ready_file(opt.ready_path);

        auto r0 = read_proc_resources(::getpid());
        int64_t t0 = monotonic_ns();
        auto deadline = monotonic_ns() + 180LL * 1000000000LL;
        while (!g_stopping && !stop_seen.load(std::memory_order_acquire) && monotonic_ns() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        auto r1 = read_proc_resources(::getpid());
        double elapsed = static_cast<double>(monotonic_ns() - t0) / 1e9;
        exec.cancel();
        if (spin.joinable()) spin.join();
        rclcpp::shutdown();
        Json j = {
            {"role", "consumer"}, {"transport", "ros"}, {"rmw", rmw_id}, {"mode", "rtt"},
            {"bytes", opt.bytes}, {"echoed", echoed.load()},
            {"cpu_s", r1.cpu_s - r0.cpu_s}, {"rss_before_mib", r0.rss_mib},
            {"rss_after_mib", r1.rss_mib}, {"elapsed_s", elapsed},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        return 0;
    }

    auto pub = node->create_publisher<Message>(topic_a, qos);
    std::mutex mtx;
    std::condition_variable cv;
    Message::UniquePtr returned;
    auto sub = node->create_subscription<Message>(
        topic_b, qos, [&](Message::UniquePtr msg) {
            {
                std::lock_guard<std::mutex> lock(mtx);
                returned = std::move(msg);
            }
            cv.notify_one();
        });
    rclcpp::executors::SingleThreadedExecutor exec;
    exec.add_node(node);
    std::thread spin([&] { exec.spin(); });
    auto cleanup = [&] {
        exec.cancel();
        if (spin.joinable()) spin.join();
        rclcpp::shutdown();
    };

    try {
        auto deadline = monotonic_ns() + 15LL * 1000000000LL;
        while ((pub->get_subscription_count() < 1 || node->count_publishers(topic_b) < 1) &&
               monotonic_ns() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        require(pub->get_subscription_count() >= 1 && node->count_publishers(topic_b) >= 1,
                "ROS RTT discovery timeout");

        // Probe handshake to ensure DDS reader/writer endpoints are fully matched.
        auto msg = std::make_unique<Message>();
        msg->data.assign(opt.bytes, static_cast<uint8_t>('x'));
        bool ready = false;
        while (monotonic_ns() < deadline) {
            fill_payload(msg->data.data(), opt.bytes, 0, monotonic_ns(), kFlagProbe);
            pub->publish(std::move(msg));
            std::unique_lock<std::mutex> lock(mtx);
            if (cv.wait_for(lock, std::chrono::milliseconds(200), [&] { return bool(returned); })) {
                msg = std::move(returned);
                lock.unlock();
                FrameHeader hdr{};
                if (validate_payload(msg->data.data(), msg->data.size(), opt.bytes, hdr) &&
                    hdr.flags == kFlagProbe) {
                    ready = true;
                    break;
                }
            } else {
                lock.unlock();
                msg = std::make_unique<Message>();
                msg->data.assign(opt.bytes, static_cast<uint8_t>('x'));
            }
        }
        require(ready, "ROS RTT probe timeout");

        std::vector<double> half_rtt_us;
        half_rtt_us.reserve(opt.samples);
        uint64_t corrupted = 0;
        ProcResources r0{};
        int64_t begin_ns = 0;

        for (size_t i = 0; i < opt.warmup + opt.samples; ++i) {
            if (i == opt.warmup) {
                r0 = read_proc_resources(::getpid());
                begin_ns = monotonic_ns();
            }
            int64_t t_send = monotonic_ns();
            fill_payload(msg->data.data(), opt.bytes, i, t_send, kFlagData);
            pub->publish(std::move(msg));
            std::unique_lock<std::mutex> lock(mtx);
            require(cv.wait_for(lock, std::chrono::seconds(15), [&] { return bool(returned); }),
                    "ROS RTT reply timeout at seq=" + std::to_string(i));
            msg = std::move(returned);
            lock.unlock();
            int64_t t_recv = monotonic_ns();
            FrameHeader hdr{};
            bool ok = validate_payload(msg->data.data(), msg->data.size(), opt.bytes, hdr) &&
                      hdr.seq == i && hdr.flags == kFlagData;
            if (!ok) ++corrupted;
            if (i >= opt.warmup) {
                half_rtt_us.push_back(static_cast<double>(t_recv - t_send) / 2000.0);
            }
        }
        int64_t end_ns = monotonic_ns();
        auto r1 = read_proc_resources(::getpid());

        fill_payload(msg->data.data(), opt.bytes, opt.warmup + opt.samples, monotonic_ns(), kFlagStop);
        pub->publish(std::move(msg));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        std::vector<double> sorted = half_rtt_us;
        std::sort(sorted.begin(), sorted.end());
        double elapsed_s = static_cast<double>(end_ns - begin_ns) / 1e9;
        double mean_us = std::accumulate(sorted.begin(), sorted.end(), 0.0) / static_cast<double>(sorted.size());

        Json j = {
            {"role", "producer"}, {"transport", "ros"}, {"rmw", rmw_id}, {"mode", "rtt"},
            {"bytes", opt.bytes}, {"warmup", opt.warmup}, {"samples", opt.samples},
            {"sent_count", opt.samples}, {"received_count", half_rtt_us.size()},
            {"corrupted_count", corrupted},
            {"half_rtt_us_mean", mean_us},
            {"half_rtt_us_p50", quantile_sorted(sorted, 0.50)},
            {"half_rtt_us_p95", quantile_sorted(sorted, 0.95)},
            {"half_rtt_us_p99", quantile_sorted(sorted, 0.99)},
            {"half_rtt_us_p999", quantile_sorted(sorted, 0.999)},
            {"half_rtt_us_max", sorted.empty() ? 0.0 : sorted.back()},
            {"throughput_mib_s", static_cast<double>(opt.bytes) * 2.0 * static_cast<double>(opt.samples) / elapsed_s / (1024.0 * 1024.0)},
            {"elapsed_s", elapsed_s},
            {"cpu_s", r1.cpu_s - r0.cpu_s},
            {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        cleanup();
        return 0;
    } catch (...) {
        cleanup();
        throw;
    }
}

int run_ros_periodic(const Options& opt) {
    const bool is_prod = (opt.role == "producer");
    rclcpp::init(0, nullptr, rclcpp::InitOptions(), rclcpp::SignalHandlerOptions::None);
    auto node = std::make_shared<rclcpp::Node>(
        "ae_" + opt.prefix + "_" + opt.role + "_" + std::to_string(opt.consumer_index));
    auto qos = rclcpp::QoS(10).reliable().durability_volatile();
    const std::string topic_data = "/" + opt.prefix + "/stream";
    const std::string topic_ack = "/" + opt.prefix + "/ack";
    const std::string rmw_id = rmw_get_implementation_identifier();
    const double period_ns_d = 1e9 / opt.rate_hz;
    const int64_t period_ns = static_cast<int64_t>(std::llround(period_ns_d));

    if (!is_prod) {
        auto ack_pub = node->create_publisher<Message>(topic_ack, qos);
        std::mutex mtx;
        std::condition_variable cv;
        bool stop_seen = false;
        int64_t last_rx_ns = monotonic_ns();
        bool timed_started = false;
        int64_t first_timed_ns = 0, last_timed_ns = 0;
        ProcResources r0{};
        std::vector<double> one_way_us;
        std::vector<double> jitter_us;
        one_way_us.reserve(opt.samples);
        jitter_us.reserve(opt.samples);
        uint64_t received_cnt = 0, corrupted = 0, deadline_miss = 0;
        int64_t prev_recv_ns = -1;

        auto sub = node->create_subscription<Message>(
            topic_data, qos, [&](Message::UniquePtr msg) {
                int64_t t_recv = monotonic_ns();
                FrameHeader hdr{};
                bool ok = validate_payload(msg->data.data(), msg->data.size(), opt.bytes, hdr);
                if (ok && hdr.flags == kFlagProbe) {
                    auto ack = std::make_unique<Message>();
                    ack->data.resize(8);
                    uint64_t cid = opt.consumer_index;
                    std::memcpy(ack->data.data(), &cid, sizeof(cid));
                    ack_pub->publish(std::move(ack));
                    return;
                }
                std::lock_guard<std::mutex> lock(mtx);
                last_rx_ns = t_recv;
                if (ok && hdr.flags == kFlagStop) {
                    stop_seen = true;
                    cv.notify_all();
                    return;
                }
                if (!ok) {
                    ++corrupted;
                    return;
                }
                if (hdr.seq < opt.warmup) return;
                if (!timed_started) {
                    r0 = read_proc_resources(::getpid());
                    first_timed_ns = t_recv;
                    timed_started = true;
                }
                last_timed_ns = t_recv;
                ++received_cnt;
                int64_t lat_ns = t_recv - hdr.t_send_ns;
                one_way_us.push_back(static_cast<double>(lat_ns) / 1000.0);
                if (lat_ns > period_ns) ++deadline_miss;
                if (prev_recv_ns >= 0) {
                    double delta_ns = static_cast<double>(t_recv - prev_recv_ns);
                    jitter_us.push_back(std::abs(delta_ns - period_ns_d) / 1000.0);
                }
                prev_recv_ns = t_recv;
            });

        rclcpp::executors::SingleThreadedExecutor exec;
        exec.add_node(node);
        std::thread spin([&] { exec.spin(); });
        write_ready_file(opt.ready_path);

        {
            std::unique_lock<std::mutex> lock(mtx);
            while (!g_stopping && !stop_seen) {
                cv.wait_for(lock, std::chrono::milliseconds(100));
                int64_t idle_ms = (monotonic_ns() - last_rx_ns) / 1000000LL;
                if (timed_started && idle_ms >= opt.drain_timeout_ms) break;
                if (!timed_started && idle_ms >= 30000) break;
            }
        }
        auto r1 = read_proc_resources(::getpid());
        exec.cancel();
        if (spin.joinable()) spin.join();
        rclcpp::shutdown();

        std::vector<double> s_lat = one_way_us, s_jit = jitter_us;
        std::sort(s_lat.begin(), s_lat.end());
        std::sort(s_jit.begin(), s_jit.end());
        double elapsed_s = (last_timed_ns > first_timed_ns) ? static_cast<double>(last_timed_ns - first_timed_ns) / 1e9 : 0.0;
        uint64_t dropped = (opt.samples > received_cnt) ? (opt.samples - received_cnt) : 0;
        uint64_t total_violations = deadline_miss + dropped + corrupted;

        Json j = {
            {"role", "consumer"}, {"consumer_index", opt.consumer_index},
            {"transport", "ros"}, {"rmw", rmw_id}, {"mode", "periodic"},
            {"bytes", opt.bytes}, {"fanout", opt.fanout},
            {"rate_hz", opt.rate_hz}, {"period_us", period_ns_d / 1000.0},
            {"warmup", opt.warmup}, {"expected_samples", opt.samples},
            {"received_count", received_cnt}, {"dropped_count", dropped},
            {"corrupted_count", corrupted}, {"deadline_miss_count", deadline_miss},
            {"deadline_violation_rate", static_cast<double>(total_violations) / static_cast<double>(opt.samples)},
            {"on_time_rate", static_cast<double>(opt.samples > total_violations ? opt.samples - total_violations : 0) / static_cast<double>(opt.samples)},
            {"one_way_us_mean", s_lat.empty() ? 0.0 : std::accumulate(s_lat.begin(), s_lat.end(), 0.0) / static_cast<double>(s_lat.size())},
            {"one_way_us_p50", quantile_sorted(s_lat, 0.50)},
            {"one_way_us_p95", quantile_sorted(s_lat, 0.95)},
            {"one_way_us_p99", quantile_sorted(s_lat, 0.99)},
            {"one_way_us_p999", quantile_sorted(s_lat, 0.999)},
            {"one_way_us_max", s_lat.empty() ? 0.0 : s_lat.back()},
            {"jitter_us_p50", quantile_sorted(s_jit, 0.50)},
            {"jitter_us_p95", quantile_sorted(s_jit, 0.95)},
            {"jitter_us_p99", quantile_sorted(s_jit, 0.99)},
            {"effective_fps", elapsed_s > 0.0 ? static_cast<double>(received_cnt > 1 ? received_cnt - 1 : received_cnt) / elapsed_s : 0.0},
            {"effective_mib_s", elapsed_s > 0.0 ? static_cast<double>(received_cnt) * static_cast<double>(opt.bytes) / elapsed_s / (1024.0 * 1024.0) : 0.0},
            {"elapsed_s", elapsed_s},
            {"cpu_s", r1.cpu_s - r0.cpu_s},
            {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        return 0;
    }

    // Producer periodic ROS 2
    auto pub = node->create_publisher<Message>(topic_data, qos);
    std::mutex ack_mtx;
    std::set<uint64_t> acked;
    auto ack_sub = node->create_subscription<Message>(
        topic_ack, qos, [&](Message::UniquePtr msg) {
            if (msg->data.size() >= 8) {
                uint64_t cid = 0;
                std::memcpy(&cid, msg->data.data(), sizeof(cid));
                std::lock_guard<std::mutex> lock(ack_mtx);
                acked.insert(cid);
            }
        });
    rclcpp::executors::SingleThreadedExecutor exec;
    exec.add_node(node);
    std::thread spin([&] { exec.spin(); });
    auto cleanup = [&] {
        exec.cancel();
        if (spin.joinable()) spin.join();
        rclcpp::shutdown();
    };

    try {
        auto deadline = monotonic_ns() + 20LL * 1000000000LL;
        Message probe_msg;
        probe_msg.data.assign(opt.bytes, static_cast<uint8_t>('x'));
        while (monotonic_ns() < deadline) {
            {
                std::lock_guard<std::mutex> lock(ack_mtx);
                if (acked.size() >= opt.fanout) break;
            }
            if (pub->get_subscription_count() >= opt.fanout) {
                fill_payload(probe_msg.data.data(), opt.bytes, 0, monotonic_ns(), kFlagProbe);
                pub->publish(probe_msg);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        size_t n_acked = 0;
        {
            std::lock_guard<std::mutex> lock(ack_mtx);
            n_acked = acked.size();
        }
        require(n_acked >= opt.fanout,
                "ROS fanout readiness timeout: acked=" + std::to_string(n_acked) +
                "/" + std::to_string(opt.fanout));

        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        Message msg;
        msg.data.assign(opt.bytes, static_cast<uint8_t>('x'));
        ProcResources r0{};
        int64_t start_ns = monotonic_ns() + 20000000LL;
        int64_t timed_begin_ns = 0;

        for (size_t i = 0; i < opt.warmup + opt.samples; ++i) {
            int64_t sched_ns = start_ns + static_cast<int64_t>(i) * period_ns;
            sleep_until_monotonic_ns(sched_ns);
            if (i == opt.warmup) {
                r0 = read_proc_resources(::getpid());
                timed_begin_ns = monotonic_ns();
            }
            int64_t t_send = monotonic_ns();
            fill_payload(msg.data.data(), opt.bytes, i, t_send, kFlagData);
            pub->publish(msg);
        }
        int64_t timed_end_ns = monotonic_ns();
        auto r1 = read_proc_resources(::getpid());

        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        for (int k = 0; k < 3; ++k) {
            fill_payload(msg.data.data(), opt.bytes, opt.warmup + opt.samples, monotonic_ns(), kFlagStop);
            pub->publish(msg);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        double elapsed_s = static_cast<double>(timed_end_ns - timed_begin_ns) / 1e9;
        Json j = {
            {"role", "producer"}, {"transport", "ros"}, {"rmw", rmw_id}, {"mode", "periodic"},
            {"bytes", opt.bytes}, {"fanout", opt.fanout},
            {"rate_hz", opt.rate_hz}, {"warmup", opt.warmup}, {"samples", opt.samples},
            {"sent_count", opt.samples}, {"send_failures", 0},
            {"elapsed_s", elapsed_s},
            {"cpu_s", r1.cpu_s - r0.cpu_s},
            {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        cleanup();
        return 0;
    } catch (...) {
        cleanup();
        throw;
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGTERM, handle_signal);
    std::signal(SIGINT, handle_signal);
    spdlog::set_level(spdlog::level::warn);
    try {
        Options opt(argc, argv);
        if (opt.transport == "shm") {
            return opt.mode == "rtt" ? run_shm_rtt(opt) : run_shm_periodic(opt);
        }
        if (opt.transport == "zenoh") {
            return opt.mode == "rtt" ? run_zenoh_rtt(opt) : run_zenoh_periodic(opt);
        }
        return opt.mode == "rtt" ? run_ros_rtt(opt) : run_ros_periodic(opt);
    } catch (const std::exception& e) {
        std::cerr << "[stream_fanout_benchmark] ERROR: " << e.what() << "\n";
        return 1;
    }
}
