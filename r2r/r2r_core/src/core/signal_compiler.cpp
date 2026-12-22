/**
 * @file signal_compiler.cpp
 * @brief Signal Compiler
 */

#include <r2r/core/signal_compiler.hpp>
#include <r2r/core/signal_router.hpp>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <sstream>

namespace r2r {
namespace core {

void SignalCompiler::compile_signals(const nlohmann::json& plan,
                                    const std::string& session_id,
                                    SignalRouter& router) {
    if (!plan.contains("steps") || !plan["steps"].is_array()) {
        spdlog::warn("[SignalCompiler] Plan missing 'steps' array");
        return;
    }

    spdlog::info("[SignalCompiler] Compiling signals for session {}", session_id);

    global_signals_.clear();

    // Pass 1: collects all emits statements to build a global signal namespace
    for (const auto& step : plan["steps"]) {
        if (!step.contains("step_id") && !step.contains("id")) continue;
        std::string step_id = step.value("step_id", step.value("id", std::string()));

        if (step.contains("emits")) {
            parse_emits(step, step_id, session_id, router);
        }
    }

    // Pass 2: parsing all waits fields, registered signal connections
    for (auto& step : plan["steps"]) {
        if (!step.contains("step_id") && !step.contains("id")) continue;
        std::string step_id = step.value("step_id", step.value("id", std::string()));

        // Reverse Compatibility Conversion
        nlohmann::json mutable_step = step;
        convert_legacy_syntax(mutable_step);

        if (mutable_step.contains("waits")) {
            parse_signals(mutable_step, step_id, session_id, router);
        }
    }

    spdlog::info("[SignalCompiler] Signal compilation complete");
}

void SignalCompiler::parse_emits(const nlohmann::json& step,
                                const std::string& step_id,
                                const std::string& session_id,
                                SignalRouter& router) {
    if (!step["emits"].is_object()) {
        spdlog::warn("[SignalCompiler] Step '{}' emits is not an object", step_id);
        return;
    }

    for (const auto& [local_signal, global_name_json] : step["emits"].items()) {
        if (!global_name_json.is_string()) continue;

        std::string global_name = global_name_json.get<std::string>();

        // Register global signals
        global_signals_[global_name] = std::make_tuple(session_id, step_id, local_signal);

        spdlog::debug("[SignalCompiler] Registered global signal: '{}' -> {}:{}.{}",
                     global_name, session_id, step_id, local_signal);
    }
}

void SignalCompiler::parse_signals(const nlohmann::json& step,
                                  const std::string& step_id,
                                  const std::string& session_id,
                                  SignalRouter& router) {
    if (!step["waits"].is_object()) {
        spdlog::warn("[SignalCompiler] Step '{}' waits is not an object", step_id);
        return;
    }

    for (const auto& [port, expr] : step["waits"].items()) {
        // Parsing signal expression
        std::vector<std::string> signal_refs = parse_signal_expression(expr);

        // Reference to registered connection for each signal
        for (const auto& ref : signal_refs) {
            auto [from_step, signal_name, is_global] = resolve_signal_reference(ref);

            std::string from_session = session_id;
            std::string from_signal = signal_name;

            if (global_signals_.count(ref)) { is_global = true; signal_name = ref; }
            // If it's a global signal, find out where it really comes from.
            if (is_global) {
                auto it = global_signals_.find(signal_name);
                if (it != global_signals_.end()) {
                    std::tie(from_session, from_step, from_signal) = it->second;
                } else {
                    spdlog::warn("[SignalCompiler] Global signal '{}' not found", signal_name);
                    continue;
                }
            }

            // Registered signal connection
            SignalRouter::SignalWire wire;
            wire.from_session = from_session;
            wire.from_step = from_step;
            wire.from_signal = from_signal;
            wire.to_session = session_id;
            wire.to_step = step_id;
            wire.to_signal = port;

            router.register_wire(wire);

            spdlog::debug("[SignalCompiler] Registered wire: {}:{}.{} -> {}:{}.{}",
                         from_session, from_step, from_signal,
                         session_id, step_id, port);
        }
    }
}

std::vector<std::string> SignalCompiler::parse_comma_separated(const std::string& expr) {
    std::vector<std::string> result;
    std::stringstream ss(expr);
    std::string item;

    while (std::getline(ss, item, ',')) {
        item = trim(item);
        if (!item.empty()) {
            result.push_back(item);
        }
    }

    return result;
}

std::vector<std::string> SignalCompiler::parse_signal_expression(const nlohmann::json& expr) {
    std::vector<std::string> result;

    if (expr.is_string()) {
        // String: Comma-separated
        std::string str = expr.get<std::string>();
        result = parse_comma_separated(str);
    }
    else if (expr.is_array()) {
        // Numerical: Direct conversion
        for (const auto& item : expr) {
            auto children = parse_signal_expression(item);
            result.insert(result.end(), children.begin(), children.end());
        }
    }
    else if (expr.is_object()) {
        for (const auto& [op, value] : expr.items()) {
            if (op == "and" || op == "or" || op == "not" || op == "signal" || op == "step") {
                auto children = parse_signal_expression(value);
                result.insert(result.end(), children.begin(), children.end());
            }
        }
    }

    return result;
}

std::tuple<std::string, std::string, bool> SignalCompiler::resolve_signal_reference(
    const std::string& ref) {

    // Find Point Separator
    size_t dot_pos = ref.find('.');

    if (dot_pos == std::string::npos) {
        // No dot marks: Could be step names or global signals
        // Assume step name, use __access_sign
        return std::make_tuple(ref, "__success__", false);
    }

    // Some number: step.signal format
    std::string step_id = ref.substr(0, dot_pos);
    std::string signal_name = ref.substr(dot_pos + 1);
    return std::make_tuple(step_id, signal_name, false);
}

void SignalCompiler::convert_legacy_syntax(nlohmann::json& step) {
    bool modified = false;

    // Converts depends_on-→waits.start
    if (step.contains("depends_on") && !step.contains("waits")) {
        if (!step.contains("waits")) {
            step["waits"] = nlohmann::json::object();
        }
        step["waits"]["start"] = step["depends_on"];
        modified = true;
    }

    // Switches--waits.
    if (step.contains("listens") && step["listens"].is_object()) {
        if (!step.contains("waits")) {
            step["waits"] = nlohmann::json::object();
        }
        for (const auto& [port, signal] : step["listens"].items()) {
            step["waits"][port] = signal;
            modified = true;
        }
    }

    if (modified && step.contains("id")) {
        spdlog::debug("[SignalCompiler] Converted legacy syntax for step '{}'",
                     step["id"].get<std::string>());
    }
}

std::string SignalCompiler::trim(const std::string& str) {
    size_t start = str.find_first_not_of(" \t\n\r");
    if (start == std::string::npos) return "";

    size_t end = str.find_last_not_of(" \t\n\r");
    return str.substr(start, end - start + 1);
}

} // namespace core
} // namespace r2r
