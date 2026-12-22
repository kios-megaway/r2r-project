#include "r2r/transport/file_transfer_registry.hpp"
#include "r2r/transport/file_commit.hpp"
#include <sys/stat.h>

#include <spdlog/spdlog.h>

#include <cerrno>
#include <cstring>
#include <filesystem>

#include <fcntl.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace r2r::transport {

FileTransferRegistry::FileTransferRegistry(std::string node_uuid, int ttl_ms,
                                           size_t max_concurrent)
    : node_uuid_(std::move(node_uuid)), ttl_ms_(ttl_ms), max_concurrent_(max_concurrent) {}

FileTransferRegistry::~FileTransferRegistry() {
    std::lock_guard<std::mutex> lk(mutex_);
    for (auto it = entries_.begin(); it != entries_.end();) {
        auto cur = it++;
        cleanup_locked(cur);
    }
}

std::string FileTransferRegistry::make_token_locked() {
    // node_uuid guarantees not to hit the node; seq_ guarantees not to hit the node at the same time.
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                  std::chrono::steady_clock::now().time_since_epoch())
                  .count();
    return node_uuid_ + "-ft-" + std::to_string(us) + "-" + std::to_string(seq_++);
}

void FileTransferRegistry::cleanup_locked(std::map<std::string, Entry>::iterator it) {
    Entry& e = it->second;
    if (e.fd >= 0) {
        ::close(e.fd);
        e.fd = -1;
    }
    // Only the recv mode has temporary files to delete; the final_path of the send mode is a source file that cannot be touched.
    if (e.mode == FileMode::Recv && !e.tmp_path.empty()) {
        std::error_code ec;
        fs::remove(e.tmp_path, ec);
    }
    entries_.erase(it);
}

FileOpenResult FileTransferRegistry::open_recv(const std::string& final_path, bool force,
                                               uint64_t total_size,
                                               const std::string& expected_sha256) {
    sweep_expired();
    std::lock_guard<std::mutex> lk(mutex_);
    FileOpenResult r;

    if (entries_.size() >= max_concurrent_) {
        r.message = "并发传输数已达上限 (" + std::to_string(max_concurrent_) + ")";
        return r;
    }

    std::error_code ec;
    if (fs::exists(final_path, ec) && !force) {
        r.message = "目标已存在（加 --force 覆盖）: " + final_path;
        return r;
    }

    fs::path fp(final_path);
    if (fp.has_parent_path()) {
        fs::create_directories(fp.parent_path(), ec);
        if (ec) {
            r.message = "无法建目标目录: " + ec.message();
            return r;
        }
    }

    std::string token = make_token_locked();
    std::string tmp = final_path + ".r2rtmp.XXXXXX";
    int fd = ::mkstemp(tmp.data());
    if (fd < 0) {
        r.message = std::string("无法建临时文件: ") + std::strerror(errno);
        return r;
    }

    Entry e;
    e.mode = FileMode::Recv;
    e.force = force;
    e.final_path = final_path;
    e.tmp_path = tmp;
    e.fd = fd;
    e.total_size = total_size;
    e.expected_sha256 = expected_sha256;
    e.hasher = std::make_unique<StreamSha256>();
    e.created_at = std::chrono::steady_clock::now();
    entries_.emplace(token, std::move(e));

    r.success = true;
    r.token = token;
    r.total_size = total_size;
    r.message = "ready";
    return r;
}

FileOpenResult FileTransferRegistry::open_send(const std::string& src_path) {
    sweep_expired();
    std::lock_guard<std::mutex> lk(mutex_);
    FileOpenResult r;

    if (entries_.size() >= max_concurrent_) {
        r.message = "并发传输数已达上限 (" + std::to_string(max_concurrent_) + ")";
        return r;
    }

    std::error_code ec;
    if (!fs::exists(src_path, ec) || fs::is_directory(src_path, ec)) {
        r.message = "源文件不存在或是目录: " + src_path;
        return r;
    }
    uint64_t sz = static_cast<uint64_t>(fs::file_size(src_path, ec));
    if (ec) {
        r.message = "无法取文件大小: " + ec.message();
        return r;
    }

    int fd = ::open(src_path.c_str(), O_RDONLY);
    if (fd < 0) {
        r.message = std::string("无法打开源文件: ") + std::strerror(errno);
        return r;
    }

    std::string token = make_token_locked();
    Entry e;
    e.mode = FileMode::Send;
    e.final_path = src_path;
    e.fd = fd;
    e.total_size = sz;
    e.hasher = std::make_unique<StreamSha256>();
    e.created_at = std::chrono::steady_clock::now();
    entries_.emplace(token, std::move(e));

    r.success = true;
    r.token = token;
    r.total_size = sz;
    r.message = "ready";
    return r;
}

bool FileTransferRegistry::hash_chunk(Entry& entry, uint64_t offset,
                                     const uint8_t* data, size_t length, std::string& error) {
    const uint64_t end = offset + length;
    if (offset <= entry.hashed_upto && end > entry.hashed_upto) {
        const auto skip = static_cast<size_t>(entry.hashed_upto - offset);
        entry.hasher->update(data + skip, length - skip);
        entry.hashed_upto = end;
    } else if (offset > entry.hashed_upto && length) {
        if (!entry.pending_hash.count(offset) && entry.pending_hash.size() >= 64) {
            error = "too many out-of-order file ranges";
            return false;
        }
        entry.pending_hash[offset] = std::max(entry.pending_hash[offset], end);
    }
    while (!entry.pending_hash.empty() && entry.pending_hash.begin()->first <= entry.hashed_upto) {
        const auto until = entry.pending_hash.begin()->second;
        entry.pending_hash.erase(entry.pending_hash.begin());
        uint8_t buffer[64 * 1024];
        while (entry.hashed_upto < until) {
            const auto want = static_cast<size_t>(std::min<uint64_t>(sizeof(buffer), until - entry.hashed_upto));
            const auto got = ::pread(entry.fd, buffer, want, entry.hashed_upto);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) { error = "cannot hash completed file range"; return false; }
            entry.hasher->update(buffer, static_cast<size_t>(got));
            entry.hashed_upto += got;
        }
    }
    return true;
}

FileChunkResult FileTransferRegistry::write_chunk(const std::string& token, uint64_t offset,
                                                  const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lk(mutex_);
    FileChunkResult r;

    auto it = entries_.find(token);
    if (it == entries_.end()) { r.message = "未知 token: " + token; return r; }
    Entry& e = it->second;
    if (e.mode != FileMode::Recv) { r.message = "token 非 recv 模式"; return r; }

    if (len > 1024 * 1024 || offset > e.total_size || len > e.total_size - offset) {
        r.message = "file chunk outside declared size or exceeds 1 MiB";
        return r;
    }
    if (offset < e.hashed_upto && len) e.rehash_required = true;

    // pwrite is written by offset, and the unsequenced / re-trying is in the right place; short-text loops are completed.
    size_t written = 0;
    while (written < len) {
        ssize_t n = ::pwrite(e.fd, data + written, len - written, offset + written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            r.message = std::string("pwrite 失败: ") + std::strerror(errno);
            return r;
        }
        written += static_cast<size_t>(n);
    }

    if (!hash_chunk(e, offset, data, len, r.message)) return r;
    e.created_at = std::chrono::steady_clock::now();
    if (offset + len > e.bytes_done) e.bytes_done = offset + len;

    r.success = true;
    r.bytes = len;
    return r;
}

FileChunkResult FileTransferRegistry::read_chunk(const std::string& token, uint64_t offset,
                                                 size_t len, std::vector<uint8_t>& out) {
    std::lock_guard<std::mutex> lk(mutex_);
    FileChunkResult r;

    auto it = entries_.find(token);
    if (it == entries_.end()) { r.message = "未知 token: " + token; return r; }
    Entry& e = it->second;
    if (e.mode != FileMode::Send) { r.message = "token 非 send 模式"; return r; }

    if (len > 1024 * 1024 || offset > e.total_size) {
        r.message = "file read outside declared size or exceeds 1 MiB";
        return r;
    }
    len = static_cast<size_t>(std::min<uint64_t>(len, e.total_size - offset));
    out.resize(len);
    size_t got = 0;
    while (got < len) {
        ssize_t n = ::pread(e.fd, out.data() + got, len - got, offset + got);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            r.message = std::string("pread 失败: ") + std::strerror(errno);
            return r;
        }
        if (n == 0) break;  // To End of File
        got += static_cast<size_t>(n);
    }
    out.resize(got);

    if (!hash_chunk(e, offset, out.data(), got, r.message)) return r;
    e.created_at = std::chrono::steady_clock::now();
    if (offset + got > e.bytes_done) e.bytes_done = offset + got;

    r.success = true;
    r.bytes = got;
    r.eof = (offset + got >= e.total_size);
    return r;
}

FileCloseResult FileTransferRegistry::close(const std::string& token,
                                            const std::string& peer_sha256) {
    std::lock_guard<std::mutex> lk(mutex_);
    FileCloseResult r;

    auto it = entries_.find(token);
    if (it == entries_.end()) { r.message = "未知 token: " + token; return r; }
    Entry& e = it->second;

    if (peer_sha256 == "__abort__") {
        cleanup_locked(it); r.message = "transfer aborted"; return r;
    }
    if (e.hashed_upto != e.total_size) {
        cleanup_locked(it); r.message = "incomplete file transfer"; return r;
    }
    std::string replacement_hash;
    if (e.rehash_required) {
        StreamSha256 full_hash;
        uint64_t offset = 0;
        uint8_t buffer[64 * 1024];
        while (offset < e.total_size) {
            const auto want = static_cast<size_t>(std::min<uint64_t>(sizeof(buffer), e.total_size - offset));
            const auto got = ::pread(e.fd, buffer, want, offset);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) { cleanup_locked(it); r.message = "cannot verify modified file"; return r; }
            full_hash.update(buffer, static_cast<size_t>(got)); offset += got;
        }
        replacement_hash = full_hash.finalize();
    }
    std::string local_hash = e.hasher ? e.hasher->finalize() : "";
    if (!replacement_hash.empty()) local_hash = replacement_hash;
    r.sha256 = local_hash;

    if (e.mode == FileMode::Send) {
        // Source: Turn off fd, return the HASHYLA equation at this end. No source file.
        if (e.fd >= 0) { ::close(e.fd); e.fd = -1; }
        entries_.erase(it);
        r.success = true;
        r.message = "sent";
        return r;
    }

    // recv Mode: fsync + close, Bi-Hashi, Atom rename.
    if (e.fd >= 0) {
        if (::fsync(e.fd) != 0) {
            cleanup_locked(it); r.message = "file fsync failed"; return r;
        }
        ::close(e.fd);
        e.fd = -1;
    }

    // If the pair is given to the desired Hashi (declared at open or carried at close), the matching is made; the temporary file is deleted if it does not match.
    std::string expect = !peer_sha256.empty() ? peer_sha256 : e.expected_sha256;
    if (!expect.empty() && expect != local_hash) {
        std::error_code ec;
        fs::remove(e.tmp_path, ec);
        entries_.erase(it);
        r.message = "sha256 不符：期望 " + expect + " 实得 " + local_hash;
        return r;
    }

    std::string commit_error;
    if (!commit_file(e.tmp_path, e.final_path, e.force, commit_error)) {
        cleanup_locked(it); r.message = "file commit failed: " + commit_error; return r;
    }

    entries_.erase(it);
    r.success = true;
    r.message = "received";
    return r;
}

void FileTransferRegistry::abort(const std::string& token) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = entries_.find(token);
    if (it != entries_.end()) {
        spdlog::warn("[FileTransfer] 中止传输 token={} path={}", token, it->second.final_path);
        cleanup_locked(it);
    }
}

size_t FileTransferRegistry::sweep_expired() {
    return sweep_expired(std::chrono::steady_clock::now());
}

size_t FileTransferRegistry::sweep_expired(std::chrono::steady_clock::time_point now) {
    std::lock_guard<std::mutex> lk(mutex_);
    size_t n = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
                       now - it->second.created_at)
                       .count();
        if (age >= ttl_ms_) {
            spdlog::warn("[FileTransfer] 回收超时传输 token={} path={} ({}ms)",
                         it->first, it->second.final_path, age);
            auto cur = it++;
            cleanup_locked(cur);
            ++n;
        } else {
            ++it;
        }
    }
    return n;
}

size_t FileTransferRegistry::active_count() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return entries_.size();
}

} // namespace r2r::transport
