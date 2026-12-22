#include "r2r/transport/blob_transfer.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace r2r::transport {

namespace {

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Long pre-suffice written on a big end, not directly to memcpy, a uint32_t:
// This will enter the byte sequence into the line format, and an astronomical number of lengths will be read between the isomer nodes.
void write_u32_be(char* p, uint32_t v) {
    p[0] = static_cast<char>((v >> 24) & 0xFF);
    p[1] = static_cast<char>((v >> 16) & 0xFF);
    p[2] = static_cast<char>((v >> 8) & 0xFF);
    p[3] = static_cast<char>(v & 0xFF);
}

uint32_t read_u32_be(const char* p) {
    return (static_cast<uint32_t>(static_cast<unsigned char>(p[0])) << 24) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 8) |
           static_cast<uint32_t>(static_cast<unsigned char>(p[3]));
}

}  // namespace

// -----------------------------------------------------------------------------
// BlobMeta
// -----------------------------------------------------------------------------

nlohmann::json BlobMeta::to_json() const {
    nlohmann::json j;
    j["id"] = id;
    j["name"] = name;
    j["mime"] = mime_type;
    j["shape"] = shape;
    j["ts"] = timestamp_us;
    j["size"] = total_size;
    j["shards"] = shard_count;
    j["shard_size"] = shard_size;
    j["port"] = source_port;  // Source port name (blob by port route)
    return j;
}

BlobMeta BlobMeta::from_json(const nlohmann::json& j) {
    BlobMeta m;
    m.id = j.value("id", "");
    m.name = j.value("name", "");
    m.mime_type = j.value("mime", "");
    if (j.contains("shape") && j["shape"].is_array()) {
        for (const auto& s : j["shape"]) m.shape.push_back(s.get<int64_t>());
    }
    m.timestamp_us = j.value("ts", static_cast<int64_t>(0));
    m.total_size = j.value("size", static_cast<size_t>(0));
    m.shard_count = j.value("shards", static_cast<size_t>(0));
    // Spectrometry transfers with metadata without local constants: Both-end versions must be divided by the sender 's cut
    // by using local constants to calculate the misdirected, misspelled data.
    m.shard_size = j.value("shard_size", kBlobShardSize);
    if (m.shard_size == 0) m.shard_size = kBlobShardSize;
    m.source_port = j.value("port", "");  // Missing field = empty, compatible with old nodes
    return m;
}

BlobMeta make_blob_meta(const r2r::Blob& blob, const std::string& blob_id) {
    BlobMeta m;
    m.id = blob_id;
    m.name = blob.name;
    m.mime_type = blob.mime_type;
    m.shape = blob.shape;
    m.timestamp_us = blob.timestamp_us;
    m.total_size = blob.data.size();
    m.shard_size = kBlobShardSize;
    m.source_port = blob.source_port;
    // Takes the whole up. The empty blob 's shell_count is 0, and empty data is obtained directly during the reorganization, without special exceptions.
    m.shard_count = (blob.data.size() + kBlobShardSize - 1) / kBlobShardSize;
    return m;
}

bool slice_shard(const r2r::Blob& blob, size_t seq, std::vector<uint8_t>& out) {
    size_t offset = seq * kBlobShardSize;
    if (offset >= blob.data.size()) {
        out.clear();
        return false;
    }
    size_t len = std::min(kBlobShardSize, blob.data.size() - offset);
    out.assign(blob.data.begin() + offset, blob.data.begin() + offset + len);
    return true;
}

// -----------------------------------------------------------------------------
// Snippet load frame
// -----------------------------------------------------------------------------

std::string frame_shard_push(const std::string& blob_id, size_t seq, const uint8_t* data,
                             size_t len) {
    nlohmann::json header;
    header["id"] = blob_id;
    header["seq"] = seq;
    std::string h = header.dump();

    std::string framed;
    framed.resize(4 + h.size() + len);
    write_u32_be(&framed[0], static_cast<uint32_t>(h.size()));
    std::memcpy(&framed[4], h.data(), h.size());
    // base64: It'll increase the volume of 33% and decode it twice.
    // The 100 MB scale is unacceptable.
    if (len > 0) std::memcpy(&framed[4 + h.size()], data, len);
    return framed;
}

bool parse_shard_push(std::string_view payload, std::string& blob_id_out, size_t& seq_out,
                      std::vector<uint8_t>& data_out) {
    if (payload.size() < 4) return false;

    uint32_t h_len = read_u32_be(payload.data());
    // The upper border check is impossible: h_len comes from the network, and when damaged, the following structures are read across the border.
    if (h_len == 0 || h_len > payload.size() - 4) return false;

    try {
        auto header = nlohmann::json::parse(payload.substr(4, h_len));
        blob_id_out = header.value("id", "");
        seq_out = header.value("seq", static_cast<size_t>(0));
        if (blob_id_out.empty()) return false;
    } catch (...) {
        return false;
    }

    const char* body = payload.data() + 4 + h_len;
    size_t body_len = payload.size() - 4 - h_len;
    data_out.assign(reinterpret_cast<const uint8_t*>(body),
                    reinterpret_cast<const uint8_t*>(body) + body_len);
    return true;
}

std::string frame_shard_reply(const std::string& blob_id, size_t seq, const uint8_t* data,
                              size_t len) {
    // The format is the same as that of the frame to which the parse_shard_push can be used again.
    // A single name is used only to express semantic differences (responses, not requests).
    return frame_shard_push(blob_id, seq, data, len);
}

std::string encode_fetch_request(const std::string& blob_id, size_t seq) {
    nlohmann::json j;
    j["id"] = blob_id;
    j["seq"] = seq;
    return j.dump();
}

bool decode_fetch_request(const std::string& payload, std::string& blob_id_out,
                          size_t& seq_out) {
    try {
        auto j = nlohmann::json::parse(payload);
        blob_id_out = j.value("id", "");
        seq_out = j.value("seq", static_cast<size_t>(0));
        return !blob_id_out.empty();
    } catch (...) {
        return false;
    }
}

// -----------------------------------------------------------------------------
// BlobOutbox (return direction: responder deposit, caller pull)
// -----------------------------------------------------------------------------

BlobOutbox::BlobOutbox(std::string node_uuid, int ttl_ms, size_t max_bytes)
    : node_uuid_(std::move(node_uuid)), ttl_ms_(ttl_ms), max_bytes_(max_bytes) {}

std::vector<BlobMeta> BlobOutbox::put(const std::vector<r2r::Blob>& blobs,
                                      std::string* error_out) {
    std::vector<BlobMeta> metas;
    if (blobs.empty()) return metas;

    std::lock_guard<std::mutex> lock(mutex_);

    // Recovery of time-out entries before sentencing capacity: otherwise, a collection of obsolete data will fail all subsequent returns
    sweep_expired_locked();

    size_t incoming = 0;
    for (const auto& b : blobs) incoming += b.data.size();

    if (total_bytes_ + incoming > max_bytes_) {
        std::string msg = "Blob 出向暂存区超限: 已用 " + std::to_string(total_bytes_) + " + 新增 " +
                          std::to_string(incoming) + " > 上限 " + std::to_string(max_bytes_);
        if (error_out) *error_out = msg;
        spdlog::error("[BlobOutbox] {}", msg);
        // All rejections, not partial acceptances: the caller must have access to metadata corresponding to blob.
        return {};
    }

    int64_t ts = now_ms();
    for (const auto& b : blobs) {
        // id with node uuid: id cannot crash when multiple respondents return
        std::string id = node_uuid_ + "-out-" + std::to_string(ts) + "-" +
                         std::to_string(counter_++);
        BlobMeta m = make_blob_meta(b, id);

        Entry e;
        e.blob = b;
        e.stored_at_ms = ts;

        total_bytes_ += b.data.size();
        entries_.emplace(id, std::move(e));
        metas.push_back(std::move(m));
    }

    spdlog::debug("[BlobOutbox] 暂存 {} 个待返回 blob，共 {} 字节（当前总量 {}）", blobs.size(),
                  incoming, total_bytes_);
    return metas;
}

bool BlobOutbox::get_shard(const std::string& blob_id, size_t seq,
                           std::vector<uint8_t>& out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(blob_id);
    if (it == entries_.end()) {
        spdlog::warn("[BlobOutbox] 请求的 blob 不存在或已回收: {}", blob_id);
        return false;
    }
    if (!slice_shard(it->second.blob, seq, out)) {
        spdlog::warn("[BlobOutbox] 分片越界: blob={} seq={}", blob_id, seq);
        return false;
    }
    return true;
}

bool BlobOutbox::release(const std::string& blob_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(blob_id);
    if (it == entries_.end()) return false;
    total_bytes_ -= it->second.blob.data.size();
    entries_.erase(it);
    return true;
}

size_t BlobOutbox::sweep_expired() {
    std::lock_guard<std::mutex> lock(mutex_);
    return sweep_expired_locked();
}

size_t BlobOutbox::sweep_expired_locked() {
    if (ttl_ms_ <= 0) return 0;
    int64_t deadline = now_ms() - ttl_ms_;
    size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second.stored_at_ms < deadline) {
            // The caller may collapse after obtaining metadata or give up over time. If there is no TTL
            // A failed peer can eat up the memory.
            spdlog::info("[BlobOutbox] 回收超时未取走的 blob: {} ({} 字节)", it->first,
                         it->second.blob.data.size());
            total_bytes_ -= it->second.blob.data.size();
            it = entries_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

size_t BlobOutbox::count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

size_t BlobOutbox::total_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_bytes_;
}

bool fetch_and_assemble(const BlobMeta& meta, const ShardFetcher& fetch, r2r::Blob& out,
                        std::string* error_out) {
    out.name = meta.name;
    out.mime_type = meta.mime_type;
    out.source_port = meta.source_port;
    out.shape = meta.shape;
    out.timestamp_us = meta.timestamp_us;
    out.data.clear();
    out.data.reserve(meta.total_size);

    for (size_t seq = 0; seq < meta.shard_count; ++seq) {
        std::vector<uint8_t> shard;
        if (!fetch(meta.id, seq, shard)) {
            std::string msg = "分片 " + std::to_string(seq) + "/" +
                              std::to_string(meta.shard_count) + " 拉取失败 (blob " + meta.id + ")";
            if (error_out) *error_out = msg;
            spdlog::error("[BlobTransfer] {}", msg);
            // One missing won't work. There's no partial success.
            out.data.clear();
            return false;
        }
        out.data.insert(out.data.end(), shard.begin(), shard.end());
    }

    // General Inspector's Check: All the pieces are complete but not the same length, indicating that there is a lack of consistency in the interpretation of the cut method at both ends.
    if (out.data.size() != meta.total_size) {
        std::string msg = "blob " + meta.id + " 重组后长度不符: 期望 " +
                          std::to_string(meta.total_size) + "，实得 " +
                          std::to_string(out.data.size());
        if (error_out) *error_out = msg;
        spdlog::error("[BlobTransfer] {}", msg);
        out.data.clear();
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------------
// BlobStagingArea
// -----------------------------------------------------------------------------

BlobStagingArea::BlobStagingArea(int ttl_ms, size_t max_bytes)
    : ttl_ms_(ttl_ms), max_bytes_(max_bytes) {}

bool BlobStagingArea::put_shard(const std::string& blob_id, size_t seq,
                                std::vector<uint8_t> data, std::string* error_out) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Recovery of time-out entries before sentencing capacity: otherwise, a collection of obsolete data will be rejected for any subsequent push.
    sweep_expired_locked();

    size_t incoming = data.size();
    if (total_bytes_ + incoming > max_bytes_) {
        std::string msg = "Blob 暂存区超限: 已用 " + std::to_string(total_bytes_) + " + 新增 " +
                          std::to_string(incoming) + " > 上限 " + std::to_string(max_bytes_);
        if (error_out) *error_out = msg;
        spdlog::error("[BlobStaging] {}", msg);
        // Unequivocal rejection rather than silence: a silence that exposes failure to irrelevant reorganizations
        return false;
    }

    auto& p = pending_[blob_id];
    if (p.first_seen_ms == 0) p.first_seen_ms = now_ms();

    auto it = p.shards.find(seq);
    if (it != p.shards.end()) {
        // Repeat delivery (sender retry): cover with new and fix bytes
        total_bytes_ -= it->second.size();
        p.bytes -= it->second.size();
    }

    p.bytes += incoming;
    total_bytes_ += incoming;
    p.shards[seq] = std::move(data);
    return true;
}

bool BlobStagingArea::assemble(const BlobMeta& meta, r2r::Blob& out, std::string* error_out) {
    std::lock_guard<std::mutex> lock(mutex_);

    out.name = meta.name;
    out.mime_type = meta.mime_type;
    out.source_port = meta.source_port;
    out.shape = meta.shape;
    out.timestamp_us = meta.timestamp_us;
    out.data.clear();

    auto pit = pending_.find(meta.id);
    if (pit == pending_.end()) {
        // shard_count is an empty 0. blob has never pushed any fractions. It's normal.
        if (meta.shard_count == 0 && meta.total_size == 0) return true;
        std::string msg = "暂存区没有 blob " + meta.id + " 的任何分片";
        if (error_out) *error_out = msg;
        spdlog::error("[BlobStaging] {}", msg);
        return false;
    }

    out.data.reserve(meta.total_size);
    for (size_t seq = 0; seq < meta.shard_count; ++seq) {
        auto sit = pit->second.shards.find(seq);
        if (sit == pit->second.shards.end()) {
            std::string msg = "blob " + meta.id + " 缺分片 " + std::to_string(seq) + "/" +
                              std::to_string(meta.shard_count);
            if (error_out) *error_out = msg;
            spdlog::error("[BlobStaging] {}", msg);
            // One missing item is not available, and there is no "partial success".
            out.data.clear();
            return false;
        }
        out.data.insert(out.data.end(), sit->second.begin(), sit->second.end());
    }

    // The Director General's verification that the fractions are complete but not in the same length indicates that there is a lack of consistency in the interpretation of the cut method at both ends.
    // If passed silently, the misalignment of data would be in the hands of the primitive and would be more difficult to trace than a direct failure.
    if (out.data.size() != meta.total_size) {
        std::string msg = "blob " + meta.id + " 重组后长度不符: 期望 " +
                          std::to_string(meta.total_size) + "，实得 " +
                          std::to_string(out.data.size());
        if (error_out) *error_out = msg;
        spdlog::error("[BlobStaging] {}", msg);
        out.data.clear();
        return false;
    }

    discard_locked(meta.id);
    return true;
}

bool BlobStagingArea::assemble_all(const std::vector<BlobMeta>& metas,
                                   std::vector<r2r::Blob>& out, std::string* error_out) {
    out.clear();
    out.reserve(metas.size());
    for (const auto& m : metas) {
        r2r::Blob b;
        if (!assemble(m, b, error_out)) {
            // The whole batch failed: the caller's access to the blob must match the metadata to the metadata.
            // One less will be used in the primitive by the wrong index.
            out.clear();
            return false;
        }
        out.push_back(std::move(b));
    }
    return true;
}

size_t BlobStagingArea::sweep_expired() {
    std::lock_guard<std::mutex> lock(mutex_);
    return sweep_expired_locked();
}

size_t BlobStagingArea::sweep_expired_locked() {
    if (ttl_ms_ <= 0) return 0;
    int64_t deadline = now_ms() - ttl_ms_;
    size_t removed = 0;
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (it->second.first_seen_ms < deadline) {
            // Sender may collapse halfway, or subsequent RPC will never come. If there is no TTL
            // A failed peer can eat up the memory.
            spdlog::info("[BlobStaging] 回收超时未重组的 blob: {} ({} 字节, {} 片)", it->first,
                         it->second.bytes, it->second.shards.size());
            total_bytes_ -= it->second.bytes;
            it = pending_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

bool BlobStagingArea::discard(const std::string& blob_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return discard_locked(blob_id);
}

bool BlobStagingArea::discard_locked(const std::string& blob_id) {
    auto it = pending_.find(blob_id);
    if (it == pending_.end()) return false;
    total_bytes_ -= it->second.bytes;
    pending_.erase(it);
    return true;
}

size_t BlobStagingArea::blob_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_.size();
}

size_t BlobStagingArea::total_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return total_bytes_;
}

// -----------------------------------------------------------------------------
// Metadata & Envelope Decoding
// -----------------------------------------------------------------------------

nlohmann::json encode_blob_metas(const std::vector<BlobMeta>& metas) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : metas) arr.push_back(m.to_json());
    return arr;
}

std::vector<BlobMeta> decode_blob_metas(const nlohmann::json& arr) {
    std::vector<BlobMeta> metas;
    if (!arr.is_array()) return metas;
    for (const auto& j : arr) metas.push_back(BlobMeta::from_json(j));
    return metas;
}

std::string wrap_rpc_envelope(const std::string& params_json,
                              const std::vector<BlobMeta>& metas,
                              const std::string& sender_uuid,
                              const std::string& auth_json) {
    // blob and auth do not include envelopes: the line format is exactly the same as before the change, and the behaviour of the old nodes remains unchanged.
    // require_auth has to transmit auth_json in an envelope when it is on, even if there is no blob.
    if (metas.empty() && auth_json.empty()) return params_json;

    nlohmann::json env;
    env[kEnvelopeMarker] = 1;
    // params is saved as a string, not parsed: it wants to be given in the primitive.
    // The resolution re-sequencing loses the key sequence and the number format.
    env["params"] = params_json;
    if (!metas.empty()) env["blobs"] = encode_blob_metas(metas);
    env["sender"] = sender_uuid;
    // auth field: Save as it is with a string (a JSON object string {uuid,ts,sig}). The signature is correct
    // {uuid,ts} other than params_json counts, so this string saves does not affect the signature.
    if (!auth_json.empty()) env["auth"] = auth_json;
    return env.dump();
}

bool unwrap_rpc_envelope(const std::string& payload, std::string& params_out,
                         std::vector<BlobMeta>& metas_out, std::string& sender_uuid_out,
                         std::string* auth_out) {
    params_out = payload;
    metas_out.clear();
    sender_uuid_out.clear();
    if (auth_out) auth_out->clear();

    // Not JSON, or JSON, but without envelope tags, are treated as `unique calls without blob'.
    // This compatible path is necessary: calls without blob and old version nodes go here.
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(payload);
    } catch (...) {
        return false;
    }
    if (!j.is_object() || !j.contains(kEnvelopeMarker)) return false;

    params_out = j.value("params", std::string("{}"));
    sender_uuid_out = j.value("sender", std::string(""));
    if (j.contains("blobs")) metas_out = decode_blob_metas(j["blobs"]);
    if (auth_out && j.contains("auth")) *auth_out = j.value("auth", std::string(""));
    return true;
}

}  // namespace r2r::transport
