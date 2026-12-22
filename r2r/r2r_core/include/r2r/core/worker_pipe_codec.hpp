#pragma once

#include "r2r/types.hpp"

#include <functional>
#include <cstddef>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace r2r::core {

/**
 * Worker pipe framing with JSON headers and raw binary blob sections.
 *
 * Read/write loops handle partial transfers and EINTR. Each side completes its
 * request or response phase before switching direction to avoid full-pipe
 * deadlocks. Validate frame lengths and blob counts before allocating memory.
 */

/// Frame numbers "R2RP", used to fail early in the event of a loss of length, rather than to allocate a buffer of astronomical numbers
constexpr uint32_t kWorkerPipeMagic = 0x52325250u;

/// JSON head cap. The header only contains the text of the parameters and results, and the length field above this scale is corrupted.
constexpr uint32_t kMaxPipeHeaderBytes = 16u * 1024 * 1024;

/// Single message blob data ceiling. Target size is 1-100 MB, which can still be stopped after leaving the balance behind.
/// The damaged length field (otherwise, a random u64 will be direct to OOM).
constexpr uint64_t kMaxPipeBlobBytes = 512ull * 1024 * 1024;

/// The maximum number of blob for a single message is also used to block damaged segments.
constexpr uint32_t kMaxPipeBlobCount = 4096;

/**
 * A frame pipe message: a JSON head +, some blob
 *
 * The request is shared with the answer. The headline is agreed by the caller.
 * The response is success/message/data, this module is only for handling.
 */
struct WorkerPipeMessage {
    nlohmann::json header;
    std::vector<r2r::Blob> blobs;
};

/**
 * Write a frame to fd.
 * @return false indicates that the counterparty has been closed or errored, errmsg gives reasons
 */
bool write_pipe_message(int fd, const WorkerPipeMessage& msg, std::string* errmsg = nullptr, const std::function<bool()>& cancelled = {});

/**
 * Read a frame from fd.
 *
 * The two situations to return to false need to be distinguished: the end is normally closed (EOF, errmsg is)
 * "EOF" means elegance, and the rest is a real mistake.
 */
bool read_pipe_message(int fd, WorkerPipeMessage& out, std::string* errmsg = nullptr, const std::function<bool()>& cancelled = {});

/// For testing and other paths that need to be written precisely: Cyclops until finished, processing EINTR
bool write_all(int fd, const void* data, size_t len, std::string* errmsg = nullptr, const std::function<bool()>& cancelled = {});

/// Loop reading until fully read the bytes of the pen. The peer closes before full reading with errmsg= "EOF"
bool read_exact(int fd, void* data, size_t len, std::string* errmsg = nullptr, const std::function<bool()>& cancelled = {});

/**
 * Sets SIGPIPE as SIG_IGN to write back to EPIPE after the end exits.
 * Process pool initialization and sub-process start-up are called to avoid relying on signal settings in other operating libraries.
 */
void ignore_sigpipe();

}  // namespace r2r::core
