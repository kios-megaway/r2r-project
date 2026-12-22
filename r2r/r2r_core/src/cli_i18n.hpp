#pragma once

namespace r2r::cli {

// Remove the global locale option before command-specific argument parsing.
// Explicit --locale overrides R2R_LANG, LC_ALL, LC_MESSAGES, and LANG, in that order.
void initialize_locale(int& argc, char** argv);
const char* locale() noexcept;

// Only call this on program-owned presentation text. Protocol keys, identifiers,
// user data, and JSON responses retain their original bytes in both languages.
const char* tr(const char* source);

}  // namespace r2r::cli
