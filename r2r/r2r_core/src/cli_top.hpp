#pragma once
#include <istream>
#include "cli_client.hpp"
namespace r2r::cli { int run_top(r2r::core::IDaemonClient& client, std::istream& args, bool json_mode); }
