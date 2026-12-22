#include "catch.hpp"
#include "r2r/collab/stream_capture.hpp"
#include "r2r/core/capture_wire.hpp"
#include "r2r/transport/stream_sha256.hpp"
#include "r2r/transport/zenoh_transport.hpp"
#include <arpa/inet.h>
#include <future>
#include <sys/socket.h>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>
using Json = nlohmann::json;
namespace {
struct CaptureFixture {
    std::filesystem::path root = std::filesystem::temp_directory_path() / ("r2r-capture-unit-" + std::to_string(getpid()));
    r2r::collab::StreamCapture capture;
    std::map<std::string, std::function<void(std::string_view)>> callbacks;
    Json channels = Json::array({{{"step_id", "a"}, {"port", "out"}, {"topic", "a"}, {"mirror", false}},
                                 {{"step_id", "b"}, {"port", "out"}, {"topic", "b"}, {"mirror", true}}});
    CaptureFixture() { std::filesystem::remove_all(root); std::filesystem::create_directories(root); }
    ~CaptureFixture() { capture.shutdown(); std::filesystem::remove_all(root); }
    Json start(Json opts = Json::object()) {
        opts["session_id"] = "session"; if (!opts.contains("max_hz")) opts["max_hz"] = 1000;
        return capture.start(root.string(), opts, channels,
            [&](const std::string& topic, auto cb) { callbacks[topic] = cb; return std::make_shared<int>(1); }, [](const auto&, const auto&) {});
    }
    Json command(const std::string& id, const std::string& action) { return capture.command(root.string(), {{"action", action}, {"capture_id", id}}); }
};
}
TEST_CASE_METHOD(CaptureFixture, "capture aligns channels on one clock and preserves source size", "[capture]") {
    auto result = start(); auto id = result.at("capture_id").get<std::string>();
    callbacks.at("a")("first"); std::this_thread::sleep_for(std::chrono::milliseconds(2));
    std::string mirror("R2RC\1\0\0\0", 8);
    r2r::core::capture_append_u64(mirror, 10000000); r2r::core::capture_append_u64(mirror, 1); r2r::core::capture_append_u64(mirror, 123456);
    mirror += "second"; callbacks.at("b")(mirror);
    auto done = command(id, "stop"); REQUIRE(done["state"] == "STOPPED"); REQUIRE(done["frames"] == 2);
    auto rows = command(id, "read").at("records"); REQUIRE(rows.size() == 2);
    REQUIRE(rows[0]["received_offset_ns"].get<int64_t>() >= 0);
    REQUIRE(rows[1]["received_offset_ns"].get<int64_t>() > rows[0]["received_offset_ns"].get<int64_t>());
    REQUIRE(rows[1]["original_size_bytes"] == 10000000); REQUIRE(rows[1]["truncated"] == true);
    REQUIRE(rows[1]["producer_unix_ns"] == 123456);
    auto archive = command(id, "export"); REQUIRE(archive["sha256"].get<std::string>().size() == 64);
    REQUIRE(archive == command(id, "export"));
    r2r::collab::StreamCapture recovered; REQUIRE(recovered.command(root.string(), {{"action", "status"}, {"capture_id", id}})["state"] == "STOPPED");
    REQUIRE_THROWS(command("../bad", "status"));
    REQUIRE(command(id, "delete")["deleted"] == true);
}
TEST_CASE_METHOD(CaptureFixture, "capture duration, frame budget and live export are bounded", "[capture]") {
    auto result = start({{"duration_ms", 40}}); auto id = result.at("capture_id").get<std::string>();
    REQUIRE_THROWS(command(id, "export"));
    std::this_thread::sleep_for(std::chrono::milliseconds(120)); REQUIRE(command(id, "status")["state"] == "STOPPED");
    REQUIRE(command(id, "status")["stop_reason"] == "duration_limit");
    result = start({{"max_frames", 1}}); id = result.at("capture_id").get<std::string>();
    callbacks.at("a")("first"); callbacks.at("b")("second");
    auto done = command(id, "stop"); REQUIRE(done["frames"] == 1); REQUIRE(done["storage_limit_dropped"].get<size_t>() >= 1);
}
TEST_CASE_METHOD(CaptureFixture, "capture validates memory and time budgets before subscribing", "[capture]") {
    REQUIRE_THROWS(start({{"max_hz", 0}})); REQUIRE(callbacks.empty());
    REQUIRE_THROWS(start({{"duration_ms", -1}})); REQUIRE_THROWS(start({{"max_sample_bytes", 1048577}}));
}
TEST_CASE_METHOD(CaptureFixture, "capture persists blob references and reports missing blobs", "[capture]") {
    using namespace r2r::core;
    std::string payload = "blob-payload";
    r2r::transport::StreamSha256 hash; hash.update(payload.data(), payload.size()); auto sha = hash.finalize();
    auto result = capture.start(root.string(), {{"session_id", "s"}, {"max_hz", 1000}}, channels,
        [&](const std::string& topic, auto cb) { callbacks[topic] = cb; return std::make_shared<int>(1); }, [](const auto&, const auto&) {},
        [&](const std::string&, int, std::string& out) { out = payload; return true; });
    auto id = result.at("capture_id").get<std::string>();
    std::string frame("R2RM", 4); frame += char(2); frame += char(3); frame += char(2); frame += char(0);
    frame.append(32, '\0'); frame.append(2, '\0'); while (frame.size() % 8) frame += '\0';
    auto u16 = [&](size_t v) { frame += char(v); frame += char(v >> 8); };
    auto text = [&](const std::string& v) { u16(v.size()); frame += v; };
    u16(1); text("data"); capture_append_u64(frame, payload.size());
    for (size_t i = 0; i < sha.size(); i += 2) frame += char(std::stoi(sha.substr(i, 2), nullptr, 16));
    text("r2r/wblob/test/1/one"); while (frame.size() % 8) frame += '\0'; frame += "body";
    callbacks.at("a")(frame); std::this_thread::sleep_for(std::chrono::milliseconds(100));
    command(id, "stop"); auto rows = command(id, "read").at("records");
    REQUIRE(rows.size() == 1); REQUIRE(rows[0]["blobs"][0]["available"] == true);
    REQUIRE(std::filesystem::exists(root / "captures" / id / "blobs" / (sha + ".bin")));
}
TEST_CASE_METHOD(CaptureFixture, "capture callback remains bounded with stalled disk writer work", "[capture]") {
    auto result = start({{"max_hz", 1000}, {"max_sample_bytes", 1048576}, {"queue_bytes", 1048576}, {"max_storage_bytes", 4096}});
    auto id = result.at("capture_id").get<std::string>(); std::string large(1048576, 'x');
    auto before = std::chrono::steady_clock::now(); callbacks.at("a")(large); callbacks.at("b")(large);
    REQUIRE(std::chrono::steady_clock::now() - before < std::chrono::seconds(1));
    auto done = command(id, "stop"); REQUIRE(done["storage_bytes"].get<size_t>() <= 4096);
}
TEST_CASE_METHOD(CaptureFixture, "capture restart discards incomplete index and unreferenced tail", "[capture]") {
    auto result = start(); auto id = result.at("capture_id").get<std::string>(); callbacks.at("a")("valid"); command(id, "stop");
    auto dir = root / "captures" / id;
    Json manifest; { std::ifstream file(dir / "manifest.json"); file >> manifest; }
    manifest["state"] = "RUNNING"; manifest["frames"] = 0;
    { std::ofstream file(dir / "manifest.json"); file << manifest.dump(); }
    { std::ofstream file(dir / "index.jsonl", std::ios::app); file << "{\"incomplete\":"; }
    { std::ofstream file(dir / "data.bin", std::ios::app); file << "unreferenced"; }
    r2r::collab::StreamCapture recovered;
    auto value = recovered.command(root.string(), {{"action", "status"}, {"capture_id", id}});
    REQUIRE(value["state"] == "INTERRUPTED"); REQUIRE(value["frames"] == 1);
    REQUIRE(std::filesystem::file_size(dir / "data.bin") == 5);
    REQUIRE(recovered.command(root.string(), {{"action", "read"}, {"capture_id", id}})["records"].size() == 1);
}

TEST_CASE("capture transport reads network streams and bounds external blob replies", "[capture][zenoh]") {
    namespace z = zenoh;
    int socket = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(socket >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    socklen_t address_size = sizeof(address);
    REQUIRE(::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &address_size) == 0);
    const auto endpoint = "tcp/127.0.0.1:" + std::to_string(ntohs(address.sin_port));
    ::close(socket);
    z::Config config;
    REQUIRE(config.insert_json("mode", "\"peer\""));
    REQUIRE(config.insert_json("scouting/multicast/enabled", "false"));
    REQUIRE(config.insert_json("scouting/gossip/enabled", "false"));
    REQUIRE(config.insert_json("scouting/delay", "0"));
    REQUIRE(config.insert_json("listen/endpoints", Json::array({endpoint}).dump().c_str()));
    auto producer = z::expect(z::open(std::move(config)));
    const auto key = "r2r/wblob/capture-test/" + std::to_string(getpid());
    const std::string blob("payload\0bytes", 13);
    auto queryable = z::expect(producer.declare_queryable(key + "/*", [&](const z::Query& query) {
        const auto oversized = query.get_keyexpr().as_string_view() == key + "/oversized";
        auto reply = oversized ? std::string(8 * 1024 * 1024 + 2048, 'x') : "K" + blob;
        query.reply(query.get_keyexpr(), z::BytesView(reply.data(), reply.size()));
    }));
    r2r::transport::ZenohTransport collector("client", {endpoint}, "127.0.0.1", "capture-test", 50, nullptr, 0);
    std::string data;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    bool fetched = false;
    do {
        fetched = collector.capture_blob(key + "/valid", 200, data);
    } while (!fetched && std::chrono::steady_clock::now() < deadline);
    REQUIRE(fetched);
    REQUIRE(data == blob);
    REQUIRE_FALSE(collector.capture_blob(key + "/oversized", 200, data));
    REQUIRE(data.empty());
    REQUIRE_FALSE(collector.capture_blob("r2r/wblob/**", 200, data));
    const auto topic = "r2r/capture/network-test/" + std::to_string(getpid());
    std::promise<std::string> received;
    std::atomic<bool> delivered{false};
    auto result = received.get_future();
    auto subscription = collector.tap_stream(topic, [&](std::string_view value) {
        if (!delivered.exchange(true)) received.set_value(std::string(value));
    });
    auto publisher = z::expect(producer.declare_publisher(topic));
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    do {
        publisher.put(z::BytesView(blob.data(), blob.size()));
    } while (result.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready &&
             std::chrono::steady_clock::now() < deadline);
    REQUIRE(result.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready);
    REQUIRE(result.get() == blob);
    subscription.reset();
}
