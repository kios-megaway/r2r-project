#pragma once

#include "r2r/types.hpp"

#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace r2r::core {

/**
 * The blob storage within the Worker process, which connects the conduit decodor to the Python extension module.
 *
 * Binary data are stored separately to avoid base64 encoding in params_json.
 * Worker reusable, participating and returning blob must be emptied at the end of each step.
 * Intra-speech visits and main cycle clean-up are likely to go hand in hand, and all visits need to be locked.
 */
class WorkerBlobStore {
public:
    /// Reference of this step to blob (filled from a pip frame and called before the primitive)
    void set_input_blobs(std::vector<r2r::Blob> blobs);

    size_t input_count() const;

    /// Take a copy of the i reference blob; cross-border return
    bool get_input(size_t index, r2r::Blob& out) const;

    /**
     * Loan the i input to fn in a locked state, without producing an intermediate copy
     *
     * The reason for this is to save a copy of the 100 MB level: if get_input() takes a copy first, then by
     * Caller constructs Python bytes, the same data will be copied twice and the peak memory doubles.
     *
     * fn shall no longer call other methods of this object (std::mutex not re-enter), nor shall it allow
     * The pointer escapes outside fn - clear_input_blobs() may release it at any time after return.
     */
    bool with_input_data(size_t index,
                         const std::function<void(const uint8_t*, size_t)>& fn) const;

    /// Only fetch metadata without copying data segments - for Python side viewing shapes before deciding whether to read them
    bool get_input_meta(size_t index, std::string& name, std::string& mime,
                        std::vector<int64_t>& shape, int64_t& ts, size_t& size,
                        std::string& source_port) const;

    void clear_input_blobs();

    /// blob returns original output
    void add_return_blob(r2r::Blob blob);

    size_t return_count() const;

    /// Remove all returned blob (both emptied) and call when sending the result frame
    std::vector<r2r::Blob> take_return_blobs();

    void clear_return_blobs();

private:
    mutable std::mutex mutex_;
    std::vector<r2r::Blob> input_blobs_;
    std::vector<r2r::Blob> return_blobs_;
};

/// Worker is a single process interpreter, so there is no need to distinguish between examples by step.
WorkerBlobStore& worker_blob_store();

}  // namespace r2r::core
