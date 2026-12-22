#include <r2r/primitive.hpp>
#include "mock_engine.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;
using Model = std::unique_ptr<MockModel, decltype(&mock_model_close)>;

// Delay in small slices so cancellation is observed during simulated inference.
bool wait_or_cancel(r2r::Context& ctx, int delay_ms) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(delay_ms);
    while (Clock::now() < deadline) {
        if (ctx.cancelled()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return ctx.cancelled();
}

class NativeMockInference final : public r2r::Primitive {
public:
    void init(const r2r::Json& config) override {
        model_id_ = config.value("model_id", "mock-detector-v1");
        const int seed = config.value("seed", 7);
        const int load_ms = config.value("load_delay_ms", 50);
        if (model_id_.empty() || seed < 0 || load_ms < 0 || load_ms > 2000)
            throw std::invalid_argument("invalid model_id, seed or load_delay_ms");
        std::this_thread::sleep_for(std::chrono::milliseconds(load_ms));
        model_.reset(mock_model_open(model_id_.c_str(), static_cast<unsigned>(seed)));
        if (!model_) throw std::runtime_error("mock model could not be opened");
        // A resource identity for demonstrating reuse within a Worker.
        load_id_ = std::to_string(::getpid()) + "-" + std::to_string(Clock::now().time_since_epoch().count());
        requests_ = frames_ = failures_ = cancellations_ = 0;
    }

    r2r::Json execute(r2r::Context& ctx) override {
        const auto action = ctx.param<std::string>("action", "infer");
        if (action == "stats") return stats();
        if (action != "infer") throw std::invalid_argument("action must be infer or stats");

        // Validate the complete request before updating counters or processing frames.
        const auto request_id = ctx.param<std::string>("request_id", "sample-request");
        const auto source = ctx.param<std::string>("source", "synthetic");
        const int batch = ctx.param<int>("batch_size", 3);
        const int delay_ms = ctx.param<int>("frame_delay_ms", 20);
        const int fail_at = ctx.param<int>("inject_failure_at", -1);
        const bool return_blob = ctx.param<bool>("return_blob", false);
        const double threshold = ctx.param<double>("score_threshold", 0.5);
        if (request_id.empty() || batch < 1 || batch > 128 || delay_ms < 0 || delay_ms > 1000 ||
            !std::isfinite(threshold) || threshold < 0 || threshold > 1 || fail_at < -1 || fail_at >= batch)
            throw std::invalid_argument("invalid request_id, batch_size, delay, threshold or failure index");
        if (source != "synthetic" && source != "blob")
            throw std::invalid_argument("source must be synthetic or blob");
        r2r::Bytes input;
        if (source == "blob") {
            input = ctx.input_blob(std::string("frame"));
            if (input.empty() || input.size() > 1024 * 1024)
                throw std::invalid_argument("input frame Blob must contain 1 byte to 1 MiB");
        }

        ++requests_;
        const auto started = Clock::now();
        auto results = r2r::Json::array();
        bool cancelled = false;
        try {
            for (int index = 0; index < batch; ++index) {
                if (wait_or_cancel(ctx, delay_ms)) { cancelled = true; break; }
                if (index == fail_at) throw std::runtime_error("injected mock failure at frame " + std::to_string(index));
                auto bytes = source == "blob" ? input : synthetic_frame(index);
                std::array<MockDetection, 4> detections;
                const int count = mock_model_infer(model_.get(), bytes.data(), bytes.size(), threshold,
                                                    detections.data(), detections.size());
                if (count < 0) throw std::runtime_error("external mock_engine rejected the frame");
                auto objects = r2r::Json::array();
                for (int i = 0; i < count; ++i) {
                    const auto& item = detections[i];
                    objects.push_back({{"class_id", item.class_id}, {"score", item.score},
                        {"bbox", {item.x, item.y, item.width, item.height}}});
                }
                results.push_back({{"frame_index", index}, {"input_bytes", bytes.size()}, {"detections", objects}});
                ++frames_;
            }
        } catch (...) {
            ++failures_;
            throw; // SDK converts the exception into a failed execution result.
        }
        if (cancelled) ++cancellations_;
        auto report = r2r::Json{{"mock", true}, {"request_id", request_id},
            {"status", cancelled ? "cancelled" : "completed"}, {"requested_frames", batch},
            {"completed_frames", results.size()}, {"results", results}, {"runtime", stats()},
            {"elapsed_ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()}};
        if (return_blob) {
            const auto text = report.dump();
            ctx.output_blob("report", r2r::Bytes(text.begin(), text.end()), "application/json");
        }
        return report;
    }

    void cleanup() override { model_.reset(); }

private:
    r2r::Json stats() const {
        return {{"pid", ::getpid()}, {"load_id", load_id_}, {"model_id", model_id_},
            {"engine", mock_engine_version()}, {"requests", requests_}, {"frames", frames_},
            {"failures", failures_}, {"cancellations", cancellations_}};
    }
    static r2r::Bytes synthetic_frame(int index) {
        r2r::Bytes bytes(256);
        for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<uint8_t>((i + index * 17) % 256);
        return bytes;
    }
    Model model_{nullptr, mock_model_close};
    std::string model_id_, load_id_;
    uint64_t requests_ = 0, frames_ = 0, failures_ = 0, cancellations_ = 0;
};
}

R2R_EXPORT_PRIMITIVE(NativeMockInference)
