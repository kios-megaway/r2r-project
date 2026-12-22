#include <zenoh.h>
#include <dlfcn.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <thread>
#include <unistd.h>
#include <nlohmann/json.hpp>

namespace {
auto parse_payload(const uint8_t* payload, size_t len) {
    if (len >= 9 && std::memcmp(payload, "R2RA1", 5) == 0) {
        size_t header = 0;
        for (size_t i = 5; i < 9; ++i) header = (header << 8) | payload[i];
        if (header > len - 9) return nlohmann::json();
        payload += 9 + header;
        len -= 9 + header;
    }
    return len ? nlohmann::json::parse(payload, payload + len, nullptr, false) : nlohmann::json();
}
}

// Test-only interposer. Drop the first commit reply after the daemon has
// applied it; the duplicate request must travel over the real transport.
extern "C" int8_t z_query_reply(const z_query_t* query, z_keyexpr_t key, const uint8_t* payload,
                                size_t len, const z_query_reply_options_t* options) {
    static const auto real_reply = reinterpret_cast<decltype(&z_query_reply)>(dlsym(RTLD_NEXT, "z_query_reply"));
    static std::atomic<bool> dropped{false};
    const auto reply = parse_payload(payload, len);
    const auto message = reply.is_object() ? reply.value("message", std::string()) : std::string();
    if (const auto* fault=std::getenv("R2R_TEST_ADMISSION_FAULT"); fault && std::strcmp(fault,"revoke_ack")==0 && message=="Admission revoked before execution") {
        std::fputs("[fault fixture] dropped revoke reply\n",stderr);
        return 0;
    }
    if (!std::getenv("R2R_TEST_LAUNCH_RELEASE") && (message == "Result committed" || message == "Dynamic terminal accepted") && !dropped.exchange(true)) {
        std::fputs("[fault fixture] dropped final commit reply\n", stderr);
        return 0;
    }
    if (std::getenv("R2R_TEST_LAUNCH_RELEASE") && (message == "Graph is not started by this coordinator" ||
        message == "Invalid activation coordinator" || message == "Activation admission closed"))
        std::fputs("[fault fixture] delayed launch rejected\n", stderr);
    return real_reply(query, key, payload, len, options);
}

// Pause the first launch before scheduler admission. A second transport
// worker can handle stop while the launch is suspended.
extern "C" z_value_t z_query_value(const z_query_t* query) {
    static const auto real_value = reinterpret_cast<decltype(&z_query_value)>(dlsym(RTLD_NEXT, "z_query_value"));
    static std::atomic<bool> paused{false};
    const auto value = real_value(query);
    const auto* release = std::getenv("R2R_TEST_LAUNCH_RELEASE");
    if (!release || paused.load()) return value;
    auto request = parse_payload(value.payload.start, value.payload.len);
    if (request.is_object() && request.contains("params") && request["params"].is_string())
        request = nlohmann::json::parse(request["params"].get<std::string>(), nullptr, false);
    if (request.is_object() && request.value("op", std::string()) == "launch" && !paused.exchange(true)) {
        std::fputs("[fault fixture] launch paused\n", stderr);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        while (::access(release, F_OK) != 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return value;
}
