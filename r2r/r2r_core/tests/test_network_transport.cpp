#include "catch.hpp"
#include "r2r/transport/link_metrics.hpp"
#include "r2r/transport/zenoh_transport.hpp"
#include "r2r/transport/stream_sha256.hpp"
#include "r2r/core/config_loader.hpp"
#include <arpa/inet.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <sys/socket.h>
#include <unistd.h>

using namespace r2r::transport;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace {
struct Environment {
    std::string key, previous; bool existed;
    Environment(std::string name, const char* value) : key(std::move(name)), existed(std::getenv(key.c_str()) != nullptr) {
        if (existed) previous = std::getenv(key.c_str());
        if (value) setenv(key.c_str(), value, 1); else unsetenv(key.c_str());
    }
    ~Environment() { if (existed) setenv(key.c_str(), previous.c_str(), 1); else unsetenv(key.c_str()); }
};
struct Directory {
    fs::path path = fs::temp_directory_path() / ("r2r-network-" + std::to_string(getpid()) + "-" +
        std::to_string(LinkMetrics::Clock::now().time_since_epoch().count()));
    Directory() { fs::create_directories(path); }
    ~Directory() { std::error_code ec; fs::remove_all(path, ec); }
};
int free_port() {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{}; address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address))) throw std::runtime_error("bind");
    socklen_t size = sizeof(address); getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size);
    int port = ntohs(address.sin_port); ::close(fd); return port;
}
void write_file(const fs::path& path, const std::string& bytes) { std::ofstream(path, std::ios::binary).write(bytes.data(), bytes.size()); }
std::string read_file(const fs::path& path) { std::ifstream input(path, std::ios::binary); return {std::istreambuf_iterator<char>(input), {}}; }
std::string digest(const std::string& bytes) { StreamSha256 sha; sha.update(bytes.data(), bytes.size()); return sha.finalize(); }
}

TEST_CASE("Network metrics distinguish unknown, stale, failed and measured samples", "[network][unit]") {
    LinkMetrics metrics;
    const auto now = LinkMetrics::Clock::now();
    auto unknown = link_status_json(metrics.snapshot(now, 5000), 5000);
    CHECK(unknown["rtt_ms"].is_null()); CHECK(unknown["probe_loss_rate"].is_null());
    CHECK(unknown["throughput_mbps"].is_null());
    metrics.probe(true, 20, "", now);
    metrics.probe(false, 0, "timeout", now + 1s);
    auto measured = metrics.snapshot(now + 1s, 5000);
    CHECK(measured.measured); CHECK(measured.rtt_ms == 20); CHECK(measured.packet_loss_rate == .5);
    CHECK(measured.last_probe_error == "timeout");
    metrics.probe(true, 30, "", now + 2s);
    measured = metrics.snapshot(now + 2s, 5000);
    CHECK(measured.rtt_ms == Approx(22)); CHECK(measured.jitter_ms == Approx(2));
    CHECK(measured.last_probe_error.empty());
    metrics.transfer(1000000, .5, now + 2s);
    auto json = link_status_json(metrics.snapshot(now + 2s, 5000), 5000);
    CHECK(json["throughput_mbps"] == 16); CHECK(json["throughput_std_mbps"] == 0);
    CHECK(json["latency_source"] == "zenoh_rpc");
    metrics.transfer(2000000, .5, now + 3s, "blob_push");
    auto snap_var = metrics.snapshot(now + 3s, 5000);
    CHECK(snap_var.bandwidth_mbps == Approx(19.2));
    CHECK(snap_var.bandwidth_std_mbps > 0.0);
    CHECK_FALSE(metrics.needs_probe(now + 2s, 5000, 500));
    CHECK(metrics.needs_probe(now + 8s, 5000, 500));
    json = link_status_json(metrics.snapshot(now + 65s, 5000), 5000);
    CHECK(json["rtt_ms"].is_null()); CHECK(json["probe_loss_rate"].is_null()); CHECK(json["throughput_mbps"].is_null());
    CHECK(json["throughput_std_mbps"].is_null());
    for (int i = 0; i < 32; ++i) metrics.probe(false, 0, "timeout", now + 66s);
    CHECK(metrics.snapshot(now + 66s, 5000).packet_loss_rate == 1);
    CHECK(metrics.snapshot(now + 66s, 5000).probe_samples == 35);
}

TEST_CASE("Network configuration rejects unsupported modes and unbounded probes", "[network][unit]") {
    CHECK(r2r::TransportConfig{}.file_transfer_window == 1);
    CHECK(r2r::TransportConfig{}.zenoh_link_lease_ms == 3000);
    Directory root; const auto config = root.path / "node.yaml";
    auto load = [&](const std::string& network) {
        write_file(config, "network:\n" + network); return r2r::core::RuntimeConfig::load(config.string());
    };
    CHECK_THROWS(load("  zenoh: {mode: router}\n"));
    CHECK_THROWS(load("  zenoh: {mode: client, connect: []}\n"));
    CHECK_THROWS(load("  link_monitor: {interval_ms: 10}\n"));
    CHECK_THROWS(load("  link_monitor: {timeout_ms: 5000}\n"));
    CHECK_THROWS(load("  file_transfer: {window: 99}\n"));
    CHECK_THROWS(load("  zenoh: {link_lease_ms: 999}\n"));
    CHECK_THROWS(load("  zenoh: {link_lease_ms: 60001}\n"));
    CHECK(load("  zenoh: {link_lease_ms: 1000}\n").network.transport.zenoh_link_lease_ms == 1000);
    CHECK(load("  zenoh: {link_lease_ms: 60000}\n").network.transport.zenoh_link_lease_ms == 60000);
    CHECK(load("  zenoh: {link_lease_ms: 10000}\n").network.transport.zenoh_link_lease_ms == 10000);
    auto config_value = load("  zenoh: {mode: client, connect: ['tcp/192.0.2.1:7447']}\n  link_monitor: {enabled: false}\n  file_transfer: {window: 1}\n");
    CHECK_FALSE(config_value.network.transport.link_monitor_enabled);
    CHECK(config_value.network.transport.file_transfer_window == 1);
}

TEST_CASE("Zenoh file windows preserve checksums, cancellation and atomic publication", "[network][integration]") {
    for (const bool encrypted : {false, true}) {
        CAPTURE(encrypted);
        Directory root;
        r2r::core::ContextConfig config; config.role = "ca"; config.encrypt = encrypted;
        config.require_auth = encrypted; config.cluster_secret = "network-test-secret";
        auto context = std::make_shared<r2r::core::R2RContext>(config); REQUIRE(context->init());
        r2r::TransportConfig options; options.link_monitor_enabled = false; options.file_transfer_window = 4;
        const auto port = free_port(); const auto endpoint = "tcp/127.0.0.1:" + std::to_string(port);
        std::unique_ptr<ZenohTransport> server;
        {
            Environment isolation("R2R_ZENOH_ISOLATED", "1");
            server = std::make_unique<ZenohTransport>("peer", std::vector<std::string>{}, "127.0.0.1", "network-server", 50, context, port, std::vector<std::string>{}, options);
        }
        server->set_path_resolver([&](const std::string& path, std::string*) { return (root.path / path).string(); });
        server->start();
        Environment isolation("R2R_ZENOH_ISOLATED", nullptr);
        options.link_monitor_enabled = true; options.link_probe_interval_ms = 1000; options.link_probe_timeout_ms = 500;
        ZenohTransport client("client", {endpoint}, "127.0.0.1", "network-client", 50, context, 0, {}, options);
        client.start();
        const auto deadline = LinkMetrics::Clock::now() + 5s;
        nlohmann::json status;
        do {
            status = client.network_status();
            if (!status["peers"].empty() && status["peers"][0]["link"]["measured"] == true) break;
            std::this_thread::sleep_for(20ms);
        } while (LinkMetrics::Clock::now() < deadline);
        REQUIRE(status["peers"].size() == 1);
        REQUIRE(status["peers"][0]["link"]["measured"] == true);
        CHECK(status["nat_traversal"] == false);
        const auto samples = status["peers"][0]["link"]["probe_samples"].get<uint64_t>();
        for (int i = 0; i < 100; ++i) client.network_status();
        CHECK(client.network_status()["peers"][0]["link"]["probe_samples"].get<uint64_t>() <= samples + 1);
        CHECK(server->network_status()["monitor"]["enabled"] == false);
        CHECK(server->network_status()["peers"][0]["link"]["rtt_ms"].is_null());
        std::string bytes(8 * 1024 * 1024 + 37, '\0');
        for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<char>((i * 131 + 7) & 255);
        write_file(root.path / "source", bytes);
        uint64_t previous = 0;
        auto progress = [&](uint64_t done, uint64_t total) {
            CHECK(done >= previous); CHECK(done <= total); previous = done; return true;
        };
        const auto started = LinkMetrics::Clock::now();
        auto pushed = client.stream_file_to("network-server", "pushed", false, (root.path / "source").string(), progress);
        INFO(pushed.dump()); REQUIRE(pushed["success"] == true); CHECK(pushed["window"] == 4);
        CHECK(pushed["sha256"] == digest(bytes)); CHECK(read_file(root.path / "pushed") == bytes);
        std::cout << "file_push window=4 encrypted=" << encrypted << " seconds="
                  << std::chrono::duration<double>(LinkMetrics::Clock::now() - started).count() << '\n';
        previous = 0;
        auto pulled = client.fetch_file_streaming("network-server", "source", (root.path / "pulled").string(), false, progress);
        INFO(pulled.dump()); REQUIRE(pulled["success"] == true); CHECK(pulled["window"] == 4);
        CHECK(read_file(root.path / "pulled") == bytes);
        CHECK(client.network_status()["peers"][0]["link"]["throughput_mbps"].get<double>() > 0);
        auto cancel = [](uint64_t done, uint64_t) { return done == 0; };
        auto cancelled = client.stream_file_to("network-server", "cancelled-push", false, (root.path / "source").string(), cancel);
        CHECK(cancelled["success"] == false); CHECK_FALSE(fs::exists(root.path / "cancelled-push"));
        cancelled = client.fetch_file_streaming("network-server", "source", (root.path / "cancelled-pull").string(), false, cancel);
        CHECK(cancelled["success"] == false); CHECK_FALSE(fs::exists(root.path / "cancelled-pull"));
        auto race_push = client.stream_file_to("network-server", "raced-push", false, (root.path / "source").string(),
            [&](uint64_t done, uint64_t total) { if (done == total) write_file(root.path / "raced-push", "other writer"); return true; });
        CHECK(race_push["success"] == false); CHECK(read_file(root.path / "raced-push") == "other writer");
        auto race_pull = client.fetch_file_streaming("network-server", "source", (root.path / "raced-pull").string(), false,
            [&](uint64_t done, uint64_t total) { if (done == total) write_file(root.path / "raced-pull", "other writer"); return true; });
        CHECK(race_pull["success"] == false); CHECK(read_file(root.path / "raced-pull") == "other writer");
        write_file(root.path / "empty", "");
        CHECK(client.stream_file_to("network-server", "empty-push", false, (root.path / "empty").string(), {})["success"] == true);
        CHECK(client.fetch_file_streaming("network-server", "empty", (root.path / "empty-pull").string(), false, {})["success"] == true);
        write_file(root.path / "shrinking", bytes);
        CHECK(client.stream_file_to("network-server", "truncated", false, (root.path / "shrinking").string(),
            [&](uint64_t done, uint64_t) { if (!done) fs::resize_file(root.path / "shrinking", 0); return true; })["success"] == false);
        CHECK_FALSE(fs::exists(root.path / "truncated"));
        for (const auto& entry : fs::directory_iterator(root.path)) CHECK(entry.path().string().find(".r2rtmp") == std::string::npos);
        options.link_monitor_enabled = false; options.file_transfer_window = 1;
        ZenohTransport serial("client", {endpoint}, "127.0.0.1", "network-serial", 50, context, 0, {}, options);
        serial.start();
        const auto serial_started = LinkMetrics::Clock::now();
        auto serial_push = serial.stream_file_to("network-server", "serial", false, (root.path / "source").string(), {});
        INFO(serial_push.dump()); REQUIRE(serial_push["success"] == true); CHECK(serial_push["window"] == 1);
        CHECK(read_file(root.path / "serial") == bytes);
        std::cout << "file_push window=1 encrypted=" << encrypted << " seconds="
                  << std::chrono::duration<double>(LinkMetrics::Clock::now() - serial_started).count() << '\n';
        serial.stop(); client.stop(); server->stop();
    }
}

TEST_CASE("Current client negotiates serial transfers with a legacy daemon", "[network][compatibility]") {
    const char* endpoint = std::getenv("R2R_LEGACY_ENDPOINT");
    const char* uuid = std::getenv("R2R_LEGACY_UUID");
    const char* directory = std::getenv("R2R_LEGACY_DIRECTORY");
    if (!endpoint || !uuid || !directory) { WARN("legacy daemon fixture not configured"); return; }
    r2r::core::ContextConfig config;
    auto context = std::make_shared<r2r::core::R2RContext>(config); REQUIRE(context->init());
    r2r::TransportConfig options; options.link_monitor_enabled = true; options.file_transfer_window = 4;
    Environment isolation("R2R_ZENOH_ISOLATED", nullptr);
    ZenohTransport client("client", {endpoint}, "127.0.0.1", "new-legacy-client", 50, context, 0, {}, options);
    client.start(); Directory local;
    std::string bytes(3 * 1024 * 1024 + 17, 'L'); write_file(local.path / "source", bytes);
    const auto remote = (fs::path(directory) / "legacy-transfer").string();
    auto pushed = client.stream_file_to(uuid, remote, false, (local.path / "source").string(), {});
    INFO(pushed.dump()); REQUIRE(pushed["success"] == true); CHECK(pushed["window"] == 1);
    auto pulled = client.fetch_file_streaming(uuid, remote, (local.path / "result").string(), false, {});
    INFO(pulled.dump()); REQUIRE(pulled["success"] == true); CHECK(pulled["window"] == 1);
    CHECK(read_file(local.path / "result") == bytes);
    std::this_thread::sleep_for(1500ms);
    const auto status = client.network_status(); REQUIRE(status["peers"].size() >= 1);
    bool found = false;
    for (const auto& peer : status["peers"]) if (peer["uuid"] == uuid) {
        found = true;
        CHECK(peer["probe_supported"] == false);
        CHECK(peer["link"]["probe_samples"] == 0);
        CHECK(peer["link"]["rtt_ms"].is_null());
    }
    CHECK(found);
    client.stop();
}

TEST_CASE("Invalid numeric network samples cannot poison estimates", "[network][unit]") {
    LinkMetrics metrics;const auto now=LinkMetrics::Clock::now();
    metrics.transfer(1000000,.5,now);
    metrics.transfer(1000000,std::numeric_limits<double>::quiet_NaN(),now);
    metrics.transfer(1000000,std::numeric_limits<double>::infinity(),now);
    metrics.transfer(1000000,std::numeric_limits<double>::denorm_min(),now);
    CHECK(metrics.snapshot(now,5000).bandwidth_mbps==16);
    metrics.probe(true,std::numeric_limits<double>::quiet_NaN(),"",now);
    auto wire=link_status_json(metrics.snapshot(now,5000),5000);
    CHECK(wire["rtt_ms"].is_null());CHECK(wire["probe_loss_rate"]==1);
}
