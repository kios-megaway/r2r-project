#pragma once

#include <string>
#include <vector>
#include <map>
#include <future>
#include <optional>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include "r2r/types.hpp" // [Fix] contains types.hpp to get DataTunnelConfig definitions
#include "r2r/core/primitive_spec.hpp"

namespace r2r::core {

class IOutputStream {
public:
    virtual ~IOutputStream() = default;
    virtual bool write(const std::vector<uint8_t>& data) = 0;
    virtual bool write(std::shared_ptr<std::vector<uint8_t>> data) {
        if (!data) return false;
        return write(*data);
    }
    virtual void close() = 0;
};

class IInputStream {
public:
    virtual ~IInputStream() = default;
    virtual std::vector<uint8_t> read(int timeout_ms = 1000) = 0;
    virtual std::shared_ptr<std::vector<uint8_t>> read_ptr(int timeout_ms = 1000) {
        auto data = read(timeout_ms);
        if (data.empty()) return nullptr;
        return std::make_shared<std::vector<uint8_t>>(std::move(data));
    }
    virtual void close() = 0;
};

struct ExecutionResult {
    bool success;
    std::string message;
    int error_code = 0;
    nlohmann::json data;
    std::vector<r2r::Blob> blobs;
    // Scheduler evidence: the invocation was never submitted to an executor.
    bool not_started = false;
    nlohmann::json checkpoint; // Managed progress, separate from business result channels.

    static ExecutionResult error(const std::string& msg, int code = -1) {
        return {false, msg, code, {}, {}};
    }
    static ExecutionResult ok(const std::string& msg = "OK", const nlohmann::json& j = {}) {
        return {true, msg, 0, j, {}};
    }
};

struct PrimitiveContext {
    std::string impl_name;
    std::string profile_name;
    std::map<std::string, std::string> injected_reqs;
    nlohmann::json params;

    // [Fix] uses r2r::DataTunnelConfig
    std::map<std::string, r2r::DataTunnelConfig> io_tunnels;
    std::vector<r2r::Blob> input_blobs;

    std::function<bool()> check_cancel;

    bool is_cancelled() const { return check_cancel ? check_cancel() : false; }

    std::shared_ptr<IOutputStream> open_output(const std::string& port_name) const;
    std::shared_ptr<IInputStream> open_input(const std::string& port_name) const;

    using TunnelFactory = std::function<std::shared_ptr<IOutputStream>(const r2r::DataTunnelConfig&)>;
    using InputFactory = std::function<std::shared_ptr<IInputStream>(const r2r::DataTunnelConfig&)>;

    static void set_tunnel_factory(TunnelFactory out_fac, InputFactory in_fac);

    template <typename T>
    T get_param(const std::string& key, const T& default_val) const {
        if (params.contains(key)) {
            try { return params[key].get<T>(); } catch (...) {}
        }
        return default_val;
    }

    std::string get_req(const std::string& key, const std::string& default_val = "") const {
        auto it = injected_reqs.find(key);
        return (it != injected_reqs.end()) ? it->second : default_val;
    }
};

class IPrimitive {
public:
    virtual ~IPrimitive() = default;
    virtual std::string name() const = 0;
    virtual double estimate_cost() const = 0;

    /**
     * Return capability metadata for this native primitive.
     *
     * The default stub has spec_declared=false, retaining compatibility with legacy
     * implementations through existence-only checks. Overrides set spec_declared=true
     * to enable validation of their declared arguments and ports.
     */
    virtual PrimitiveSpec spec() const {
        return PrimitiveSpec::stub(name(), "cpp");
    }

    std::future<ExecutionResult> generic_execute(
        const std::string& params_json,
        const std::vector<r2r::Blob>& blobs = {},
        std::function<bool()> cancel_checker = nullptr
    ) {
        return std::async(std::launch::async, [this, params_json, blobs, cancel_checker]() {
            try {
                auto j = nlohmann::json::parse(params_json);
                PrimitiveContext ctx;
                ctx.params = j;
                ctx.input_blobs = blobs;
                ctx.check_cancel = cancel_checker;
                ctx.impl_name = j.value("__impl", "default");
                ctx.profile_name = j.value("__profile", "default");

                for (auto& [key, val] : j.items()) {
                    if (key.find("__req_") == 0 && key.length() > 6) {
                        if (val.is_string()) ctx.injected_reqs[key.substr(6)] = val.get<std::string>();
                        else ctx.injected_reqs[key.substr(6)] = val.dump();
                    }
                }

                if (j.contains("__tunnels")) {
                    for (auto& [port, config_json] : j["__tunnels"].items()) {
                        // [Fix], right now nlohmann::json should be able to find r2r::from_json.
                        ctx.io_tunnels[port] = config_json.get<r2r::DataTunnelConfig>();
                    }
                }
                return execute_internal(ctx);
            } catch (const std::exception& e) {
                spdlog::error("[Primitive] Base parsing error: {}", e.what());
                return ExecutionResult{false, std::string("JSON Parse Error: ") + e.what()};
            }
        });
    }

protected:
    virtual ExecutionResult execute_internal(const PrimitiveContext& ctx) = 0;
};

} // namespace r2r::core
