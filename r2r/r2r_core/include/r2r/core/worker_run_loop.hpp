#pragma once

#include <string>

namespace r2r::core {

/**
 * Worker receive/execute/reply loop, called by the launcher after exec.
 *
 * worker_run_loop.cpp embeds CPython and is compiled for each Python ABI into its
 * Worker executable. It stays outside libr2r_core so Daemon remains ABI-independent.
 * The loop initializes Python and stream bindings, then reads commands until EOF.
 * pipe_in_fd carries commands, pipe_out_fd results, script_dir joins sys.path,
 * and worker_id identifies logging and cancellation slots.
 */
void worker_main_loop(int pipe_in_fd, int pipe_out_fd,
                      const std::string& script_dir, int worker_id);

}  // namespace r2r::core
