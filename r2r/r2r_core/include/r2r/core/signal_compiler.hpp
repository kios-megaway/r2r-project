/**
 * @file signal_compiler.hpp
 * @brief signal compiler - parsing the signal syntax of the plan and registering it in SignalRouter
 */

#pragma once

#include <string>
#include <vector>
#include <tuple>
#include <nlohmann/json.hpp>

namespace r2r {
namespace core {

class SignalRouter;

/**
 * @class SignalCompiler
 * @brief compiles a planned signal statement to generate a signal connection
 *
 * Supported Syntax:
 * Comma segregation: {start: "step_a, step_b"}
 * 2. Numerical form: arrays: {start:["step_a", "step_b"}
 * 3. Logical expression: {start: {and:]["step_a", "step_b"}
 * 4. Signal references:
 *    - "step" - step __success__ signal
 *    The specified signal for the - "step.signal" - step
 *    - "global_name" - Global Naming Signal (defined through emits)
 */
class SignalCompiler {
public:
    /**
     * @brief compiles all planned signal statements
     *
     * @param plan complete plan JSON
     * @param session_id Session ID
     * Example of @param router SignalRouter
     */
    void compile_signals(const nlohmann::json& plan,
                        const std::string& session_id,
                        SignalRouter& router);

private:
    /**
     * @brief parsing emits fields for individual steps
     *
     * Syntax: "local_signal": "global_name"
     * Map local signal names to global naming space
     *
     * @param step Step JSON
     * @param step_id StepID
     * @param session_id Session ID
     * Example of @param router SignalRouter
     */
    void parse_emits(const nlohmann::json& step,
                    const std::string& step_id,
                    const std::string& session_id,
                    SignalRouter& router);

    /**
     * @brief parsing signals fields for individual steps
     *
     * syntax of signals: →port: <signal_expr>
     * Signal_expr may be:
     * - string: Comma-separated list of signals
     * - array: list of signals
     * - Object: Logical Expression { and/or/not: [...] }
     *
     * @param step Step JSON
     * @param step_id StepID
     * @param session_id Session ID
     * Example of @param router SignalRouter
     */
    void parse_signals(const nlohmann::json& step,
                      const std::string& step_id,
                      const std::string& session_id,
                      SignalRouter& router);

    /**
     * @brief parsing comma-separated signal list
     *
     * Example: "step_a, step_b.ready, global_signal"
     *
     * Comma-separated string for @param expr
     * @return Signal Reference List
     */
    std::vector<std::string> parse_comma_separated(const std::string& expr);

    /**
     * @brief parsing signal expression
     *
     * Supported format:
     * - "step_a" -> ["step_a"]
     * - "step_a, step_b" -> ["step_a", "step_b"]
     * - ["step_a", "step_b"] -> ["step_a", "step_b"]
     * - and: ["step_a", "step_b"] - ["step_a", "step_b"] (and logic)
     * - ["step_a", "step_b"] - ["step_a", "step_b"] (or logic)
     *
     * @param expr signal expression (JSON)
     * @return Signal Reference List
     */
    std::vector<std::string> parse_signal_expression(const nlohmann::json& expr);

    /**
     * @brief parsing signal references, return full signal coordinates
     *
     * Syntax:
     * - "step" -> (step, "__success__", false)
     * - "step.signal" -> (step, "signal", false)
     * - "global_name" -> ("", "global_name", true)
     *
     * @param ref signal reference string
     * @return (step_id, signal_name, is_global)
     */
    std::tuple<std::string, std::string, bool> resolve_signal_reference(
        const std::string& ref);

    /**
     * @brief Forward Compatibility Conversion: Converting old syntax to new syntax
     *
     * depends_on -> signals.start
     * listens -> signals.<port>
     *
     * @param step Step JSON (to be modified)
     */
    void convert_legacy_syntax(nlohmann::json& step);

    /**
     * @brief removes blanks at both ends of the string
     */
    std::string trim(const std::string& str);

    // Global signal namespace: global_name- > (session, step, signature)
    std::map<std::string, std::tuple<std::string, std::string, std::string>> global_signals_;
};

} // namespace core
} // namespace r2r
