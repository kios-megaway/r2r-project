#pragma once
#include <istream>
#include "cli_client.hpp"
namespace r2r::cli { int run_capture(r2r::core::IDaemonClient&, std::istream&, bool); }
