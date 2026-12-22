// WorkerZenohBridge unit testing
//
// In two groups:
//   Default group - do not open pure logical examples of Zenoh sessions, always run
//   [zenoh] Group - Recycle example for a genuine session, involving a web house
//
// Run : ctest --test-dir build            ( and run ).
//       build/bin/test_worker_zenoh_bridge "~[zenoh]"   ( only runs purely logical ).

#include "catch.hpp"

#include "r2r/core/worker_zenoh_bridge.hpp"

#include <unistd.h>  // getpid
#include <sys/mman.h>
#include <fcntl.h>
#include <cstring>

#include <chrono>
#include <future>
#include <string>
#include <thread>

using r2r::core::WorkerZenohBridge;

namespace {

// Each example uses a stand-alone topic to avoid multiple operations in the same network.
std::string unique_topic(const std::string& suffix) {
    static int counter = 0;
    return "r2r/test/bridge/" + std::to_string(::getpid()) + "/" +
           std::to_string(++counter) + "/" + suffix;
}

// Roundup within single process: waiting for subscription callback to put data into the buffer zone
bool wait_for_pending(const WorkerZenohBridge& bridge, const std::string& stream_id,
                      size_t expected, int timeout_ms = 3000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (bridge.pending_count(stream_id) >= expected) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

}  // namespace

// =============================================================================
// Behaviour when a session is not opened
// =============================================================================

TEST_CASE("未打开会话时 is_open 为假", "[bridge]") {
    WorkerZenohBridge bridge;
    REQUIRE_FALSE(bridge.is_open());
}

TEST_CASE("未打开会话时声明流失败且给出原因", "[bridge]") {
    WorkerZenohBridge bridge;
    std::string err;

    REQUIRE_FALSE(bridge.declare_publisher("0", "r2r/test/nosession", &err));
    REQUIRE_FALSE(err.empty());

    err.clear();
    REQUIRE_FALSE(bridge.declare_subscriber("1", "r2r/test/nosession", &err));
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("向未声明的流发布失败", "[bridge]") {
    WorkerZenohBridge bridge;
    std::string err;
    const char payload[] = "hello";
    REQUIRE_FALSE(bridge.publish("0", payload, sizeof(payload) - 1, &err));
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("从未声明的流读取失败", "[bridge]") {
    WorkerZenohBridge bridge;
    std::vector<char> out;
    REQUIRE_FALSE(bridge.read("0", 10, out));
    REQUIRE(out.empty());
}

TEST_CASE("未知流的 pending_count 为 0", "[bridge]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.pending_count("nope") == 0);
}

TEST_CASE("初始统计全为 0", "[bridge]") {
    WorkerZenohBridge bridge;
    auto s = bridge.get_stats();
    REQUIRE(s.publishers == 0);
    REQUIRE(s.subscribers == 0);
    REQUIRE(s.messages_published == 0);
    REQUIRE(s.messages_received == 0);
    REQUIRE(s.bytes_published == 0);
    REQUIRE(s.bytes_received == 0);
}

TEST_CASE("非法配置 JSON 导致 open 失败而非崩溃", "[bridge]") {
    WorkerZenohBridge bridge;
    std::string err;
    REQUIRE_FALSE(bridge.open("{ this is not json", &err));
    REQUIRE_FALSE(err.empty());
    REQUIRE_FALSE(bridge.is_open());
}

TEST_CASE("未打开会话时 close 是安全的空操作", "[bridge]") {
    WorkerZenohBridge bridge;
    bridge.close();
    bridge.close();  // Repeating calls is equally safe.
    REQUIRE_FALSE(bridge.is_open());
}

// =============================================================================
// Requires a real Zenoh session return loop example
// =============================================================================

TEST_CASE("空配置可打开会话且 open 幂等", "[zenoh]") {
    WorkerZenohBridge bridge;
    std::string err;

    REQUIRE(bridge.open("{}", &err));
    REQUIRE(bridge.is_open());

    // open returns directly to true, does not rebuild the session
    REQUIRE(bridge.open("{}", &err));
    REQUIRE(bridge.is_open());

    bridge.close();
    REQUIRE_FALSE(bridge.is_open());
}

TEST_CASE("mode 显式指定 peer 可打开", "[zenoh]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open(R"({"mode":"peer"})"));
    REQUIRE(bridge.is_open());
}

TEST_CASE("Managed Zenoh first frame waits for every consumer's data subscription", "[zenoh][ready]") {
    WorkerZenohBridge producer, first, second;
    REQUIRE(producer.open("{}"));
    REQUIRE(first.open("{}"));
    REQUIRE(second.open("{}"));
    auto topic = unique_topic("ready_fanout");
    WorkerZenohBridge::StreamOptions output;
    output.expected_consumers = {"first", "second"};
    output.ready_timeout_ms = 3000;
    REQUIRE(producer.declare_publisher("out", topic, output));
    std::string error;
    const bool lazy = GENERATE(false, true);
    auto sending = std::async(std::launch::async, [&] {
        return lazy ? producer.publish_topic("out", topic, "first frame", 11, &error)
                    : producer.publish("out", "first frame", 11, &error);
    });
    REQUIRE(sending.wait_for(std::chrono::milliseconds(60)) == std::future_status::timeout);
    WorkerZenohBridge::StreamOptions input;
    input.consumer_id = "first";
    REQUIRE(first.declare_subscriber("in", topic, input));
    REQUIRE(sending.wait_for(std::chrono::milliseconds(60)) == std::future_status::timeout);
    input.consumer_id = "second";
    REQUIRE(second.declare_subscriber("in", topic, input));
    REQUIRE(sending.wait_for(std::chrono::seconds(4)) == std::future_status::ready);
    INFO(error);
    REQUIRE(sending.get());
    std::vector<char> a, b;
    REQUIRE(first.read("in", 2000, a));
    REQUIRE(second.read("in", 2000, b));
    CHECK(std::string(a.begin(), a.end()) == "first frame");
    CHECK(std::string(b.begin(), b.end()) == "first frame");
    CHECK(first.pending_count("in") == 0); // probes are control frames, never user data
    CHECK(second.pending_count("in") == 0);
}

TEST_CASE("Missing managed consumer fails first write instead of dropping it silently", "[zenoh][ready]") {
    WorkerZenohBridge producer, first;
    REQUIRE(producer.open("{}"));
    REQUIRE(first.open("{}"));
    auto topic = unique_topic("ready_timeout");
    WorkerZenohBridge::StreamOptions output;
    output.expected_consumers = {"first", "absent"};
    output.ready_timeout_ms = 250;
    REQUIRE(producer.declare_publisher("out", topic, output));
    WorkerZenohBridge::StreamOptions input;
    input.consumer_id = "first";
    REQUIRE(first.declare_subscriber("in", topic, input));
    std::string error;
    CHECK_FALSE(producer.publish("out", "frame", 5, &error));
    CHECK(error.find("readiness timeout") != std::string::npos);
    CHECK(first.pending_count("in") == 0);
}

TEST_CASE("One global signal wildcard receives later session signals", "[zenoh][signal]") {
    WorkerZenohBridge worker, sender;
    REQUIRE(worker.open("{}"));
    REQUIRE(sender.open("{}"));
    REQUIRE(worker.subscribe_signal("r2r/signal/**"));
    const auto topic = "r2r/signal/" + unique_topic("signal") + "/source/ready";
    REQUIRE(sender.declare_publisher("signal", topic));
    std::string data;
    auto received = std::async(std::launch::async, [&] {
        return worker.wait_signal("ready", 2000, &data);
    });
    // An unrelated session did not need to subscribe during step execution.
    for (int attempt = 0; attempt < 30 &&
         received.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready; ++attempt) {
        REQUIRE(sender.publish("signal", "payload", 7));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(received.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    REQUIRE(received.get());
    CHECK(data == "payload");
}

TEST_CASE("同一 stream_id 重复声明是幂等的", "[zenoh]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));

    std::string topic = unique_topic("idempotent");
    REQUIRE(bridge.declare_publisher("0", topic));
    REQUIRE(bridge.declare_publisher("0", topic));
    REQUIRE(bridge.get_stats().publishers == 1);

    std::string in_topic = unique_topic("idempotent_in");
    REQUIRE(bridge.declare_subscriber("1", in_topic));
    REQUIRE(bridge.declare_subscriber("1", in_topic));
    REQUIRE(bridge.get_stats().subscribers == 1);
}

TEST_CASE("发布的数据能被同会话的订阅者收到", "[zenoh]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));

    std::string topic = unique_topic("roundtrip");
    // Subscriptions before publishing: Zenoh defaults not to keep history
    REQUIRE(bridge.declare_subscriber("in", topic));
    REQUIRE(bridge.declare_publisher("out", topic));

    const std::string payload = "hello stream";
    REQUIRE(bridge.publish("out", payload.data(), payload.size()));

    REQUIRE(wait_for_pending(bridge, "in", 1));

    std::vector<char> out;
    REQUIRE(bridge.read("in", 1000, out));
    REQUIRE(std::string(out.begin(), out.end()) == payload);
}

TEST_CASE("Retained input survives retirement and reusable reads release old buffers", "[zenoh][queue]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));
    const auto topic = unique_topic("retained");
    REQUIRE(bridge.declare_subscriber("in", topic));
    REQUIRE(bridge.declare_publisher("out", topic));
    const std::string payload(1024 * 1024, 'r');
    REQUIRE(bridge.publish("out", payload.data(), payload.size()));
    REQUIRE(wait_for_pending(bridge, "in", 1));
    WorkerZenohBridge::ReceivedData data;
    REQUIRE(bridge.read_owned("in", 1000, data));
    REQUIRE(data.retained.has_value());
    CHECK(data.owned.empty());
    REQUIRE(bridge.input_queue_stats().at("in").bytes == 0);
    bridge.close();
    CHECK(data.view() == payload);
    REQUIRE_FALSE(bridge.read_owned("in", 0, data));
    CHECK_FALSE(data.retained.has_value());
    CHECK(data.size() == 0);
}

TEST_CASE("含内嵌 NUL 的二进制数据不被截断", "[zenoh]") {
    // For example: publish() must be constructed in a visible length of BytesView,
    // If you rely on the C string syntax, the data will be cut at the first '\0'
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));

    std::string topic = unique_topic("binary");
    REQUIRE(bridge.declare_subscriber("in", topic));
    REQUIRE(bridge.declare_publisher("out", topic));

    const std::string payload("ab\0cd\0\0ef", 9);
    REQUIRE(payload.size() == 9);
    REQUIRE(bridge.publish("out", payload.data(), payload.size()));

    REQUIRE(wait_for_pending(bridge, "in", 1));

    std::vector<char> out;
    REQUIRE(bridge.read("in", 1000, out));
    REQUIRE(out.size() == 9);
    REQUIRE(std::string(out.data(), out.size()) == payload);
}

TEST_CASE("多条消息按 FIFO 顺序读出", "[zenoh]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));

    std::string topic = unique_topic("fifo");
    REQUIRE(bridge.declare_subscriber("in", topic));
    REQUIRE(bridge.declare_publisher("out", topic));

    const int count = 5;
    for (int i = 0; i < count; ++i) {
        std::string msg = "msg-" + std::to_string(i);
        REQUIRE(bridge.publish("out", msg.data(), msg.size()));
    }

    REQUIRE(wait_for_pending(bridge, "in", count));

    for (int i = 0; i < count; ++i) {
        std::vector<char> out;
        REQUIRE(bridge.read("in", 1000, out));
        REQUIRE(std::string(out.begin(), out.end()) == "msg-" + std::to_string(i));
    }

    // Timeout after emptying
    std::vector<char> out;
    REQUIRE_FALSE(bridge.read("in", 50, out));
}

TEST_CASE("无数据时 read 在超时后返回", "[zenoh]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));

    std::string topic = unique_topic("timeout");
    REQUIRE(bridge.declare_subscriber("in", topic));

    auto start = std::chrono::steady_clock::now();
    std::vector<char> out;
    REQUIRE_FALSE(bridge.read("in", 200, out));
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();

    // Should have waited, not returned immediately.
    REQUIRE(elapsed >= 150);
    // Shouldn't be significantly above the time limit.
    REQUIRE(elapsed < 2000);
}

TEST_CASE("timeout_ms 为 0 时立即返回", "[zenoh]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));

    std::string topic = unique_topic("nonblock");
    REQUIRE(bridge.declare_subscriber("in", topic));

    auto start = std::chrono::steady_clock::now();
    std::vector<char> out;
    REQUIRE_FALSE(bridge.read("in", 0, out));
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();
    REQUIRE(elapsed < 100);
}

TEST_CASE("统计信息随收发更新", "[zenoh]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));

    std::string topic = unique_topic("stats");
    REQUIRE(bridge.declare_subscriber("in", topic));
    REQUIRE(bridge.declare_publisher("out", topic));

    const std::string payload = "1234567890";  // 10 bytes
    REQUIRE(bridge.publish("out", payload.data(), payload.size()));
    REQUIRE(wait_for_pending(bridge, "in", 1));

    auto s = bridge.get_stats();
    REQUIRE(s.publishers == 1);
    REQUIRE(s.subscribers == 1);
    REQUIRE(s.messages_published == 1);
    REQUIRE(s.bytes_published == 10);
    REQUIRE(s.messages_received == 1);
    REQUIRE(s.bytes_received == 10);
}

TEST_CASE("close 之后可重新打开并重新声明", "[zenoh]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));

    std::string topic = unique_topic("reopen");
    REQUIRE(bridge.declare_publisher("out", topic));
    REQUIRE(bridge.get_stats().publishers == 1);

    bridge.close();
    REQUIRE_FALSE(bridge.is_open());
    // close() released all publisher/subscriber.
    REQUIRE(bridge.get_stats().publishers == 0);

    REQUIRE(bridge.open("{}"));
    REQUIRE(bridge.declare_publisher("out", topic));
    REQUIRE(bridge.get_stats().publishers == 1);
}

TEST_CASE("空的 connect endpoints 数组可接受", "[zenoh]") {
    WorkerZenohBridge bridge;
    std::string err;
    REQUIRE(bridge.open(R"({"mode":"peer","connect":{"endpoints":[]}})", &err));
    REQUIRE(bridge.is_open());
}

TEST_CASE("订阅回调线程与读取线程并发安全", "[zenoh]") {
    // Subscribe to callback running on Zenoh threads, which read() is calling;
    // This example validates that there is no data competition or loss of information when both are sent together
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));

    std::string topic = unique_topic("concurrent");
    REQUIRE(bridge.declare_subscriber("in", topic));
    REQUIRE(bridge.declare_publisher("out", topic));

    const int count = 50;
    std::thread producer([&bridge, count]() {
        for (int i = 0; i < count; ++i) {
            std::string msg = "m" + std::to_string(i);
            bridge.publish("out", msg.data(), msg.size());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    int received = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (received < count && std::chrono::steady_clock::now() < deadline) {
        std::vector<char> out;
        if (bridge.read("in", 200, out)) ++received;
    }
    producer.join();

    REQUIRE(received == count);
}

TEST_CASE("WorkerZenohBridge forwards and validates discovery config", "[zenoh]") {
    r2r::core::WorkerZenohBridge bridge;
    std::string error;
    REQUIRE_FALSE(bridge.open(R"({"scouting":{"multicast":{"enabled":"invalid-boolean"}}})", &error));
    REQUIRE_FALSE(error.empty());
    REQUIRE(bridge.open(R"({"mode":"peer","scouting":{"multicast":{"enabled":false},"gossip":{"enabled":false}}})", &error));
    REQUIRE(bridge.is_open());
    bridge.close();
}

TEST_CASE("Zenoh input queues enforce message and byte bounds", "[zenoh][queue]") {
    using Policy = WorkerZenohBridge::OverflowPolicy;
    const auto policy = GENERATE(Policy::DropOldest, Policy::DropNewest, Policy::Latest);
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));
    auto topic = unique_topic("bounded");
    WorkerZenohBridge::StreamOptions opts;
    opts.queue_max_messages = 3;
    opts.queue_max_bytes = 6;
    opts.overflow_policy = policy;
    REQUIRE(bridge.declare_subscriber("in", topic, opts));
    REQUIRE(bridge.declare_publisher("out", topic));
    auto received = [&](size_t count) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (bridge.get_stats().messages_received < count && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return bridge.get_stats().messages_received >= count;
    };
    for (int i = 0; i < 5; ++i) {
        std::string data(2, static_cast<char>('0' + i));
        REQUIRE(bridge.publish("out", data.data(), data.size()));
        REQUIRE(received(i + 1));
        auto s = bridge.input_queue_stats().at("in");
        REQUIRE(s.messages <= 3);
        REQUIRE(s.bytes <= 6);
    }
    // An oversized frame must preserve existing pending data for every policy.
    REQUIRE(bridge.publish("out", "oversize", 8));
    REQUIRE(received(6));
    auto s = bridge.input_queue_stats().at("in");
    REQUIRE(s.oversized == 1);
    REQUIRE(s.dropped == (policy == Policy::Latest ? 5 : 3));
    REQUIRE(s.messages == (policy == Policy::Latest ? 1 : 3));
    REQUIRE(s.high_water_bytes <= 6);
    REQUIRE(s.oldest_age_ms >= 0);
    std::vector<char> out;
    int first = policy == Policy::DropNewest ? 0 : (policy == Policy::Latest ? 4 : 2);
    int last = policy == Policy::DropNewest ? 2 : 4;
    for (int i = first; i <= last; ++i) {
        REQUIRE(bridge.read("in", 0, out));
        REQUIRE(std::string(out.begin(), out.end()) == std::string(2, static_cast<char>('0'+i)));
    }
    REQUIRE(bridge.input_queue_stats().at("in").bytes == 0);
    REQUIRE(bridge.get_stats().queued_messages == 0);
}

TEST_CASE("Zenoh byte bound evicts variable frames and rejects zero limits", "[zenoh][queue]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open("{}"));
    WorkerZenohBridge::StreamOptions opts;
    opts.queue_max_messages = 100;
    opts.queue_max_bytes = 5;
    const auto topic = unique_topic("bytes");
    REQUIRE(bridge.declare_subscriber("in", topic, opts));
    REQUIRE(bridge.declare_publisher("out", topic));
    REQUIRE(bridge.publish("out", "1234", 4));
    REQUIRE(wait_for_pending(bridge, "in", 1));
    REQUIRE(bridge.publish("out", "abc", 3));
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (bridge.get_stats().messages_received < 2 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(bridge.get_stats().messages_received == 2);
    auto s = bridge.input_queue_stats().at("in");
    REQUIRE(s.messages == 1);
    REQUIRE(s.bytes == 3);
    REQUIRE(s.dropped_bytes == 4);
    opts.queue_max_bytes = 0;
    std::string error;
    REQUIRE_FALSE(bridge.declare_subscriber("invalid", unique_topic("invalid"), opts, &error));
    REQUIRE_FALSE(error.empty());
}

TEST_CASE("Retiring an input wakes reads and permits immediate redeclaration", "[queue]") {
    const bool shm = GENERATE(false, true);
    WorkerZenohBridge bridge;
    if (!shm) REQUIRE(bridge.open("{}"));
    WorkerZenohBridge::StreamOptions opts;
    opts.transport = shm ? WorkerZenohBridge::Transport::SHM : WorkerZenohBridge::Transport::ZENOH;
    opts.shm_capacity = 4096;
    auto topic = unique_topic("retire");
    REQUIRE(bridge.declare_subscriber("in", topic, opts));
    REQUIRE(bridge.declare_publisher("out", topic, opts));
    auto read = std::async(std::launch::async, [&] {
        std::vector<char> data;
        return bridge.read("in", 3000, data);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(bridge.undeclare("in"));
    auto status = read.wait_for(std::chrono::milliseconds(400));
    REQUIRE(status == std::future_status::ready);
    REQUIRE_FALSE(read.get());
    REQUIRE(bridge.declare_subscriber("in", unique_topic("replacement"), opts));
    bridge.release_streams();
}

TEST_CASE("Full SHM output does not stall an unrelated stream", "[bridge][shm][wake]") {
    WorkerZenohBridge bridge;
    WorkerZenohBridge::StreamOptions opts;
    opts.transport = WorkerZenohBridge::Transport::SHM;
    opts.shm_capacity = 4096;
    opts.shm_write_timeout_ms = 3000;
    auto slow = unique_topic("slow");
    auto fast = unique_topic("fast");
    REQUIRE(bridge.declare_publisher("slow", slow, opts));
    REQUIRE(bridge.declare_subscriber("slow", slow, opts));
    REQUIRE(bridge.declare_publisher("fast", fast, opts));
    REQUIRE(bridge.declare_subscriber("fast", fast, opts));
    std::string full(4092, 'a');
    REQUIRE(bridge.publish("slow", full.data(), full.size()));
    auto blocked = std::async(std::launch::async, [&] { return bridge.publish("slow", "b", 1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    auto begin = std::chrono::steady_clock::now();
    REQUIRE(bridge.publish("fast", "x", 1));
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::milliseconds(200));
    std::vector<char> out;
    REQUIRE(bridge.read("fast", 0, out));
    CHECK(out.size() == 1);
    REQUIRE(bridge.undeclare("slow")); // retire publisher; wakes blocked write
    REQUIRE(blocked.wait_for(std::chrono::milliseconds(400)) == std::future_status::ready);
    REQUIRE_FALSE(blocked.get());
    bridge.release_streams();
}

TEST_CASE("SHM protocol mismatch fails rather than silently switching only one peer", "[bridge]") {
    const auto topic = unique_topic("wrong-version");
    const auto name = r2r::core::ShmRingBuffer::make_name(topic);
    r2r::core::ShmRingBuffer producer;
    REQUIRE(producer.open(name, 4096, r2r::core::ShmRingBuffer::Role::PRODUCER));
    const auto path = "/" + name;
    const int fd = ::shm_open(path.c_str(), O_RDWR, 0600);
    REQUIRE(fd >= 0);
    void* addr = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    REQUIRE(addr != MAP_FAILED);
    // The first three fixed protocol words are init_state, magic, version.
    constexpr size_t version_offset = sizeof(uint32_t) * 2;
    uint32_t original = 0;
    std::memcpy(&original, static_cast<char*>(addr) + version_offset, sizeof(original));
    REQUIRE(original == r2r::core::ShmRingBuffer::kVersion);
    uint32_t previous = original - 1;
    std::memcpy(static_cast<char*>(addr) + version_offset, &previous, sizeof(previous));
    WorkerZenohBridge bridge; // deliberately do NOT open Zenoh: fallback would fail for the wrong reason
    WorkerZenohBridge::StreamOptions options;
    options.transport = WorkerZenohBridge::Transport::SHM;
    std::string error;
    CHECK_FALSE(bridge.declare_subscriber("in", topic, options, &error));
    CHECK(error.find("版本不符") != std::string::npos);
    error.clear();
    CHECK_FALSE(bridge.declare_publisher("out", topic, options, &error));
    CHECK(error.find("版本不符") != std::string::npos);
    std::memcpy(static_cast<char*>(addr) + version_offset, &original, sizeof(original));
    REQUIRE(::munmap(addr, 4096) == 0);
    REQUIRE(::close(fd) == 0);
    producer.close(true);
}

TEST_CASE("Blob fetching honors local cache payloads and optional budgets", "[zenoh][blob]") {
    WorkerZenohBridge bridge;
    REQUIRE(bridge.open(R"({"mode":"peer","scouting":{"multicast":{"enabled":false},"gossip":{"enabled":false},"delay":0}})"));
    const std::string payload("a\0b",3);
    std::string error, received;
    const auto key=bridge.serve_blob(payload,&error);
    REQUIRE_FALSE(key.empty());
    REQUIRE(bridge.fetch_blob(key,1000,received,&error));
    REQUIRE(received==payload);
    REQUIRE_FALSE(bridge.fetch_blob(key,1000,received,&error,2));
    REQUIRE(received.empty());
    REQUIRE(bridge.fetch_blob(key,1000,received,&error,3));
    REQUIRE(received==payload);
}

TEST_CASE("Lazy Topic publishing follows stream retirement and rebinding", "[zenoh][topic]") {
    WorkerZenohBridge bridge;
    const auto first = unique_topic("lazy_first"), second = unique_topic("lazy_second");
    const std::string config = R"({"mode":"peer","scouting":{"multicast":{"enabled":false},"gossip":{"enabled":false},"delay":0}})";
    std::string error;
    CHECK_FALSE(bridge.publish_topic("out", first, "x", 1, &error));
    CHECK_FALSE(error.empty());
    REQUIRE(bridge.open(config));
    REQUIRE(bridge.declare_subscriber("first", first));
    const std::string payload("a\0b", 3);
    const auto send = [&](const std::string& topic, const std::string& input) {
        REQUIRE(bridge.publish_topic("out", topic, payload.data(), payload.size(), &error));
        WorkerZenohBridge::ReceivedData result;
        REQUIRE(bridge.read_owned(input, 1000, result));
        CHECK(result.view() == payload);
        CHECK(bridge.get_stats().publishers == 1);
    };
    send(first, "first");
    send(first, "first");
    REQUIRE(bridge.undeclare("out"));
    send(first, "first");
    REQUIRE(bridge.declare_subscriber("second", second));
    send(second, "second");
    CHECK(bridge.pending_count("first") == 0);
    bridge.release_streams();
    REQUIRE(bridge.declare_subscriber("first", first));
    send(first, "first");
    bridge.close();
    CHECK_FALSE(bridge.publish_topic("out", first, payload.data(), payload.size(), &error));
    REQUIRE(bridge.open(config));
    REQUIRE(bridge.declare_subscriber("first", first));
    send(first, "first");
}

TEST_CASE("Worker transmit queue defaults allow validated explicit overrides", "[zenoh][topic]") {
    WorkerZenohBridge bridge;
    std::string error;
    for (const auto& invalid : {"17", "0", "-1", "1.5", "true", "\"4\""}) {
        const auto config = std::string(R"({"transport":{"link":{"tx":{"queue":{"size":{"data":)") + invalid + "}}}}}}";
        CHECK_FALSE(bridge.open(config, &error));
        CHECK(error == "Invalid Zenoh transmit queue configuration");
    }
    REQUIRE(bridge.open(R"({"mode":"peer","scouting":{"multicast":{"enabled":false},"gossip":{"enabled":false},"delay":0},"transport":{"link":{"tx":{"queue":{"size":{"data":4}}}}}})", &error));
    CHECK(bridge.is_open());
}

TEST_CASE("Topic publishers select congestion policy before sending", "[zenoh][topic]") {
    WorkerZenohBridge bridge;
    std::string error;
    REQUIRE_FALSE(bridge.advertise_topic("out", "r2r/test/policy", "invalid", &error));
    REQUIRE(error == "congestion_control must be drop or block");
    REQUIRE(bridge.get_stats().publishers == 0);
    REQUIRE(bridge.open(R"({"mode":"peer","scouting":{"multicast":{"enabled":false},"gossip":{"enabled":false},"delay":0}})", &error));
    REQUIRE(bridge.advertise_topic("out", "r2r/test/policy", "block", &error));
    REQUIRE(bridge.advertise_topic("out", "r2r/test/policy", "block", &error));
    // The lazy publication declaration must retain the explicit policy.
    REQUIRE(bridge.declare_publisher("out", "r2r/test/policy", &error));
    REQUIRE_FALSE(bridge.advertise_topic("out", "r2r/test/policy", "drop", &error));
    REQUIRE(error.find("different congestion_control") != std::string::npos);
    REQUIRE(bridge.advertise_topic("out", "r2r/test/policy", "block", &error));
    bridge.undeclare("out");
    REQUIRE(bridge.advertise_topic("out", "r2r/test/policy", "drop", &error));
    REQUIRE_FALSE(bridge.advertise_topic("out", "r2r/test/policy", "block", &error));
    REQUIRE(bridge.publish_topic("implicit", "r2r/test/implicit", "frame", 5, &error));
    REQUIRE_FALSE(bridge.advertise_topic("implicit", "r2r/test/implicit", "block", &error));
    REQUIRE(bridge.advertise_topic("implicit", "r2r/test/implicit", "drop", &error));
}
