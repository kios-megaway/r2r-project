#include "cli_i18n.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace r2r::cli {
namespace {
bool english = true;

std::string language(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto separator = value.find_first_of("_-.@");
    return value.substr(0, separator);
}

std::string environment_locale() {
    for (const char* name : {"R2R_LANG", "LC_ALL", "LC_MESSAGES", "LANG"}) {
        if (const auto* value = std::getenv(name); value && *value) return value;
    }
    return "en";
}
}  // namespace

void initialize_locale(int& argc, char** argv) {
    std::string selected = "auto";
    int output = 1;
    bool options = true;
    for (int input = 1; input < argc; ++input) {
        const std::string argument = argv[input];
        if (argument == "--") options = false;
        if (options && argument == "--locale") {
            if (++input >= argc) throw std::invalid_argument("--locale requires en, zh, or auto");
            selected = argv[input];
        } else if (options && argument.rfind("--locale=", 0) == 0) {
            selected = argument.substr(9);
        } else {
            argv[output++] = argv[input];
        }
    }
    if (selected == "auto") selected = environment_locale();
    else if (language(selected) != "en" && language(selected) != "zh")
        throw std::invalid_argument("Unsupported --locale: " + selected + "; use en, zh, or auto");
    english = language(selected) != "zh";
    argc = output;
    argv[argc] = nullptr;
}

const char* locale() noexcept { return english ? "en" : "zh"; }

const char* tr(const char* source) {
    if (!english) return source;
    static const std::unordered_map<std::string, const char*> messages = {
#include "cli_messages.inc"
    };
    const auto found = messages.find(source);
    return found == messages.end() ? source : found->second;
}
}  // namespace r2r::cli
