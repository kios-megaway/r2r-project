#pragma once
#include "cli_i18n.hpp"
#include <nlohmann/json.hpp>
#include <iostream>

namespace r2r::cli {
inline void print_plan_review(const nlohmann::json& review) {
    std::cout << tr("审核任务: ") << review.value("plan_digest", "") << '\n'
              << tr("能力契约: ") << review.value("contracts_digest", "") << '\n';
    for (const auto& step : review.at("steps")) {
        std::cout << "  " << step.value("path", "") << "  " << step.value("step_id", "")
                  << " [" << step.value("kind", "") << "] "
                  << step.value("primitive_reference", step.value("service", "")) << '\n';
        for (const auto* field : {"params", "request", "context", "depends_on", "waits", "role", "requirements", "target", "instance_owner", "model_binding"})
            if (step.contains(field)) std::cout << "    " << field << ": " << step[field].dump() << '\n';
        if (step.contains("data_dependencies") && !step["data_dependencies"].empty())
            std::cout << "    data_dependencies: " << step["data_dependencies"].dump() << '\n';
        if (step.value("result_schema", nlohmann::json()).is_object())
            std::cout << "    result_schema: " << step["result_schema"].dump() << '\n';
    }
    for (const auto& step : review.value("execution_steps", nlohmann::json::array())) {
        if (!step.contains("model_binding")) continue;
        const auto& binding = step["model_binding"];
        if (binding["primitive_compatible"].empty() && binding["task_robot"].empty()) continue;
        std::cout << "  execution_steps " << step.value("path", "") << " " << step.value("primitive_reference", "")
                  << "\n    model_binding: " << binding.dump() << '\n';
    }
}
}
