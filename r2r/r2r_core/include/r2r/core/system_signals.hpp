#pragma once

/**
 * @file system_signals.hpp
 * Definition of @brief R2R system signal constant
 *
 * The system signal is prefixed for control and status notifications at the frame level.
 */

namespace r2r {
namespace core {

/**
 * System signal name constant
 *
 * All system signals using __ prefix, automatically marked as signal_type = "system"
 */
namespace SystemSignals {

// == sync, corrected by elderman == @elder_man

/// Initiating signal.
constexpr const char* STARTED = "__started";

/// Word is normal end signal.
constexpr const char* FINISHED = "__finished";

/// Synchronising "%s"
constexpr const char* FAILED = "__failed";

/// _Other Organiser
constexpr const char* SUCCEEDED = "__succeeded";

// == sync, corrected by elderman == @elder_man

/// Pause Request Signal
constexpr const char* PAUSE = "__pause";

/// Resume request signal
constexpr const char* RESUME = "__resume";

/// Cancel Request Signal
constexpr const char* CANCEL = "__cancel";

}  // namespace SystemSignals

}  // namespace core
}  // namespace r2r
