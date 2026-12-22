#pragma once
#include "cli_client.hpp"
#include <functional>
#include <string>
#include <vector>

namespace r2r::cli {
enum class CompletionKind { Words, Files, Transfer };
struct Completion {
    CompletionKind kind = CompletionKind::Words;
    std::vector<std::string> words;
};
using CompletionQuery = std::function<core::DaemonResponse(const core::DaemonCommand&)>;
// Only text before the cursor participates; completion never executes commands.
Completion complete(const std::string& before_word, const std::string& word,
                    const CompletionQuery& query = {});
}
