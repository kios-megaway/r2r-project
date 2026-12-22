#include "r2r/collab/stream_capture.hpp"
#include "r2r/core/capture_wire.hpp"
#include "r2r/transport/stream_sha256.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <set>
#include <sstream>
#include <thread>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

namespace r2r::collab {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
int64_t ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }
int64_t unix_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
size_t number(const Json& j, const char* key, size_t fallback, size_t low, size_t high) {
    if (!j.contains(key)) return fallback;
    const auto& v = j.at(key);
    if (!v.is_number_integer() || v.get<int64_t>() < 0 || v.get<uint64_t>() < low || v.get<uint64_t>() > high)
        throw std::invalid_argument(std::string(key) + " out of range");
    return v.get<size_t>();
}
std::string identity(const Json& j) {
    auto id = j.at("capture_id").get<std::string>();
    if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string::npos) throw std::invalid_argument("invalid capture_id");
    return id;
}
void atomic_json(const fs::path& path, const Json& data) {
    auto tmp = path; tmp += ".tmp";
    std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
    file << data.dump(2); file.close();
    if (!file) throw std::runtime_error("capture manifest write failed");
    int fd = ::open(tmp.c_str(), O_RDONLY);
    if (fd < 0 || ::fsync(fd)) { if (fd >= 0) ::close(fd); throw std::runtime_error("capture manifest sync failed"); }
    ::close(fd); fs::rename(tmp, path);
}
Json load_json(const fs::path& path) {
    std::ifstream file(path); if (!file) throw std::invalid_argument("capture not found");
    return Json::parse(file);
}
std::string file_hash(const fs::path& path) {
    r2r::transport::StreamSha256 hash; if (!hash.valid()) throw std::runtime_error("SHA-256 unavailable");
    std::ifstream file(path, std::ios::binary); if (!file) throw std::runtime_error("capture checksum read failed");
    char buffer[65536]; while (file) { file.read(buffer, sizeof(buffer)); hash.update(buffer, file.gcount()); }
    if (!file.eof()) throw std::runtime_error("capture checksum read failed");
    auto digest = hash.finalize(); if (digest.empty()) throw std::runtime_error("capture checksum failed"); return digest;
}
void tar_file(std::ofstream& out, const fs::path& path, const std::string& name) {
    char header[512] = {};
    auto size = fs::file_size(path);
    std::memcpy(header, name.data(), std::min(name.size(), size_t(99)));
    std::snprintf(header + 100, 8, "%07o", 0600);
    std::snprintf(header + 108, 8, "%07o", 0); std::snprintf(header + 116, 8, "%07o", 0);
    std::snprintf(header + 124, 12, "%011llo", static_cast<unsigned long long>(size));
    std::snprintf(header + 136, 12, "%011o", 0);
    std::memset(header + 148, ' ', 8); header[156] = '0';
    std::memcpy(header + 257, "ustar", 5); std::memcpy(header + 263, "00", 2);
    unsigned sum = 0; for (unsigned char c : header) sum += c;
    std::snprintf(header + 148, 7, "%06o", sum); header[155] = ' ';
    out.write(header, 512);
    std::ifstream in(path, std::ios::binary); char buffer[65536];
    uint64_t remaining = size;
    while (remaining) {
        auto count = std::min<uint64_t>(remaining, sizeof(buffer)); in.read(buffer, count);
        if (uint64_t(in.gcount()) != count) throw std::runtime_error("capture export read failed");
        out.write(buffer, count); remaining -= count;
    }
    char padding[512] = {}; if (size % 512) out.write(padding, 512 - size % 512);
}
Json recover_capture(const fs::path& dir, Json manifest) {
    if (!fs::exists(dir / "data.bin")) std::ofstream(dir / "data.bin", std::ios::binary).close();
    if (!fs::exists(dir / "index.jsonl")) std::ofstream(dir / "index.jsonl", std::ios::binary).close();
    const auto data_size = fs::file_size(dir / "data.bin");
    std::ifstream input(dir / "index.jsonl");
    std::ofstream repaired(dir / "index.recover", std::ios::binary);
    std::string line; size_t cursor = 0, data_end = 0, index_bytes = 0;
    std::vector<size_t> counts(manifest.at("channels").size(), 0);
    while (std::getline(input, line)) {
        if (input.eof()) break; // A committed index entry includes its newline.
        try {
            const auto row = Json::parse(line);
            const auto offset = row.at("offset").get<uint64_t>(), size = row.at("size_bytes").get<uint64_t>();
            const auto channel = row.at("channel").get<size_t>();
            if (row.at("cursor").get<uint64_t>() != cursor + 1 || offset != data_end || offset > data_size || size > data_size - offset || channel >= counts.size()) break;
            repaired << line << '\n'; index_bytes += line.size() + 1; data_end += size; ++cursor; ++counts[channel];
        } catch (const std::exception&) { break; }
    }
    repaired.close(); input.close(); if (!repaired) throw std::runtime_error("capture recovery write failed");
    fs::rename(dir / "index.recover", dir / "index.jsonl"); fs::resize_file(dir / "data.bin", data_end);
    size_t blobs = 0;
    if (fs::exists(dir / "blobs")) for (const auto& file : fs::directory_iterator(dir / "blobs")) if (file.is_regular_file()) blobs += file.file_size();
    manifest["state"] = "INTERRUPTED"; manifest["stop_reason"] = "daemon_restart";
    manifest["recovery_reconciled"] = true; manifest["frames"] = cursor; manifest["queued_bytes"] = 0;
    manifest["storage_bytes"] = data_end + index_bytes + blobs;
    manifest["recovery_note"] = "Recovered complete index entries and their valid data ranges; incomplete tail removed. Counts since last checkpoint may be unavailable.";
    for (size_t i = 0; i < counts.size(); ++i) manifest["channel_stats"][i]["recorded"] = counts[i];
    manifest["file_sha256"] = {{"data.bin", file_hash(dir / "data.bin")}, {"index.jsonl", file_hash(dir / "index.jsonl")}};
    atomic_json(dir / "manifest.json", manifest); return manifest;
}
Json segment(const fs::path& path, const Json& opts) {
    size_t offset = number(opts, "offset", 0, 0, INT64_MAX), limit = number(opts, "limit", 65536, 1, 131072);
    auto size = fs::file_size(path); if (offset > size) throw std::invalid_argument("offset exceeds file size");
    auto count = std::min<uint64_t>(limit, size - offset);
    std::ifstream file(path, std::ios::binary); file.seekg(offset); std::string bytes(count, '\0');
    file.read(bytes.data(), count); if (!file) throw std::runtime_error("capture segment read failed");
    static const char hex[] = "0123456789abcdef"; std::string encoded; encoded.reserve(count * 2);
    for (unsigned char c : bytes) { encoded += hex[c >> 4]; encoded += hex[c & 15]; }
    return {{"offset", offset}, {"next_offset", offset + count}, {"total_bytes", size}, {"has_more", offset + count < size}, {"encoding", "hex"}, {"data", encoded}};
}
}
struct StreamCapture::Recording : std::enable_shared_from_this<Recording> {
    struct Pending { size_t channel; int64_t received; uint64_t original, sequence, produced; bool envelope; std::string data; };
    fs::path dir;
    Json manifest, channels;
    Subscribe subscribe;
    Lease lease;
    Fetch fetch;
    bool capture_blobs = true;
    size_t blob_bytes = 0;
    std::mutex mutex, stop_mutex;
    std::condition_variable cv;
    std::deque<Pending> queue;
    std::vector<std::shared_ptr<void>> subscriptions;
    std::thread writer;
    std::atomic<bool> accepting{false}, stopping{false}, finished{false};
    std::atomic<size_t> lock_drops{0};
    size_t queue_bytes = 0, queue_limit = 0, max_bytes = 0, sample_bytes = 0, max_frames = 0, written = 0, frames = 0;
    int64_t start_ns = 0, end_ns = 0, interval_ns = 0;
    std::vector<int64_t> next_sample;
    std::vector<uint64_t> last_sequence;
    std::string reason = "user_stop";
    ~Recording() { stop(); }
    void renew(bool enabled) {
        for (const auto& channel : channels) if (channel.value("mirror", false))
            lease(channel.at("topic"), {{"capture_id", manifest.at("capture_id")}, {"enabled", enabled}, {"ttl_ms", 3000},
                {"max_bytes", sample_bytes}, {"interval_ns", interval_ns}});
    }
    void receive(size_t channel, std::string_view raw) {
        if (!accepting.load(std::memory_order_acquire)) return;
        auto now = ns(); if (now >= end_ns) return;
        std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
        if (!lock.owns_lock()) { ++lock_drops; return; }
        if (!accepting.load(std::memory_order_acquire)) return;
        auto& stats = manifest["channel_stats"][channel];
        stats["observed"] = stats["observed"].get<size_t>() + 1;
        auto frame = r2r::core::decode_capture(raw, channels[channel].value("mirror", false));
        if (frame.enveloped) {
            auto previous = last_sequence[channel];
            if (previous && frame.mirror_sequence <= previous) stats["mirror_sequence_resets"] = stats.value("mirror_sequence_resets", size_t(0)) + 1;
            if (previous && frame.mirror_sequence > previous + 1)
                stats["mirror_sequence_gaps"] = stats.value("mirror_sequence_gaps", uint64_t(0)) + frame.mirror_sequence - previous - 1;
            last_sequence[channel] = frame.mirror_sequence;
        }
        if (now < next_sample[channel]) { stats["rate_limited"] = stats["rate_limited"].get<size_t>() + 1; return; }
        next_sample[channel] = now + interval_ns;
        size_t count = std::min(frame.payload.size(), sample_bytes);
        if (queue.size() >= 512 || queue_bytes + count > queue_limit) {
            stats["queue_dropped"] = stats["queue_dropped"].get<size_t>() + 1; return;
        }
        queue.push_back({channel, now, frame.original_size, frame.mirror_sequence, frame.producer_unix_ns, frame.enveloped, std::string(frame.payload.substr(0, count))});
        queue_bytes += count; cv.notify_one();
    }
    Json snapshot() {
        std::lock_guard<std::mutex> lock(mutex); auto out = manifest;
        out["callback_contention_dropped"] = lock_drops.load(); out["queued_bytes"] = queue_bytes;
        out["frames"] = frames; out["storage_bytes"] = written + blob_bytes;
        if (!finished && out.value("state", "") != "RUNNING") out["state"] = "FINALIZING";
        return out;
    }
    void flush_manifest(bool final = false) {
        auto value = snapshot();
        if (final && value.value("state", "") == "FINALIZING") { std::lock_guard<std::mutex> lock(mutex); value["state"] = manifest.at("state"); }
        atomic_json(dir / "manifest.json", value);
    }
    void capture_blobrefs(std::string_view bytes, Json& record) {
        Json refs = Json::array();
        const auto blob_deadline = std::min<int64_t>(end_ns, ns() + 200000000);
        try {
            const auto* b = reinterpret_cast<const unsigned char*>(bytes.data());
            auto u16 = [&](size_t off) -> size_t { if (off + 2 > bytes.size()) throw std::runtime_error("truncated blob reference table"); return b[off] | (size_t(b[off + 1]) << 8); };
            size_t pos = (42 + u16(40) + 7) & ~size_t(7);
            if (b[6] & 1) pos += 16;
            size_t count = u16(pos); pos += 2;
            if (count > 64) throw std::runtime_error("too many blob references");
            auto text = [&](size_t& off) { size_t len = u16(off); off += 2; if (off + len > bytes.size()) throw std::runtime_error("truncated blob reference"); auto s = std::string(bytes.substr(off, len)); off += len; return s; };
            for (size_t i = 0; i < count; ++i) {
                auto path = text(pos);
                if (path.size() > 256) throw std::runtime_error("blob field path exceeds 256 bytes");
                if (pos + 40 > bytes.size()) throw std::runtime_error("truncated blob metadata");
                auto size = r2r::core::capture_u64(bytes, pos); pos += 8;
                static const char hex[] = "0123456789abcdef"; std::string sha;
                for (size_t j = 0; j < 32; ++j) { auto c = b[pos++]; sha += hex[c >> 4]; sha += hex[c & 15]; }
                auto key = text(pos);
                Json ref = {{"field", path}, {"sha256", sha}, {"size_bytes", size}, {"available", false}};
                if (!capture_blobs || !fetch) ref["reason"] = "blob_capture_disabled";
                else if (size > 8 * 1024 * 1024 || written + blob_bytes + size + bytes.size() + 65536 > max_bytes) ref["reason"] = "blob_storage_limit";
                else if (ns() >= blob_deadline || stopping) ref["reason"] = "blob_time_budget";
                else {
                    auto target = dir / "blobs" / (sha + ".bin");
                    if (fs::exists(target)) { ref["available"] = true; ref["file"] = "blobs/" + sha + ".bin"; }
                    else {
                        std::string payload;
                        if (!fetch(key, std::max(1, int((blob_deadline - ns()) / 1000000)), payload)) ref["reason"] = "blob_unavailable";
                        else {
                            r2r::transport::StreamSha256 hash; hash.update(payload.data(), payload.size());
                            if (payload.size() != size || hash.finalize() != sha) ref["reason"] = "blob_checksum_mismatch";
                            else {
                                fs::create_directories(dir / "blobs"); std::ofstream file(target, std::ios::binary);
                                file.write(payload.data(), payload.size()); file.close(); if (!file) { std::error_code ec; fs::remove(target, ec); throw std::runtime_error("blob write failed"); }
                                { std::lock_guard<std::mutex> lock(mutex); blob_bytes += payload.size(); }
                                ref["available"] = true; ref["file"] = "blobs/" + sha + ".bin";
                            }
                        }
                    }
                }
                refs.push_back(ref);
            }
        } catch (const std::exception& e) { record["blob_error"] = e.what(); }
        record["blobs"] = refs;
    }
    void run() noexcept {
        try {
            std::ofstream data(dir / "data.bin", std::ios::binary), index(dir / "index.jsonl", std::ios::binary);
            if (!data || !index) throw std::runtime_error("capture files unavailable");
            size_t offset = 0; auto refresh = Clock::now();
            while (true) {
                Pending item; bool have_item = false;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return stopping || !queue.empty(); });
                    if (!stopping && ns() >= end_ns) { stopping = true; accepting = false; reason = "duration_limit"; }
                    if (queue.empty()) { if (stopping) break; }
                    else { have_item = true; item = std::move(queue.front()); queue.pop_front(); queue_bytes -= item.data.size(); }
                }
                if (have_item) {
                    Json record = {{"cursor", frames + 1}, {"channel", item.channel}, {"received_offset_ns", item.received - start_ns},
                        {"offset", offset}, {"size_bytes", item.data.size()}, {"original_size_bytes", item.original},
                        {"truncated", item.data.size() < item.original}, {"payload_sha256", nullptr}, {"producer_unix_ns", item.envelope ? Json(item.produced) : Json(nullptr)},
                        {"mirror_sequence", item.envelope ? Json(item.sequence) : Json(nullptr)}};
                    r2r::transport::StreamSha256 payload_hash;
                    payload_hash.update(item.data.data(), item.data.size()); record["payload_sha256"] = payload_hash.finalize();
                    if (item.data.size() >= 42 && item.data.compare(0, 4, "R2RM") == 0) {
                        const auto* b = reinterpret_cast<const unsigned char*>(item.data.data());
                        size_t length = b[40] | (size_t(b[41]) << 8), pos = (42 + length + 7) & ~size_t(7);
                        record["external_blobrefs"] = bool(b[6] & 2);
                        if ((b[6] & 1) && pos + 16 <= item.data.size()) {
                            record["source_sequence"] = r2r::core::capture_u64(item.data, pos);
                            record["source_stamp_ns"] = int64_t(r2r::core::capture_u64(item.data, pos + 8));
                        }
                    }
                    if (record.value("external_blobrefs", false)) capture_blobrefs(item.data, record);
                    for (const auto* key : {"producer_unix_ns", "source_stamp_ns", "source_sequence"})
                        if (record.contains(key) && !record[key].is_null()) record[std::string(key) + "_decimal"] = record[key].dump();
                    auto line = record.dump() + "\n";
                    if (written + blob_bytes + item.data.size() + line.size() > max_bytes || frames >= max_frames) {
                        std::lock_guard<std::mutex> lock(mutex); stopping = true; accepting = false; reason = "storage_limit";
                        manifest["storage_limit_dropped"] = manifest.value("storage_limit_dropped", size_t(0)) + queue.size() + 1;
                        queue.clear(); queue_bytes = 0; break;
                    }
                    data.write(item.data.data(), item.data.size()); index << line;
                    if (!data || !index) throw std::runtime_error("capture write failed (disk full or I/O error)");
                    offset += item.data.size();
                    { std::lock_guard<std::mutex> lock(mutex); written += item.data.size() + line.size(); ++frames;
                      auto& s = manifest["channel_stats"][item.channel]; s["recorded"] = s["recorded"].get<size_t>() + 1;
                      if (frames >= max_frames) {
                          stopping = true; accepting = false; reason = "frame_limit";
                          manifest["storage_limit_dropped"] = manifest.value("storage_limit_dropped", size_t(0)) + queue.size();
                          queue.clear(); queue_bytes = 0;
                      } }
                }
                if (Clock::now() >= refresh) {
                    data.flush(); index.flush(); if (!data || !index) throw std::runtime_error("capture flush failed");
                    renew(!stopping); flush_manifest(); refresh = Clock::now() + std::chrono::seconds(1);
                }
            }
            data.close(); index.close(); if (!data || !index) throw std::runtime_error("capture close failed");
            for (const auto* name : {"data.bin", "index.jsonl"}) {
                int fd = ::open((dir / name).c_str(), O_RDONLY);
                if (fd < 0 || ::fsync(fd)) { if (fd >= 0) ::close(fd); throw std::runtime_error("capture sync failed"); } ::close(fd);
            }
            auto checksums = Json{{"data.bin", file_hash(dir / "data.bin")}, {"index.jsonl", file_hash(dir / "index.jsonl")}};
            { std::lock_guard<std::mutex> lock(mutex); manifest["file_sha256"] = checksums; manifest["state"] = "STOPPED"; manifest["stop_reason"] = reason; }
        } catch (const std::exception& e) {
            std::lock_guard<std::mutex> lock(mutex); manifest["state"] = "FAILED"; manifest["error"] = e.what();
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex); manifest["state"] = "FAILED"; manifest["error"] = "capture transport failure";
        }
        accepting = false; stopping = true;
        try { renew(false); } catch (...) {}
        subscriptions.clear();
        { std::lock_guard<std::mutex> lock(mutex); manifest["ended_offset_ns"] = ns() - start_ns; queue.clear(); queue_bytes = 0; }
        try { flush_manifest(true); } catch (...) { std::lock_guard<std::mutex> lock(mutex); manifest["state"] = "FAILED"; manifest["error"] = "manifest persistence failed"; }
        finished = true;
    }
    void stop() {
        std::lock_guard<std::mutex> lock(stop_mutex);
        accepting = false; stopping = true; cv.notify_all();
        if (writer.joinable()) writer.join();
    }
};
StreamCapture::~StreamCapture() { shutdown(); }
void StreamCapture::shutdown() {
    std::map<std::string, std::shared_ptr<Recording>> all;
    { std::lock_guard<std::mutex> lock(mutex_); all.swap(recordings_); }
    for (auto& entry : all) entry.second->stop();
}
StreamCapture::Json StreamCapture::start(const std::string& root, const Json& options, const Json& channels, Subscribe subscribe, Lease lease, Fetch fetch) {
    if (root.empty()) throw std::invalid_argument("capture requires persistent journal storage");
    if (channels.empty() || channels.size() > 16) throw std::invalid_argument("select 1..16 output channels");
    auto duration = number(options, "duration_ms", 10000, 1, 3600000);
    auto r = std::make_shared<Recording>();
    r->sample_bytes = number(options, "max_sample_bytes", 65536, 1, 1048576);
    r->max_bytes = number(options, "max_storage_bytes", 64 * 1024 * 1024, 4096, 1024ULL * 1024 * 1024);
    r->queue_limit = number(options, "queue_bytes", 4 * 1024 * 1024, r->sample_bytes, 16 * 1024 * 1024);
    r->max_frames = number(options, "max_frames", 100000, 1, 1000000);
    r->interval_ns = 1000000000 / number(options, "max_hz", 30, 1, 1000);
    if (options.contains("capture_blobs") && !options.at("capture_blobs").is_boolean()) throw std::invalid_argument("capture_blobs must be boolean");
    r->capture_blobs = options.value("capture_blobs", true); r->fetch = std::move(fetch);
    r->channels = channels; r->subscribe = std::move(subscribe); r->lease = std::move(lease);
    std::random_device random; std::ostringstream id; id << std::hex << std::setfill('0'); for (int i = 0; i < 4; ++i) id << std::setw(8) << uint32_t(random());
    r->manifest = {{"schema_version", "r2r.capture.v1"}, {"capture_id", id.str()}, {"session_id", options.at("session_id")},
        {"state", "RUNNING"}, {"channels", channels}, {"options", options}, {"channel_stats", Json::array()},
        {"alignment", {{"clock", "collector_steady_clock"}, {"basis", "receive_time"}, {"source_clock_synchronized", false},
        {"note", "Offsets share one collector clock; source timestamps are retained, not assumed synchronized. Network and SHM mirror delays remain."}}}};
    for (size_t i = 0; i < channels.size(); ++i) r->manifest["channel_stats"].push_back({{"observed", 0}, {"rate_limited", 0}, {"queue_dropped", 0}, {"recorded", 0}});
    r->next_sample.resize(channels.size(), 0); r->last_sequence.resize(channels.size(), 0);
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = recordings_.begin(); it != recordings_.end();) {
        if (it->second->finished) { it->second->stop(); it = recordings_.erase(it); } else ++it;
    }
    if (recordings_.size() >= 4) throw std::invalid_argument("at most four active captures per daemon");
    auto base = fs::path(root) / "captures";
    uint64_t occupied = 0;
    if (fs::exists(base)) for (const auto& file : fs::recursive_directory_iterator(base)) if (file.is_regular_file()) occupied += file.file_size();
    uint64_t reserved = 0;
    for (const auto& active : recordings_) reserved += 2 * active.second->max_bytes;
    if (occupied + reserved + 2 * r->max_bytes > 4ULL * 1024 * 1024 * 1024) throw std::invalid_argument("capture storage quota (4 GiB) reached; delete old recordings");
    if (fs::space(root).available < 2 * r->max_bytes + 16 * 1024 * 1024) throw std::invalid_argument("insufficient capture disk space");
    r->dir = base / id.str(); fs::create_directories(r->dir);
    ::chmod(r->dir.parent_path().c_str(), 0700); ::chmod(r->dir.c_str(), 0700);
    try {
        std::weak_ptr<Recording> weak = r;
        for (size_t i = 0; i < channels.size(); ++i) r->subscriptions.push_back(r->subscribe(channels[i].at("topic"), [weak, i](std::string_view data) {
            if (auto current = weak.lock()) current->receive(i, data);
        }));
        r->start_ns = ns(); r->end_ns = r->start_ns + duration * 1000000LL;
        r->manifest["started_unix_ns"] = unix_ns(); r->manifest["started_unix_ns_decimal"] = r->manifest["started_unix_ns"].dump(); r->manifest["duration_ms"] = duration;
        r->manifest["max_storage_bytes"] = r->max_bytes;
        r->manifest["limits"] = {{"max_hz", 1000000000 / r->interval_ns}, {"max_sample_bytes", r->sample_bytes}, {"queue_bytes", r->queue_limit}, {"max_frames", r->max_frames}, {"capture_blobs", r->capture_blobs}};
        r->flush_manifest(); r->accepting = true; r->renew(true);
        r->writer = std::thread([ptr = r.get()] { ptr->run(); });
        recordings_.emplace(id.str(), r);
    } catch (...) { r->accepting = false; r->subscriptions.clear(); fs::remove_all(r->dir); throw; }
    return r->snapshot();
}
StreamCapture::Json StreamCapture::command(const std::string& root, const Json& options) {
    if (root.empty()) throw std::invalid_argument("capture persistence disabled");
    auto action = options.value("action", "status"); auto base = fs::path(root) / "captures";
    if (action == "list") {
        size_t offset = number(options, "offset", 0, 0, INT64_MAX), limit = number(options, "limit", 50, 1, 100);
        std::vector<std::string> ids; if (fs::exists(base)) for (const auto& entry : fs::directory_iterator(base))
            if (entry.is_directory() && fs::exists(entry.path() / "manifest.json")) ids.push_back(entry.path().filename().string());
        std::sort(ids.begin(), ids.end()); Json rows = Json::array();
        for (size_t i = offset; i < ids.size() && i - offset < limit; ++i) {
            try { auto value = command(root, {{"action", "status"}, {"capture_id", ids[i]}});
                if (!options.contains("session_id") || value.at("session_id") == options.at("session_id")) rows.push_back(value);
            } catch (...) {}
        }
        return {{"captures", rows}, {"total", ids.size()}, {"next_offset", std::min(ids.size(), offset + limit)}, {"has_more", offset + limit < ids.size()}};
    }
    static std::mutex history_mutex;
    std::unique_lock<std::mutex> file_lock(history_mutex);
    auto id = identity(options); auto dir = base / id; std::shared_ptr<Recording> r;
    { std::lock_guard<std::mutex> lock(mutex_); auto it = recordings_.find(id); if (it != recordings_.end()) r = it->second; }
    if (action == "stop") { if (r) r->stop(); }
    Json manifest = r ? r->snapshot() : load_json(dir / "manifest.json");
    if (!r && (manifest.value("state", "") == "RUNNING" || manifest.value("state", "") == "FINALIZING")) manifest = recover_capture(dir, manifest);
    if (manifest.at("state") == "FINALIZING" && action != "status") { if (r) r->stop(); manifest = r->snapshot(); }
    if (action == "status" || action == "stop") return manifest;
    if (r && manifest.at("state") != "RUNNING") { r->stop(); manifest = r->snapshot(); }
    if (!fs::exists(dir / "manifest.json")) throw std::invalid_argument("capture not found");
    if (action == "read") {
        size_t after = number(options, "after", 0, 0, INT64_MAX), limit = number(options, "limit", 100, 1, 1000);
        std::ifstream index(dir / "index.jsonl"); Json rows = Json::array(); std::string line; size_t bytes = 0;
        while (std::getline(index, line)) {
            try { auto value = Json::parse(line); if (value.at("cursor").get<size_t>() <= after) continue;
                if (rows.size() >= limit || bytes + line.size() > 512 * 1024) break;
                rows.push_back(value); after = value.at("cursor"); bytes += line.size();
            } catch (const Json::exception&) { break; }
        }
        return {{"records", rows}, {"next_cursor", after}, {"state", manifest.at("state")}, {"has_more", !line.empty() && !index.eof()}};
    }
    if (action == "data") return segment(dir / "data.bin", options);
    if (action == "export") {
        if (manifest.at("state") == "RUNNING") throw std::invalid_argument("stop capture before export");
        auto target = dir / "capture.tar";
        if (!fs::exists(target)) {
            atomic_json(dir / "manifest.json", manifest);
            std::ofstream out(dir / "capture.tar.tmp", std::ios::binary);
            tar_file(out, dir / "manifest.json", "manifest.json"); tar_file(out, dir / "index.jsonl", "index.jsonl"); tar_file(out, dir / "data.bin", "data.bin");
            if (fs::exists(dir / "blobs")) for (const auto& entry : fs::directory_iterator(dir / "blobs")) tar_file(out, entry.path(), "blobs/" + entry.path().filename().string());
            char end[1024] = {}; out.write(end, sizeof(end)); out.close(); if (!out) throw std::runtime_error("capture export failed");
            fs::rename(dir / "capture.tar.tmp", target);
            atomic_json(dir / "export.json", {{"sha256", file_hash(target)}});
        }
        if (!fs::exists(dir / "export.json")) atomic_json(dir / "export.json", {{"sha256", file_hash(target)}});
        return {{"capture_id", id}, {"format", "tar"}, {"size_bytes", fs::file_size(target)}, {"filename", "capture-" + id + ".tar"}, {"sha256", load_json(dir / "export.json").at("sha256")}};
    }
    if (action == "download") return segment(dir / "capture.tar", options);
    if (action == "delete") {
        if (manifest.at("state") == "RUNNING") throw std::invalid_argument("stop capture before delete");
        if (r) r->stop();
        fs::remove_all(dir);
        { std::lock_guard<std::mutex> lock(mutex_); recordings_.erase(id); }
        return {{"capture_id", id}, {"deleted", true}};
    }
    throw std::invalid_argument("unknown capture action");
}
}
