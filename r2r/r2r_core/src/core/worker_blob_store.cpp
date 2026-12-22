#include "r2r/core/worker_blob_store.hpp"

#include <spdlog/spdlog.h>

namespace r2r::core {

WorkerBlobStore& worker_blob_store() {
    static WorkerBlobStore instance;
    return instance;
}

void WorkerBlobStore::set_input_blobs(std::vector<r2r::Blob> blobs) {
    std::lock_guard<std::mutex> lock(mutex_);
    input_blobs_ = std::move(blobs);
}

size_t WorkerBlobStore::input_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return input_blobs_.size();
}

bool WorkerBlobStore::get_input(size_t index, r2r::Blob& out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= input_blobs_.size()) return false;
    out = input_blobs_[index];
    return true;
}

bool WorkerBlobStore::with_input_data(
    size_t index, const std::function<void(const uint8_t*, size_t)>& fn) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= input_blobs_.size()) return false;
    const auto& d = input_blobs_[index].data;
    // Data() may be nulkpt to avoid emptiness of a non-empty pointer
    static const uint8_t kEmpty = 0;
    fn(d.empty() ? &kEmpty : d.data(), d.size());
    return true;
}

bool WorkerBlobStore::get_input_meta(size_t index, std::string& name, std::string& mime,
                                     std::vector<int64_t>& shape, int64_t& ts,
                                     size_t& size, std::string& source_port) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= input_blobs_.size()) return false;
    const auto& b = input_blobs_[index];
    name = b.name;
    mime = b.mime_type;
    shape = b.shape;
    ts = b.timestamp_us;
    size = b.data.size();
    source_port = b.source_port;
    return true;
}

void WorkerBlobStore::clear_input_blobs() {
    std::lock_guard<std::mutex> lock(mutex_);
    // shrink, not just clear: Participation may be at 100 MB level, and clear() reserves will allow
    // Worker's permanent memory is parked at historical peaks, and Worker has a long life cycle.
    input_blobs_ = std::vector<r2r::Blob>();
}

void WorkerBlobStore::add_return_blob(r2r::Blob blob) {
    std::lock_guard<std::mutex> lock(mutex_);
    return_blobs_.push_back(std::move(blob));
}

size_t WorkerBlobStore::return_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return return_blobs_.size();
}

std::vector<r2r::Blob> WorkerBlobStore::take_return_blobs() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<r2r::Blob> out = std::move(return_blobs_);
    // vector status after move is not specified, reset significantly instead of relying on moved-from just happens to be empty
    return_blobs_ = std::vector<r2r::Blob>();
    return out;
}

void WorkerBlobStore::clear_return_blobs() {
    std::lock_guard<std::mutex> lock(mutex_);
    return_blobs_ = std::vector<r2r::Blob>();
}

}  // namespace r2r::core
