// File requests use bounded in-flight windows. Hashing and progress callbacks
// remain ordered; a failed/cancelled transfer drains workers before aborting.

#include "r2r/transport/zenoh_transport.hpp"

#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <vector>
#include <future>
#include <deque>
#include <sys/stat.h>
#include "r2r/transport/file_commit.hpp"

#include <fcntl.h>
#include <unistd.h>

namespace fs = std::filesystem;
namespace z = zenoh;

namespace r2r::transport {

namespace {

// 1 MiB per block: twice as large as the 512KiB of the General blob, halving the number of trips. Zenoh peer mode is not available
// API level single message hard cap, 512 KiB is only the default in the conservative note.
constexpr size_t kFileChunkSize = 1u * 1024 * 1024;
// 15s: 1MiB transmits about 0.8s, 10x surplus on 10Mbps slow-link road.
constexpr uint64_t kFileChunkTimeoutMs = 15000;
constexpr uint64_t kFileCtrlTimeoutMs = 10000;  // open/close/list control round-trip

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
           (static_cast<uint32_t>(static_cast<unsigned char>(p[3])));
}

// Frame format is the same as blob fraction: [u32be hdrlen][json header][raw bytes]. Here header
// The fields are richer (token/offset/eof) and are therefore not reusable fame_shard_push (that is only id/seq).
std::string frame_file_data(const nlohmann::json& header, const uint8_t* data, size_t len) {
    std::string h = header.dump();
    std::string framed;
    framed.resize(4 + h.size() + len);
    write_u32_be(&framed[0], static_cast<uint32_t>(h.size()));
    std::memcpy(&framed[4], h.data(), h.size());
    if (len > 0) std::memcpy(&framed[4 + h.size()], data, len);
    return framed;
}

bool parse_file_data(std::string_view payload, nlohmann::json& header_out,
                     const uint8_t*& body_out, size_t& body_len_out) {
    if (payload.size() < 4) return false;
    uint32_t h_len = read_u32_be(payload.data());
    if (h_len == 0 || h_len > payload.size() - 4) return false;
    try {
        header_out = nlohmann::json::parse(payload.substr(4, h_len));
    } catch (...) {
        return false;
    }
    body_out = reinterpret_cast<const uint8_t*>(payload.data()) + 4 + h_len;
    body_len_out = payload.size() - 4 - h_len;
    return header_out.is_object();
}

class FileDescriptor {
public:
    explicit FileDescriptor(int fd) : value(fd) {}
    ~FileDescriptor() { if (value >= 0) ::close(value); }
    int value;
};
struct ScopeExit {
    std::function<void()> action;
    ~ScopeExit() { try { action(); } catch (...) {} }
};
class FilePipeline {
public:
    explicit FilePipeline(size_t requested) {
        if (requested <= 1) return;
        size_t active = active_threads_.load();
        while (active + requested <= max_threads_) {
            if (!active_threads_.compare_exchange_weak(active, active + requested)) continue;
            try {
                workers_ = std::make_unique<r2r::core::BoundedExecutor>(requested, requested);
                window_ = requested;
            } catch (...) { active_threads_.fetch_sub(requested); throw; }
            break;
        }
    }
    ~FilePipeline() {
        stop();
        if (window_ > 1) active_threads_.fetch_sub(window_);
    }
    size_t window() const { return window_; }
    template<class F> auto submit(F work) -> std::future<std::invoke_result_t<F>> {
        auto task = std::make_shared<std::packaged_task<std::invoke_result_t<F>()>>(std::move(work));
        auto result = task->get_future();
        if (workers_) {
            if (!workers_->submit([task] { (*task)(); })) throw std::runtime_error("file window unavailable");
        } else (*task)();
        return result;
    }
    void stop() { if (workers_) workers_->stop(); }
private:
    inline static std::atomic<size_t> active_threads_{0};
    static constexpr size_t max_threads_ = 8;
    size_t window_ = 1;
    std::unique_ptr<r2r::core::BoundedExecutor> workers_;
};
size_t negotiated_window(const nlohmann::json& reply, int configured, uint64_t total) {
    const int supported = reply.value("max_window", 1);
    if (supported < 1 || supported > 8) throw std::runtime_error("invalid remote file window");
    return std::max<size_t>(1, std::min<uint64_t>(std::min(configured, supported),
        total / kFileChunkSize + (total % kFileChunkSize != 0)));
}

}  // namespace

// ─ _ _ _ _ _ _ _ - _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _ _               _                    _

void ZenohTransport::reply_file_json(const z::Query& query, const nlohmann::json& value) {
    query.reply(query.get_keyexpr(), encrypt_out(value.dump()));
}

void ZenohTransport::handle_file_open_query(const z::Query& query, const std::string& payload) {
    nlohmann::json r;
    r["success"] = false;
    r["file_protocol"] = 2;
    r["max_window"] = 8;
    try {
        auto j = nlohmann::json::parse(payload);
        std::string path = j.value("path", "");
        std::string mode = j.value("mode", "recv");

        if (!path_resolver_) { r["message"] = "节点未注入路径解析器"; reply_file_json(query, r); return; }
        std::string err;
        std::string resolved = path_resolver_(path, &err);
        if (resolved.empty()) { r["message"] = err; reply_file_json(query, r); return; }

        if (mode == "send") {
            auto res = file_registry_->open_send(resolved);
            r["success"] = res.success;
            r["token"] = res.token;
            r["total_size"] = res.total_size;
            r["message"] = res.message;
        } else {
            bool force = j.value("force", false);
            uint64_t total = j.value("total_size", static_cast<uint64_t>(0));
            std::string sha = j.value("sha256", "");
            auto res = file_registry_->open_recv(resolved, force, total, sha);
            r["success"] = res.success;
            r["token"] = res.token;
            r["resume_offset"] = 0;  // v1, don't stop.
            r["message"] = res.message;
        }
    } catch (const std::exception& e) {
        r["message"] = std::string("file_open 异常: ") + e.what();
    }
    reply_file_json(query, r);
}

void ZenohTransport::handle_file_chunk_query(const z::Query& query, const std::string& payload) {
    nlohmann::json r;
    r["success"] = false;

    nlohmann::json header;
    const uint8_t* body = nullptr;
    size_t body_len = 0;
    if (!parse_file_data(payload, header, body, body_len)) {
        r["message"] = "分块帧解析失败";
        reply_file_json(query, r);
        return;
    }

    if (header.value("size", uint64_t(-1)) != body_len) {
        r["message"] = "file chunk length does not match header";
        reply_file_json(query, r);
        return;
    }
    std::string token = header.value("token", "");
    uint64_t offset = header.value("offset", static_cast<uint64_t>(0));
    auto res = file_registry_->write_chunk(token, offset, body, body_len);
    r["success"] = res.success;
    r["bytes_received"] = res.bytes;
    if (!res.success) r["message"] = res.message;
    reply_file_json(query, r);
}

void ZenohTransport::handle_file_read_query(const z::Query& query, const std::string& payload) {
    std::string token;
    uint64_t offset = 0, length = 0;
    try {
        auto j = nlohmann::json::parse(payload);
        token = j.value("token", "");
        offset = j.value("offset", static_cast<uint64_t>(0));
        length = j.value("length", static_cast<uint64_t>(0));
    } catch (...) {
        nlohmann::json err; err["success"] = false; err["message"] = "file_read 请求解析失败";
        reply_file_json(query, err);
        return;
    }

    std::vector<uint8_t> buf;
    auto res = file_registry_->read_chunk(token, offset, static_cast<size_t>(length), buf);
    if (!res.success) {
        nlohmann::json err; err["success"] = false; err["message"] = res.message;
        reply_file_json(query, err);
        return;
    }

    // The answer is binary frame: header goes JSON, data segment original binary.
    nlohmann::json header;
    header["token"] = token;
    header["offset"] = offset;
    header["size"] = res.bytes;
    header["eof"] = res.eof;
    std::string framed = frame_file_data(header, buf.data(), buf.size());
    query.reply(query.get_keyexpr(), encrypt_out(framed));
}

void ZenohTransport::handle_file_close_query(const z::Query& query, const std::string& payload) {
    nlohmann::json r;
    r["success"] = false;
    try {
        auto j = nlohmann::json::parse(payload);
        std::string token = j.value("token", "");
        std::string peer_sha = j.value("sha256", "");
        auto res = file_registry_->close(token, peer_sha);
        r["success"] = res.success;
        r["sha256"] = res.sha256;
        r["message"] = res.message;
    } catch (const std::exception& e) {
        r["message"] = std::string("file_close 异常: ") + e.what();
    }
    reply_file_json(query, r);
}

void ZenohTransport::handle_list_tree_query(const z::Query& query, const std::string& payload) {
    nlohmann::json r;
    r["success"] = false;
    r["entries"] = nlohmann::json::array();
    try {
        auto j = nlohmann::json::parse(payload);
        std::string path = j.value("path", "");
        if (!path_resolver_) { r["message"] = "节点未注入路径解析器"; reply_file_json(query, r); return; }
        std::string err;
        std::string root = path_resolver_(path.empty() ? "@/" : path, &err);
        if (root.empty()) { r["message"] = err; reply_file_json(query, r); return; }

        std::error_code ec;
        if (!fs::is_directory(root, ec)) { r["message"] = "远端不是目录: " + root; reply_file_json(query, r); return; }

        nlohmann::json entries = nlohmann::json::array();
        fs::path root_p(root);
        // directory_options::none = does not follow the symbol link; again skips the symlink entry
        // (Incl. suspended links), avoid loops and escape from source trees.
        for (auto it = fs::recursive_directory_iterator(
                 root_p, fs::directory_options::none, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            const auto& de = *it;
            if (fs::is_symlink(de.symlink_status(ec))) {
                if (de.is_directory(ec)) it.disable_recursion_pending();
                continue;
            }
            nlohmann::json e;
            e["rel_path"] = fs::relative(de.path(), root_p, ec).generic_string();
            bool is_dir = de.is_directory(ec);
            e["is_dir"] = is_dir;
            e["size"] = is_dir ? 0 : static_cast<uint64_t>(de.file_size(ec));
            entries.push_back(e);
        }
        r["success"] = true;
        r["root"] = root;
        r["entries"] = entries;
    } catch (const std::exception& e) {
        r["message"] = std::string("list_tree 异常: ") + e.what();
    }
    reply_file_json(query, r);
}

// ─------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------.

nlohmann::json ZenohTransport::stream_file_to(const std::string& target_uuid,
                                              const std::string& remote_path, bool force,
                                              const std::string& local_path,
                                              const FileProgressCallback& progress) {
    nlohmann::json out = {{"success", false}};
    const auto started = LinkMetrics::Clock::now();
    FileDescriptor file(::open(local_path.c_str(), O_RDONLY | O_CLOEXEC));
    struct stat info{};
    if (file.value < 0 || ::fstat(file.value, &info) != 0 || !S_ISREG(info.st_mode)) {
        out["message"] = "cannot open regular source file: " + local_path; return out;
    }
    const uint64_t total = static_cast<uint64_t>(info.st_size);
    const std::string base = "r2r/rpc/" + target_uuid;
    std::string reply;
    if (!blocking_get_payload(base + "/__file_open__", nlohmann::json({{"path", remote_path},
        {"mode", "recv"}, {"force", force}, {"total_size", total}, {"sha256", ""}}).dump(), kFileCtrlTimeoutMs, reply)) {
        out["message"] = "remote file open unavailable"; return out;
    }
    const auto opened = nlohmann::json::parse(reply);
    if (!opened.value("success", false)) { out["message"] = opened.value("message", "file open rejected"); return out; }
    std::string token = opened.value("token", "");
    if (token.empty()) { out["message"] = "remote file token missing"; return out; }
    ScopeExit abort{[&] {
        if (!token.empty()) { std::string ignored; blocking_get_payload(base + "/__file_close__",
            nlohmann::json({{"token", token}, {"sha256", "__abort__"}}).dump(), kFileCtrlTimeoutMs, ignored); }
    }};
    FilePipeline pipeline(negotiated_window(opened, network_options_.file_transfer_window, total));
    const size_t window = pipeline.window();
    struct Pending { size_t bytes; std::future<bool> result; };
    std::deque<Pending> pending;
    StreamSha256 hasher;
    uint64_t scheduled = 0, completed = 0;
    bool ok = true;
    std::string error;
    if (progress && !progress(0, total)) { out["message"] = "transfer cancelled"; return out; }
    while (scheduled < total || !pending.empty()) {
        while (scheduled < total && pending.size() < window) {
            const size_t want = static_cast<size_t>(std::min<uint64_t>(kFileChunkSize, total - scheduled));
            std::vector<uint8_t> buffer(want);
            size_t got = 0;
            while (got < want) {
                const auto count = ::pread(file.value, buffer.data() + got, want - got, scheduled + got);
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) { ok = false; error = "source read failed or file truncated"; break; }
                got += count;
            }
            if (!ok) break;
            hasher.update(buffer.data(), got);
            auto frame = frame_file_data(nlohmann::json({{"token", token}, {"offset", scheduled}, {"size", got}}), buffer.data(), got);
            pending.push_back({got, pipeline.submit([this, base, frame = std::move(frame)] {
                return blocking_get(base + "/__file_chunk__", frame, kFileChunkTimeoutMs);
            })});
            scheduled += got;
        }
        if (!ok) break;
        try { ok = pending.front().result.get(); }
        catch (const std::exception& exception) { ok = false; error = exception.what(); }
        if (!ok) { if (error.empty()) error = "file chunk push failed at " + std::to_string(completed); break; }
        completed += pending.front().bytes; pending.pop_front();
        if (progress && !progress(completed, total)) { ok = false; error = "transfer cancelled"; break; }
    }
    pipeline.stop();
    if (!ok) { out["message"] = error; return out; }
    const auto sha = hasher.finalize();
    if (!blocking_get_payload(base + "/__file_close__", nlohmann::json({{"token", token}, {"sha256", sha}}).dump(),
        kFileCtrlTimeoutMs, reply)) { out["message"] = "remote file close unavailable"; return out; }
    token.clear();
    const auto closed = nlohmann::json::parse(reply);
    if (!closed.value("success", false) || closed.value("sha256", "") != sha) {
        out["message"] = closed.value("message", "remote checksum missing or mismatched"); return out;
    }
    record_transfer(target_uuid, total, std::chrono::duration<double>(LinkMetrics::Clock::now() - started).count(), "file_transfer");
    return {{"success", true}, {"message", "file sent"}, {"sha256", sha}, {"bytes", total}, {"window", window}};
}

nlohmann::json ZenohTransport::fetch_file_streaming(const std::string& target_uuid,
                                                    const std::string& remote_path,
                                                    const std::string& local_path, bool force,
                                                    const FileProgressCallback& progress) {
    nlohmann::json out = {{"success", false}};
    const auto started = LinkMetrics::Clock::now();
    std::error_code ec;
    if (fs::exists(local_path, ec) && !force) { out["message"] = "destination exists: " + local_path; return out; }
    const fs::path destination(local_path);
    if (destination.has_parent_path()) fs::create_directories(destination.parent_path(), ec);
    if (ec) { out["message"] = "cannot create destination directory: " + ec.message(); return out; }
    const std::string base = "r2r/rpc/" + target_uuid;
    std::string reply;
    if (!blocking_get_payload(base + "/__file_open__", nlohmann::json({{"path", remote_path}, {"mode", "send"}}).dump(),
        kFileCtrlTimeoutMs, reply)) { out["message"] = "remote file open unavailable"; return out; }
    const auto opened = nlohmann::json::parse(reply);
    if (!opened.value("success", false)) { out["message"] = opened.value("message", "file open rejected"); return out; }
    std::string token = opened.value("token", "");
    if (token.empty()) { out["message"] = "remote file token missing"; return out; }
    ScopeExit abort{[&] {
        if (!token.empty()) { std::string ignored; blocking_get_payload(base + "/__file_close__",
            nlohmann::json({{"token", token}, {"sha256", "__abort__"}}).dump(), kFileCtrlTimeoutMs, ignored); }
    }};
    const uint64_t total = opened.value("total_size", uint64_t{0});
    std::string temporary = local_path + ".r2rtmp.pull.XXXXXX";
    FileDescriptor file(::mkstemp(temporary.data()));
    if (file.value < 0) { out["message"] = "cannot create temporary file"; return out; }
    ScopeExit cleanup{[&] { ::unlink(temporary.c_str()); }};
    FilePipeline pipeline(negotiated_window(opened, network_options_.file_transfer_window, total));
    const size_t window = pipeline.window();
    struct Pending { uint64_t offset; size_t length; std::future<std::string> result; };
    std::deque<Pending> pending;
    StreamSha256 hasher;
    uint64_t scheduled = 0, completed = 0;
    bool ok = true;
    std::string error;
    if (progress && !progress(0, total)) { out["message"] = "transfer cancelled"; return out; }
    while (scheduled < total || !pending.empty()) {
        while (scheduled < total && pending.size() < window) {
            const auto length = static_cast<size_t>(std::min<uint64_t>(kFileChunkSize, total - scheduled));
            auto request = nlohmann::json({{"token", token}, {"offset", scheduled}, {"length", length}}).dump();
            pending.push_back({scheduled, length, pipeline.submit([this, base, request = std::move(request)] {
                std::string frame;
                if (!blocking_get_payload(base + "/__file_read__", request, kFileChunkTimeoutMs, frame))
                    throw std::runtime_error("file chunk pull unavailable");
                return frame;
            })});
            scheduled += length;
        }
        std::string frame;
        try { frame = pending.front().result.get(); }
        catch (const std::exception& exception) { ok = false; error = exception.what(); break; }
        nlohmann::json header;
        const uint8_t* body = nullptr; size_t length = 0;
        const auto& expected = pending.front();
        if (!parse_file_data(frame, header, body, length) || header.value("token", "") != token ||
            header.value("offset", uint64_t(-1)) != expected.offset ||
            header.value("size", uint64_t(-1)) != length || length != expected.length) {
            ok = false; error = "invalid, truncated or misrouted file chunk"; break;
        }
        size_t written = 0;
        while (written < length) {
            const auto count = ::pwrite(file.value, body + written, length - written, expected.offset + written);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { ok = false; error = "destination write failed"; break; }
            written += count;
        }
        if (!ok) break;
        hasher.update(body, length); completed += length; pending.pop_front();
        if (progress && !progress(completed, total)) { ok = false; error = "transfer cancelled"; break; }
    }
    pipeline.stop();
    if (!ok) { out["message"] = error; return out; }
    const auto sha = hasher.finalize();
    if (!blocking_get_payload(base + "/__file_close__", nlohmann::json({{"token", token}, {"sha256", ""}}).dump(),
        kFileCtrlTimeoutMs, reply)) { out["message"] = "remote file close unavailable"; return out; }
    token.clear();
    const auto closed = nlohmann::json::parse(reply);
    if (!closed.value("success", false) || closed.value("sha256", "") != sha) {
        out["message"] = "remote file checksum missing or mismatched"; return out;
    }
    if (::fsync(file.value) != 0) { out["message"] = "destination fsync failed"; return out; }
    if (!commit_file(temporary, local_path, force, error)) { out["message"] = "file commit failed: " + error; return out; }
    record_transfer(target_uuid, total, std::chrono::duration<double>(LinkMetrics::Clock::now() - started).count(), "file_transfer");
    return {{"success", true}, {"message", "file received"}, {"sha256", sha}, {"bytes", completed},
        {"written_path", local_path}, {"window", window}};
}

nlohmann::json ZenohTransport::list_remote_tree(const std::string& target_uuid,
                                                const std::string& remote_path) {
    nlohmann::json out;
    out["success"] = false;
    std::string base = "r2r/rpc/" + target_uuid;
    nlohmann::json req;
    req["path"] = remote_path;
    std::string reply;
    if (!blocking_get_payload(base + "/__list_tree__", req.dump(), kFileCtrlTimeoutMs, reply)) {
        out["message"] = "远端 __list_tree__ 无响应";
        return out;
    }
    try {
        out = nlohmann::json::parse(reply);
    } catch (...) {
        out["success"] = false;
        out["message"] = "list_tree 应答解析失败";
    }
    return out;
}

}  // namespace r2r::transport
