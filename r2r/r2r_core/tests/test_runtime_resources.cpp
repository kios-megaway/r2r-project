#include "catch.hpp"
#include "r2r/core/runtime_resources.hpp"
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>

namespace {
struct ProcFixture {
    std::filesystem::path root = std::filesystem::temp_directory_path() / ("r2r-proc-" + std::to_string(::getpid()));
    ProcFixture() { std::filesystem::remove_all(root); std::filesystem::create_directories(root / "4242"); }
    ~ProcFixture() { std::filesystem::remove_all(root); }
    void write_stat(unsigned long long ticks, unsigned long long start = 10) {
        std::ofstream out(root / "4242" / "stat");
        out << "4242 (test process with spaces) S 1 1 1 0 0 0 0 0 0 0 " << ticks << " 0 0 0 0 0 1 0 " << start << " 8192 2\n";
    }
    nlohmann::json inventory() const {
        return {{"node_uid", "test"}, {"workers", nlohmann::json::array({{{"pid", 4242}, {"worker_id", 0}, {"busy", true}, {"session_id", "s"}, {"step_id", "a"}}})},
            {"steps", nlohmann::json::array({{{"session_id", "s"}, {"step_id", "a"}}})}};
    }
};
}
TEST_CASE_METHOD(ProcFixture, "resource samples are pull-driven, cached and protected against PID reuse", "[runtime_resources]") {
    std::ofstream(root / "stat") << "cpu 100 0 100 800 0 0 0 0\n";
    std::ofstream(root / "meminfo") << "MemTotal: 1000 kB\nMemAvailable: 500 kB\n";
    write_stat(100);
    r2r::core::RuntimeResources sampler(root.string());
    int inventory_reads = 0;
    auto get = [&] { return sampler.snapshot([&] { ++inventory_reads; return inventory(); }); };
    auto first = get();
    REQUIRE(inventory_reads == 1);
    REQUIRE(first["sequence"] == 1);
    REQUIRE(first["workers"][0]["resources"]["cpu_percent"].is_null());
    REQUIRE(first["steps"][0]["resource_scope"] == "worker_process");
    auto cached = get();
    REQUIRE(cached["cached"] == true);
    REQUIRE(cached["sequence"] == 1);
    REQUIRE(inventory_reads == 1);
    write_stat(150);
    std::this_thread::sleep_for(std::chrono::milliseconds(1010));
    auto second = get();
    REQUIRE(second["sequence"] == 2);
    REQUIRE(second["workers"][0]["resources"]["cpu_percent"].get<double>() == Approx(50.0).margin(2.0));
    write_stat(180, 11);
    std::this_thread::sleep_for(std::chrono::milliseconds(1010));
    auto reused = get();
    REQUIRE(reused["workers"][0]["resources"]["cpu_percent"].is_null());
}
