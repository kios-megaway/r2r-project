// 3-Hop Embodied AI Closed-Loop Pipeline C++ Endpoints (Experiment E: P1 & P3).
//
// P1 (C++ Sensor/Initiator) -> [upstream S_up] -> P2 (Python AI Worker)
//                           -> [downstream 256 B] -> P3 (C++ Actuator/Controller)
//                           -> [ack 64 B] -> P1 (closed-loop timing + breakdown)
//
// Backends:
//   - r2r_shm   : P1->P2 uses ShmRingBuffer (Task-Graph 1-to-1 same-node SHM),
//                 P2->P3 and P3->P1 use ShmRingBuffer (or Zenoh; here all 1-to-1
//                 edges use ShmRingBuffer when r2r_shm is selected, matching R2R
//                 same-node Task-Graph locality compilation).
//   - r2r_zenoh : All 3 hops use R2R WorkerZenohBridge over local Zenoh TCP.
//   - ros       : All 3 hops use rclcpp UInt8MultiArray (Reliable + Volatile QoS).
//
// Frame layouts (little-endian):
//   Upstream (P1->P2, >= 32 B):
//     [0..7]   uint64_t seq
//     [8..15]  int64_t  t0_send_ns     (CLOCK_MONOTONIC)
//     [16..23] uint64_t flags          (0=data, 1=probe, 2=stop)
//     [24..31] uint64_t reserved
//     [32..N-1] deterministic byte pattern (head/tail + 14 checkpoints)
//
//   Downstream (P2->P3, 256 B):
//     [0..7]   uint64_t seq
//     [8..15]  int64_t  t0_send_ns
//     [16..23] int64_t  t1_p2_recv_ns
//     [24..31] int64_t  t2_p2_send_ns
//     [32..39] uint64_t flags
//     [40..47] uint64_t checksum       (computed by P2 over upstream frame)
//     [48..255] action vector / pose payload
//
//   Ack (P3->P1, 64 B):
//     [0..7]   uint64_t seq
//     [8..15]  int64_t  t0_send_ns
//     [16..23] int64_t  t1_p2_recv_ns
//     [24..31] int64_t  t2_p2_send_ns
//     [32..39] int64_t  t3_p3_recv_ns
//     [40..47] uint64_t flags
//     [48..55] uint64_t checksum
//     [56..63] uint64_t reserved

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
constexpr size_t kDownstreamBytes = 256;
constexpr size_t kAckBytes = 64;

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

struct UpHeader {
    uint64_t seq;
    int64_t t0_ns;
    uint64_t flags;
    uint64_t reserved;
};
struct DownHeader {
    uint64_t seq;
    int64_t t0_ns;
    int64_t t1_ns;
    int64_t t2_ns;
    uint64_t flags;
    uint64_t checksum;
};
struct AckFrame {
    uint64_t seq;
    int64_t t0_ns;
    int64_t t1_ns;
    int64_t t2_ns;
    int64_t t3_ns;
    uint64_t flags;
    uint64_t checksum;
    uint64_t reserved;
};

static_assert(sizeof(UpHeader) == 32, "UpHeader size");
static_assert(sizeof(DownHeader) == 48, "DownHeader size");
static_assert(sizeof(AckFrame) == kAckBytes, "AckFrame size");

inline uint8_t pattern_byte(uint64_t seq, size_t pos) {
    return static_cast<uint8_t>(((seq * 1315423911ULL) ^ (pos * 2654435761ULL)) & 0xFFu);
}

// Compute identical lightweight checksum over 16 sampled offsets across the frame body
// (head, tail, and 14 evenly spaced checkpoints), matching Python's numpy/memoryview check.
uint64_t expected_checksum(uint64_t seq, size_t size) {
    uint64_t sum = 0;
    if (size > sizeof(UpHeader)) {
        const size_t body = size - sizeof(UpHeader);
        sum += pattern_byte(seq, sizeof(UpHeader));
        sum += pattern_byte(seq, size - 1);
        for (size_t k = 1; k <= 14; ++k) {
            size_t pos = sizeof(UpHeader) + (body * k) / 15;
            if (pos < size) sum += pattern_byte(seq, pos);
        }
    }
    return sum;
}

void fill_upstream(uint8_t* data, size_t size, uint64_t seq, int64_t t0_ns, uint64_t flags) {
    UpHeader hdr{seq, t0_ns, flags, 0};
    std::memcpy(data, &hdr, sizeof(hdr));
    if (size > sizeof(UpHeader)) {
        const size_t body = size - sizeof(UpHeader);
        data[sizeof(UpHeader)] = pattern_byte(seq, sizeof(UpHeader));
        data[size - 1] = pattern_byte(seq, size - 1);
        for (size_t k = 1; k <= 14; ++k) {
            size_t pos = sizeof(UpHeader) + (body * k) / 15;
            if (pos < size) data[pos] = pattern_byte(seq, pos);
        }
    }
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
    require(::rename(tmp.c_str(), path.c_str()) == 0, "Failed to rename output file");
}

void write_ready_file(const std::string& path) {
    if (path.empty()) return;
    std::string tmp = path + ".tmp";
    std::ofstream ofs(tmp);
    ofs << ::getpid() << "\n";
    ofs.close();
    require(::rename(tmp.c_str(), path.c_str()) == 0, "Failed to rename ready file");
}

size_t select_shm_capacity(size_t payload_bytes, size_t explicit_mb) {
    if (explicit_mb > 0) return explicit_mb << 20;
    if (payload_bytes >= (8u << 20)) return 64u << 20;
    if (payload_bytes >= (2u << 20)) return 16u << 20;
    if (payload_bytes >= (512u << 10)) return 8u << 20;
    return 4u << 20;
}

struct Options {
    std::string backend;   // r2r_shm | r2r_zenoh | ros
    std::string role;      // p1 | p3
    std::string mode;      // window | periodic
    std::string prefix;
    std::string endpoint;  // comma-separated endpoints for zenoh: P3 listen, P2 listen (or single)
    std::string endpoint2; // second endpoint for P2->P3 or P1->P2 direct peer link
    std::string ready_path;
    std::string out_path;
    std::string topic_congestion = "block";
    size_t bytes = 1048576;
    size_t samples = 300;
    size_t warmup = 30;
    size_t window = 1;
    double rate_hz = 30.0;
    double deadline_ms = 33.3333;
    size_t shm_capacity_mb = 0;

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
        backend = get("--backend");
        role = get("--role");
        mode = get("--mode", "window");
        prefix = get("--prefix");
        endpoint = get("--endpoint");
        endpoint2 = get("--endpoint2");
        ready_path = get("--ready");
        out_path = get("--out");
        topic_congestion = get("--topic-congestion", "block");
        bytes = std::stoull(get("--bytes", "1048576"));
        samples = std::stoull(get("--samples", "300"));
        warmup = std::stoull(get("--warmup", "30"));
        window = std::stoull(get("--window", "1"));
        rate_hz = std::stod(get("--rate-hz", "30"));
        deadline_ms = std::stod(get("--deadline-ms", "33.3333"));
        shm_capacity_mb = std::stoull(get("--shm-capacity-mb", "0"));

        require(backend == "r2r_shm" || backend == "r2r_zenoh" || backend == "ros", "Invalid --backend");
        require(role == "p1" || role == "p3", "Invalid --role");
        require(mode == "window" || mode == "periodic", "Invalid --mode");
        require(bytes >= sizeof(UpHeader), "--bytes must be >= 32");
        require(!prefix.empty(), "--prefix required");
        if (backend == "r2r_zenoh") require(!endpoint.empty(), "--endpoint required");
    }
};

std::string make_zenoh_config(const std::vector<std::string>& listen_eps,
                              const std::vector<std::string>& connect_eps) {
    Json cfg = {
        {"mode", "peer"},
        {"scouting", {
            {"multicast", {{"enabled", false}}},
            {"gossip", {{"enabled", false}}},
            {"delay", 0}
        }},
        {"listen", {{"endpoints", listen_eps}}},
        {"connect", {{"endpoints", connect_eps}}}
    };
    return cfg.dump();
}

// Abstract transport interface for P1 and P3 so the timing & validation loop is 100% identical.
class P1Transport {
public:
    virtual ~P1Transport() = default;
    virtual void wait_ready(size_t bytes) = 0;
    virtual bool send_up(const uint8_t* data, size_t len) = 0;
    virtual bool recv_ack(AckFrame& out, int timeout_ms) = 0;
    virtual std::string rmw() const { return "none"; }
    virtual void close() = 0;
};

class P1ShmTransport : public P1Transport {
    Ring up_, ack_;
    std::vector<char> rx_;
    size_t cap_ = 0;
public:
    P1ShmTransport(const Options& opt) {
        cap_ = select_shm_capacity(opt.bytes, opt.shm_capacity_mb);
        std::string err;
        require(up_.open(Ring::make_name(opt.prefix + "/p1_to_p2"), cap_, Ring::Role::PRODUCER, &err), "SHM up: " + err);
        require(ack_.open(Ring::make_name(opt.prefix + "/p3_to_p1"), 4u << 20, Ring::Role::CONSUMER, &err), "SHM ack: " + err);
    }
    void wait_ready(size_t bytes) override {
        std::vector<uint8_t> buf(bytes, 'x');
        auto deadline = monotonic_ns() + 20LL * 1000000000LL;
        while (monotonic_ns() < deadline) {
            fill_upstream(buf.data(), bytes, 0, monotonic_ns(), kFlagProbe);
            std::string err;
            up_.write(buf.data(), bytes, 200, &err);
            AckFrame ack{};
            if (recv_ack(ack, 200) && ack.flags == kFlagProbe) return;
        }
        throw std::runtime_error("P1 SHM readiness timeout");
    }
    bool send_up(const uint8_t* data, size_t len) override {
        std::string err;
        return up_.write(data, len, 5000, &err);
    }
    bool recv_ack(AckFrame& out, int timeout_ms) override {
        if (!ack_.read(rx_, timeout_ms)) return false;
        if (rx_.size() != sizeof(AckFrame)) return false;
        std::memcpy(&out, rx_.data(), sizeof(out));
        return true;
    }
    void close() override {
        up_.close(true);
        ack_.close(true);
    }
};

class P1ZenohTransport : public P1Transport {
    Bridge bridge_;
    Bridge::ReceivedData rx_;
public:
    P1ZenohTransport(const Options& opt) {
        std::string err;
        std::vector<std::string> connects = {opt.endpoint};
        if (!opt.endpoint2.empty()) connects.push_back(opt.endpoint2);
        require(bridge_.open(make_zenoh_config({}, connects), &err), "Zenoh open: " + err);
        Bridge::StreamOptions popts;
        popts.congestion_control = (opt.topic_congestion == "drop")
            ? Bridge::CongestionControl::Drop : Bridge::CongestionControl::Block;
        Bridge::StreamOptions sopts;
        sopts.queue_max_messages = 128;
        require(bridge_.declare_publisher("up", "r2r/pipe/" + opt.prefix + "/p1_to_p2", popts, &err), err);
        require(bridge_.declare_subscriber("ack", "r2r/pipe/" + opt.prefix + "/p3_to_p1", sopts, &err), err);
    }
    void wait_ready(size_t bytes) override {
        std::vector<uint8_t> buf(bytes, 'x');
        auto deadline = monotonic_ns() + 20LL * 1000000000LL;
        while (monotonic_ns() < deadline) {
            fill_upstream(buf.data(), bytes, 0, monotonic_ns(), kFlagProbe);
            std::string err;
            bridge_.publish("up", reinterpret_cast<const char*>(buf.data()), bytes, &err);
            AckFrame ack{};
            if (recv_ack(ack, 200) && ack.flags == kFlagProbe) return;
        }
        throw std::runtime_error("P1 Zenoh readiness timeout");
    }
    bool send_up(const uint8_t* data, size_t len) override {
        std::string err;
        return bridge_.publish("up", reinterpret_cast<const char*>(data), len, &err);
    }
    bool recv_ack(AckFrame& out, int timeout_ms) override {
        if (!bridge_.read_owned("ack", timeout_ms, rx_)) return false;
        auto v = rx_.view();
        if (v.size() != sizeof(AckFrame)) return false;
        std::memcpy(&out, v.data(), sizeof(out));
        return true;
    }
    void close() override { bridge_.close(); }
};

class P1RosTransport : public P1Transport {
    rclcpp::Node::SharedPtr node_;
    rclcpp::Publisher<Message>::SharedPtr pub_;
    rclcpp::Subscription<Message>::SharedPtr sub_;
    std::unique_ptr<rclcpp::executors::SingleThreadedExecutor> exec_;
    std::thread spin_;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<AckFrame> queue_;
    std::string rmw_id_;
public:
    P1RosTransport(const Options& opt) {
        rclcpp::init(0, nullptr, rclcpp::InitOptions(), rclcpp::SignalHandlerOptions::None);
        rmw_id_ = rmw_get_implementation_identifier();
        node_ = std::make_shared<rclcpp::Node>("pipe_" + opt.prefix + "_p1");
        auto qos = rclcpp::QoS(16).reliable().durability_volatile();
        pub_ = node_->create_publisher<Message>("/" + opt.prefix + "/p1_to_p2", qos);
        sub_ = node_->create_subscription<Message>(
            "/" + opt.prefix + "/p3_to_p1", qos, [this](Message::UniquePtr msg) {
                if (msg->data.size() != sizeof(AckFrame)) return;
                AckFrame ack{};
                std::memcpy(&ack, msg->data.data(), sizeof(ack));
                {
                    std::lock_guard<std::mutex> lock(mtx_);
                    queue_.push_back(ack);
                }
                cv_.notify_one();
            });
        exec_ = std::make_unique<rclcpp::executors::SingleThreadedExecutor>();
        exec_->add_node(node_);
        spin_ = std::thread([this] { exec_->spin(); });
    }
    void wait_ready(size_t bytes) override {
        auto deadline = monotonic_ns() + 20LL * 1000000000LL;
        Message msg;
        msg.data.assign(bytes, static_cast<uint8_t>('x'));
        while (monotonic_ns() < deadline) {
            if (pub_->get_subscription_count() >= 1) {
                fill_upstream(msg.data.data(), bytes, 0, monotonic_ns(), kFlagProbe);
                pub_->publish(msg);
            }
            AckFrame ack{};
            if (recv_ack(ack, 150) && ack.flags == kFlagProbe) return;
        }
        throw std::runtime_error("P1 ROS readiness timeout");
    }
    bool send_up(const uint8_t* data, size_t len) override {
        auto msg = std::make_unique<Message>();
        msg->data.assign(data, data + len);
        pub_->publish(std::move(msg));
        return true;
    }
    bool recv_ack(AckFrame& out, int timeout_ms) override {
        std::unique_lock<std::mutex> lock(mtx_);
        if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return !queue_.empty(); })) {
            return false;
        }
        out = queue_.front();
        queue_.pop_front();
        return true;
    }
    std::string rmw() const override { return rmw_id_; }
    void close() override {
        if (exec_) exec_->cancel();
        if (spin_.joinable()) spin_.join();
        sub_.reset();
        pub_.reset();
        node_.reset();
        rclcpp::shutdown();
    }
};

struct LoopSample {
    uint64_t seq = 0;
    double loop_us = 0.0;
    double up_us = 0.0;       // P1 -> P2
    double py_proc_us = 0.0;  // P2 decode + infer + prep
    double down_ack_us = 0.0; // P2 -> P3 -> P1
    double p2_to_p3_us = 0.0;
    double p3_to_p1_us = 0.0;
};

int run_p1(const Options& opt) {
    std::unique_ptr<P1Transport> tp;
    if (opt.backend == "r2r_shm") tp = std::make_unique<P1ShmTransport>(opt);
    else if (opt.backend == "r2r_zenoh") tp = std::make_unique<P1ZenohTransport>(opt);
    else tp = std::make_unique<P1RosTransport>(opt);

    try {
        tp->wait_ready(opt.bytes);
        std::vector<uint8_t> buf(opt.bytes, 'x');

        // Warmup (serial)
        for (size_t i = 0; i < opt.warmup; ++i) {
            int64_t t0 = monotonic_ns();
            fill_upstream(buf.data(), opt.bytes, i, t0, kFlagData);
            require(tp->send_up(buf.data(), opt.bytes), "Warmup send failed");
            AckFrame ack{};
            while (true) {
                require(tp->recv_ack(ack, 15000), "Warmup ack timeout at seq=" + std::to_string(i));
                if (ack.flags == kFlagProbe) continue;
                require(ack.seq == i && ack.checksum == expected_checksum(i, opt.bytes),
                        "Warmup ack mismatch");
                break;
            }
        }

        std::vector<LoopSample> results;
        results.reserve(opt.samples);
        uint64_t corrupted = 0;
        uint64_t deadline_miss = 0;
        uint64_t send_failures = 0;
        const int64_t deadline_ns = static_cast<int64_t>(std::llround(opt.deadline_ms * 1e6));

        ProcResources r0 = read_proc_resources(::getpid());
        int64_t begin_ns = monotonic_ns();

        if (opt.mode == "window") {
            size_t sent = 0, completed = 0;
            auto send_next = [&] {
                uint64_t seq = opt.warmup + sent;
                ++sent;
                int64_t t0 = monotonic_ns();
                fill_upstream(buf.data(), opt.bytes, seq, t0, kFlagData);
                if (!tp->send_up(buf.data(), opt.bytes)) {
                    ++send_failures;
                }
            };
            for (size_t k = 0; k < std::min(opt.samples, opt.window); ++k) send_next();
            while (completed < opt.samples) {
                AckFrame ack{};
                require(tp->recv_ack(ack, 15000),
                        "Window ack timeout; sent=" + std::to_string(sent) +
                        " completed=" + std::to_string(completed));
                if (ack.flags == kFlagProbe) continue;
                int64_t t4 = monotonic_ns();
                if (ack.seq < opt.warmup || ack.seq >= opt.warmup + opt.samples ||
                    ack.checksum != expected_checksum(ack.seq, opt.bytes)) {
                    ++corrupted;
                } else {
                    LoopSample s;
                    s.seq = ack.seq;
                    s.loop_us = static_cast<double>(t4 - ack.t0_ns) / 1000.0;
                    s.up_us = static_cast<double>(ack.t1_ns - ack.t0_ns) / 1000.0;
                    s.py_proc_us = static_cast<double>(ack.t2_ns - ack.t1_ns) / 1000.0;
                    s.down_ack_us = static_cast<double>(t4 - ack.t2_ns) / 1000.0;
                    s.p2_to_p3_us = static_cast<double>(ack.t3_ns - ack.t2_ns) / 1000.0;
                    s.p3_to_p1_us = static_cast<double>(t4 - ack.t3_ns) / 1000.0;
                    results.push_back(s);
                }
                ++completed;
                if (sent < opt.samples) send_next();
            }
        } else {
            // Periodic mode (E2): sender thread sends at fixed rate_hz, main thread collects ACKs
            const double period_ns_d = 1e9 / opt.rate_hz;
            const int64_t period_ns = static_cast<int64_t>(std::llround(period_ns_d));
            std::atomic<bool> sender_done{false};
            std::thread sender([&] {
                std::vector<uint8_t> sbuf(opt.bytes, 'x');
                int64_t start_ns = monotonic_ns() + 10000000LL;
                for (size_t k = 0; k < opt.samples; ++k) {
                    int64_t sched_ns = start_ns + static_cast<int64_t>(k) * period_ns;
                    sleep_until_monotonic_ns(sched_ns);
                    uint64_t seq = opt.warmup + k;
                    int64_t t0 = monotonic_ns();
                    fill_upstream(sbuf.data(), opt.bytes, seq, t0, kFlagData);
                    if (!tp->send_up(sbuf.data(), opt.bytes)) {
                        ++send_failures;
                    }
                }
                sender_done.store(true, std::memory_order_release);
            });

            int idle_ms = 0;
            while (results.size() + corrupted < opt.samples) {
                AckFrame ack{};
                if (!tp->recv_ack(ack, 100)) {
                    if (sender_done.load(std::memory_order_acquire)) {
                        idle_ms += 100;
                        if (idle_ms >= 3000) break;
                    }
                    continue;
                }
                idle_ms = 0;
                if (ack.flags == kFlagProbe) continue;
                int64_t t4 = monotonic_ns();
                if (ack.seq < opt.warmup || ack.seq >= opt.warmup + opt.samples ||
                    ack.checksum != expected_checksum(ack.seq, opt.bytes)) {
                    ++corrupted;
                    continue;
                }
                int64_t loop_ns = t4 - ack.t0_ns;
                if (loop_ns > deadline_ns) ++deadline_miss;
                LoopSample s;
                s.seq = ack.seq;
                s.loop_us = static_cast<double>(loop_ns) / 1000.0;
                s.up_us = static_cast<double>(ack.t1_ns - ack.t0_ns) / 1000.0;
                s.py_proc_us = static_cast<double>(ack.t2_ns - ack.t1_ns) / 1000.0;
                s.down_ack_us = static_cast<double>(t4 - ack.t2_ns) / 1000.0;
                s.p2_to_p3_us = static_cast<double>(ack.t3_ns - ack.t2_ns) / 1000.0;
                s.p3_to_p1_us = static_cast<double>(t4 - ack.t3_ns) / 1000.0;
                results.push_back(s);
            }
            if (sender.joinable()) sender.join();
        }

        int64_t end_ns = monotonic_ns();
        auto r1 = read_proc_resources(::getpid());

        // Send stop sentinel downstream so P2 and P3 exit cleanly
        fill_upstream(buf.data(), opt.bytes, opt.warmup + opt.samples, monotonic_ns(), kFlagStop);
        tp->send_up(buf.data(), opt.bytes);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));

        auto extract = [&](auto fn) {
            std::vector<double> v;
            v.reserve(results.size());
            for (const auto& s : results) v.push_back(fn(s));
            std::sort(v.begin(), v.end());
            return v;
        };
        auto mean_of = [](const std::vector<double>& v) {
            return v.empty() ? 0.0 : std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
        };
        auto s_loop = extract([](const LoopSample& s) { return s.loop_us; });
        auto s_up = extract([](const LoopSample& s) { return s.up_us; });
        auto s_py = extract([](const LoopSample& s) { return s.py_proc_us; });
        auto s_down = extract([](const LoopSample& s) { return s.down_ack_us; });
        auto s_p23 = extract([](const LoopSample& s) { return s.p2_to_p3_us; });
        auto s_p31 = extract([](const LoopSample& s) { return s.p3_to_p1_us; });

        double elapsed_s = static_cast<double>(end_ns - begin_ns) / 1e9;
        uint64_t received = results.size();
        uint64_t dropped = (opt.samples > received) ? (opt.samples - received) : 0;
        uint64_t total_violations = deadline_miss + dropped + corrupted;

        Json j = {
            {"role", "p1"}, {"backend", opt.backend}, {"rmw", tp->rmw()},
            {"mode", opt.mode}, {"bytes", opt.bytes},
            {"window", opt.window}, {"rate_hz", opt.rate_hz}, {"deadline_ms", opt.deadline_ms},
            {"warmup", opt.warmup}, {"samples", opt.samples},
            {"sent_count", opt.samples - send_failures}, {"send_failures", send_failures},
            {"received_count", received}, {"dropped_count", dropped},
            {"corrupted_count", corrupted}, {"deadline_miss_count", deadline_miss},
            {"on_time_rate", static_cast<double>(opt.samples > total_violations ? opt.samples - total_violations : 0) / static_cast<double>(opt.samples)},
            {"loops_per_s", elapsed_s > 0.0 ? static_cast<double>(received) / elapsed_s : 0.0},
            {"upstream_mib_s", elapsed_s > 0.0 ? static_cast<double>(received) * static_cast<double>(opt.bytes) / elapsed_s / (1024.0 * 1024.0) : 0.0},
            {"loop_us_mean", mean_of(s_loop)},
            {"loop_us_p50", quantile_sorted(s_loop, 0.50)},
            {"loop_us_p95", quantile_sorted(s_loop, 0.95)},
            {"loop_us_p99", quantile_sorted(s_loop, 0.99)},
            {"loop_us_p999", quantile_sorted(s_loop, 0.999)},
            {"loop_us_max", s_loop.empty() ? 0.0 : s_loop.back()},
            {"stage_p1_to_p2_us_p50", quantile_sorted(s_up, 0.50)},
            {"stage_p1_to_p2_us_p99", quantile_sorted(s_up, 0.99)},
            {"stage_p1_to_p2_us_mean", mean_of(s_up)},
            {"stage_p2_proc_us_p50", quantile_sorted(s_py, 0.50)},
            {"stage_p2_proc_us_p99", quantile_sorted(s_py, 0.99)},
            {"stage_p2_proc_us_mean", mean_of(s_py)},
            {"stage_p2_to_p3_to_p1_us_p50", quantile_sorted(s_down, 0.50)},
            {"stage_p2_to_p3_to_p1_us_p99", quantile_sorted(s_down, 0.99)},
            {"stage_p2_to_p3_to_p1_us_mean", mean_of(s_down)},
            {"stage_p2_to_p3_us_p50", quantile_sorted(s_p23, 0.50)},
            {"stage_p3_to_p1_us_p50", quantile_sorted(s_p31, 0.50)},
            {"elapsed_s", elapsed_s},
            {"cpu_s", r1.cpu_s - r0.cpu_s},
            {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        tp->close();
        return 0;
    } catch (...) {
        tp->close();
        throw;
    }
}

int run_p3(const Options& opt) {
    auto r0 = read_proc_resources(::getpid());
    int64_t t0 = monotonic_ns();
    uint64_t processed = 0;

    if (opt.backend == "r2r_shm") {
        Ring down_ring, ack_ring;
        std::string err;
        require(down_ring.open(Ring::make_name(opt.prefix + "/p2_to_p3"), 4u << 20, Ring::Role::CONSUMER, &err), "SHM down: " + err);
        require(ack_ring.open(Ring::make_name(opt.prefix + "/p3_to_p1"), 4u << 20, Ring::Role::PRODUCER, &err), "SHM ack: " + err);
        write_ready_file(opt.ready_path);

        std::vector<char> rx;
        while (!g_stopping) {
            if (!down_ring.read(rx, 200)) continue;
            int64_t t3 = monotonic_ns();
            if (rx.size() < sizeof(DownHeader)) continue;
            DownHeader dh{};
            std::memcpy(&dh, rx.data(), sizeof(dh));
            if (dh.flags == kFlagStop) break;
            AckFrame ack{dh.seq, dh.t0_ns, dh.t1_ns, dh.t2_ns, t3, dh.flags, dh.checksum, 0};
            require(ack_ring.write(&ack, sizeof(ack), 5000, &err), "SHM ack write: " + err);
            if (dh.flags == kFlagData) ++processed;
        }
        auto r1 = read_proc_resources(::getpid());
        Json j = {
            {"role", "p3"}, {"backend", "r2r_shm"}, {"processed", processed},
            {"elapsed_s", static_cast<double>(monotonic_ns() - t0) / 1e9},
            {"cpu_s", r1.cpu_s - r0.cpu_s},
            {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        down_ring.close(true);
        ack_ring.close(true);
        return 0;
    }

    if (opt.backend == "r2r_zenoh") {
        Bridge bridge;
        std::string err;
        // P3 listens on opt.endpoint; P2 listens on opt.endpoint2 and connects to P3; P1 connects to both.
        require(bridge.open(make_zenoh_config({opt.endpoint}, {}), &err), "Zenoh open: " + err);
        Bridge::StreamOptions popts;
        popts.congestion_control = Bridge::CongestionControl::Block;
        Bridge::StreamOptions sopts;
        sopts.queue_max_messages = 128;
        require(bridge.declare_subscriber("down", "r2r/pipe/" + opt.prefix + "/p2_to_p3", sopts, &err), err);
        require(bridge.declare_publisher("ack", "r2r/pipe/" + opt.prefix + "/p3_to_p1", popts, &err), err);
        write_ready_file(opt.ready_path);

        Bridge::ReceivedData rx;
        while (!g_stopping) {
            if (!bridge.read_owned("down", 200, rx)) continue;
            int64_t t3 = monotonic_ns();
            auto v = rx.view();
            if (v.size() < sizeof(DownHeader)) continue;
            DownHeader dh{};
            std::memcpy(&dh, v.data(), sizeof(dh));
            if (dh.flags == kFlagStop) break;
            AckFrame ack{dh.seq, dh.t0_ns, dh.t1_ns, dh.t2_ns, t3, dh.flags, dh.checksum, 0};
            require(bridge.publish("ack", reinterpret_cast<const char*>(&ack), sizeof(ack), &err), "Zenoh ack pub: " + err);
            if (dh.flags == kFlagData) ++processed;
        }
        auto r1 = read_proc_resources(::getpid());
        Json j = {
            {"role", "p3"}, {"backend", "r2r_zenoh"}, {"processed", processed},
            {"elapsed_s", static_cast<double>(monotonic_ns() - t0) / 1e9},
            {"cpu_s", r1.cpu_s - r0.cpu_s},
            {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
            {"pid", ::getpid()}
        };
        write_json_file(opt.out_path, j);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        bridge.close();
        return 0;
    }

    // ROS 2 P3
    rclcpp::init(0, nullptr, rclcpp::InitOptions(), rclcpp::SignalHandlerOptions::None);
    auto node = std::make_shared<rclcpp::Node>("pipe_" + opt.prefix + "_p3");
    auto qos = rclcpp::QoS(16).reliable().durability_volatile();
    auto ack_pub = node->create_publisher<Message>("/" + opt.prefix + "/p3_to_p1", qos);
    std::atomic<bool> stop_seen{false};
    std::atomic<uint64_t> proc_cnt{0};
    auto sub = node->create_subscription<Message>(
        "/" + opt.prefix + "/p2_to_p3", qos, [&](Message::UniquePtr msg) {
            int64_t t3 = monotonic_ns();
            if (msg->data.size() < sizeof(DownHeader)) return;
            DownHeader dh{};
            std::memcpy(&dh, msg->data.data(), sizeof(dh));
            if (dh.flags == kFlagStop) {
                stop_seen.store(true, std::memory_order_release);
                return;
            }
            AckFrame ack{dh.seq, dh.t0_ns, dh.t1_ns, dh.t2_ns, t3, dh.flags, dh.checksum, 0};
            auto out = std::make_unique<Message>();
            out->data.resize(sizeof(ack));
            std::memcpy(out->data.data(), &ack, sizeof(ack));
            ack_pub->publish(std::move(out));
            if (dh.flags == kFlagData) proc_cnt.fetch_add(1, std::memory_order_relaxed);
        });
    rclcpp::executors::SingleThreadedExecutor exec;
    exec.add_node(node);
    std::thread spin([&] { exec.spin(); });
    write_ready_file(opt.ready_path);

    auto deadline = monotonic_ns() + 180LL * 1000000000LL;
    while (!g_stopping && !stop_seen.load(std::memory_order_acquire) && monotonic_ns() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    auto r1 = read_proc_resources(::getpid());
    std::string rmw_id = rmw_get_implementation_identifier();
    exec.cancel();
    if (spin.joinable()) spin.join();
    rclcpp::shutdown();

    Json j = {
        {"role", "p3"}, {"backend", "ros"}, {"rmw", rmw_id},
        {"processed", proc_cnt.load()},
        {"elapsed_s", static_cast<double>(monotonic_ns() - t0) / 1e9},
        {"cpu_s", r1.cpu_s - r0.cpu_s},
        {"rss_before_mib", r0.rss_mib}, {"rss_after_mib", r1.rss_mib},
        {"pid", ::getpid()}
    };
    write_json_file(opt.out_path, j);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGTERM, handle_signal);
    std::signal(SIGINT, handle_signal);
    spdlog::set_level(spdlog::level::warn);
    try {
        Options opt(argc, argv);
        return opt.role == "p1" ? run_p1(opt) : run_p3(opt);
    } catch (const std::exception& e) {
        std::cerr << "[pipeline_cpp_endpoints] ERROR: " << e.what() << "\n";
        return 1;
    }
}
