#include "r2r/core/worker_pipe_codec.hpp"

#include <spdlog/spdlog.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <unistd.h>
#include <poll.h>
#include <algorithm>

namespace r2r::core {

namespace {

// The length pre-suffix type is written on a large end. This pipe is identical to the process itself, and the byte sequence does not differ.
// But keeping the same deal with the blob frame across the node avoids "this is the host sequence, that's the network sequence."
// The difference that you can't remember -- you don't have to check first to know which part you're looking at.
void write_u32_be(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

uint32_t read_u32_be(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void write_u64_be(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (56 - 8 * i)) & 0xFF);
    }
}

uint64_t read_u64_be(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | static_cast<uint64_t>(p[i]);
    }
    return v;
}

void set_err(std::string* out, const std::string& msg) {
    if (out) *out = msg;
}

nlohmann::json blob_meta_to_json(const r2r::Blob& b) {
    nlohmann::json j;
    j["name"] = b.name;
    j["mime"] = b.mime_type;
    j["shape"] = b.shape;
    j["ts"] = b.timestamp_us;
    j["port"] = b.source_port;  // Producer output port name for blob route.
    return j;
}

void blob_meta_from_json(const nlohmann::json& j, r2r::Blob& b) {
    b.name = j.value("name", "");
    b.mime_type = j.value("mime", "");
    b.timestamp_us = j.value("ts", static_cast<int64_t>(0));
    b.source_port = j.value("port", "");  // Missing field = empty, compatible frame
    b.shape.clear();
    if (j.contains("shape") && j["shape"].is_array()) {
        for (const auto& s : j["shape"]) {
            if (s.is_number_integer()) b.shape.push_back(s.get<int64_t>());
        }
    }
}

}  // namespace

void ignore_sigpipe() {
    // SIGPIPE ignores each process only once; fork's subprocesses inherit this setting.
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return;

    if (::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        spdlog::warn("[PipeCodec] 设置 SIGPIPE=SIG_IGN 失败: {}", strerror(errno));
        return;
    }
    spdlog::debug("[PipeCodec] SIGPIPE 已设为 SIG_IGN");
}

bool write_all(int fd, const void* data, size_t len, std::string* errmsg, const std::function<bool()>& cancelled) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t done = 0;
    while (done < len) {
        if (cancelled) {
            for (;;) {
                if (cancelled()) { set_err(errmsg, "cancelled"); return false; }
                pollfd pfd{fd, POLLOUT, 0};
                int rc = ::poll(&pfd, 1, 50);
                if (rc > 0) break;
                if (rc < 0 && errno != EINTR) { set_err(errmsg, "poll failed"); return false; }
            }
        }
        ssize_t n = ::write(fd, p + done, cancelled ? std::min<size_t>(4096, len - done) : len - done);
        if (n > 0) {
            done += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;  // The signal's broken. Try again, not as a failure.
        // n == 0 should not be able to block fd; treat errors by failure and avoid a loop of death
        set_err(errmsg, n == 0 ? "write returned 0" : std::string("write: ") + strerror(errno));
        return false;
    }
    return true;
}

bool read_exact(int fd, void* data, size_t len, std::string* errmsg, const std::function<bool()>& cancelled) {
    uint8_t* p = static_cast<uint8_t*>(data);
    size_t done = 0;
    while (done < len) {
        if (cancelled) {
            for (;;) {
                if (cancelled()) { set_err(errmsg, "cancelled"); return false; }
                pollfd pfd{fd, POLLIN, 0};
                int rc = ::poll(&pfd, 1, 50);
                if (rc > 0) break;
                if (rc < 0 && errno != EINTR) { set_err(errmsg, "poll failed"); return false; }
            }
        }
        ssize_t n = ::read(fd, p + done, len - done);
        if (n > 0) {
            done += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) {
            // Close the end. EOF is clean when none of the bytes is read;
            // It's a real mistake to read half of it to say that the opposite end is dead -- the caller relies on this distinction.
            set_err(errmsg, done == 0 ? "EOF" : "EOF mid-frame");
            return false;
        }
        if (errno == EINTR) continue;
        set_err(errmsg, std::string("read: ") + strerror(errno));
        return false;
    }
    return true;
}

bool write_pipe_message(int fd, const WorkerPipeMessage& msg, std::string* errmsg, const std::function<bool()>& cancelled) {
    std::string header = msg.header.dump();
    if (header.size() > kMaxPipeHeaderBytes) {
        set_err(errmsg, "header too large: " + std::to_string(header.size()));
        return false;
    }
    if (msg.blobs.size() > kMaxPipeBlobCount) {
        set_err(errmsg, "too many blobs: " + std::to_string(msg.blobs.size()));
        return false;
    }

    uint64_t total_blob_bytes = 0;
    for (const auto& b : msg.blobs) total_blob_bytes += b.data.size();
    if (total_blob_bytes > kMaxPipeBlobBytes) {
        set_err(errmsg, "blob payload too large: " + std::to_string(total_blob_bytes));
        return false;
    }

    // Fixed foreman: Magic Number + Head + blob Number
    uint8_t prelude[12];
    write_u32_be(prelude, kWorkerPipeMagic);
    write_u32_be(prelude + 4, static_cast<uint32_t>(header.size()));
    write_u32_be(prelude + 8, static_cast<uint32_t>(msg.blobs.size()));
    if (!write_all(fd, prelude, sizeof(prelude), errmsg, cancelled)) return false;
    if (!write_all(fd, header.data(), header.size(), errmsg, cancelled)) return false;

    // Each blob: metadata JSON + raw data segment.
    // Metadata is separated from header in order not to occupy header's keyname -
    // header is a caller and one key in the coder will crash into the business field sooner or later.
    for (const auto& b : msg.blobs) {
        std::string meta = blob_meta_to_json(b).dump();
        if (meta.size() > kMaxPipeHeaderBytes) {
            set_err(errmsg, "blob meta too large");
            return false;
        }
        uint8_t seg[12];
        write_u32_be(seg, static_cast<uint32_t>(meta.size()));
        write_u64_be(seg + 4, static_cast<uint64_t>(b.data.size()));
        if (!write_all(fd, seg, sizeof(seg), errmsg, cancelled)) return false;
        if (!write_all(fd, meta.data(), meta.size(), errmsg, cancelled)) return false;
        // Data fields write as they are, do not do base64 -- that's why you changed the pure JSON frame.
        if (!b.data.empty() && !write_all(fd, b.data.data(), b.data.size(), errmsg, cancelled)) return false;
    }

    return true;
}

bool read_pipe_message(int fd, WorkerPipeMessage& out, std::string* errmsg, const std::function<bool()>& cancelled) {
    out.header = nlohmann::json::object();
    out.blobs.clear();

    uint8_t prelude[12];
    if (!read_exact(fd, prelude, sizeof(prelude), errmsg, cancelled)) return false;

    uint32_t magic = read_u32_be(prelude);
    if (magic != kWorkerPipeMagic) {
        // The magic number does not match the indicator stream. Continue to assign buffers to the following length fields.
        // A randomly large length, so it immediately fails here.
        set_err(errmsg, "bad frame magic: " + std::to_string(magic));
        return false;
    }

    uint32_t header_len = read_u32_be(prelude + 4);
    uint32_t blob_count = read_u32_be(prelude + 8);
    if (header_len == 0 || header_len > kMaxPipeHeaderBytes) {
        set_err(errmsg, "invalid header length: " + std::to_string(header_len));
        return false;
    }
    if (blob_count > kMaxPipeBlobCount) {
        set_err(errmsg, "invalid blob count: " + std::to_string(blob_count));
        return false;
    }

    std::string header(header_len, '\0');
    if (!read_exact(fd, &header[0], header_len, errmsg, cancelled)) return false;
    try {
        out.header = nlohmann::json::parse(header);
    } catch (const std::exception& e) {
        set_err(errmsg, std::string("header parse: ") + e.what());
        return false;
    }

    uint64_t running_total = 0;
    out.blobs.reserve(blob_count);
    for (uint32_t i = 0; i < blob_count; ++i) {
        uint8_t seg[12];
        if (!read_exact(fd, seg, sizeof(seg), errmsg, cancelled)) return false;
        uint32_t meta_len = read_u32_be(seg);
        uint64_t data_len = read_u64_be(seg + 4);

        if (meta_len == 0 || meta_len > kMaxPipeHeaderBytes) {
            set_err(errmsg, "invalid blob meta length: " + std::to_string(meta_len));
            return false;
        }
        // The cumulative upper limit is not the single upper limit: a single one will allow 100 MB each of the 4096 pieces to pass.
        // It must be checked before resize, otherwise the damaged length field will eat up the memory directly.
        running_total += data_len;
        if (data_len > kMaxPipeBlobBytes || running_total > kMaxPipeBlobBytes) {
            set_err(errmsg, "blob payload too large: " + std::to_string(running_total));
            return false;
        }

        std::string meta(meta_len, '\0');
        if (!read_exact(fd, &meta[0], meta_len, errmsg, cancelled)) return false;

        r2r::Blob b;
        try {
            blob_meta_from_json(nlohmann::json::parse(meta), b);
        } catch (const std::exception& e) {
            set_err(errmsg, std::string("blob meta parse: ") + e.what());
            return false;
        }

        b.data.resize(static_cast<size_t>(data_len));
        if (data_len > 0 && !read_exact(fd, b.data.data(), b.data.size(), errmsg, cancelled)) return false;
        out.blobs.push_back(std::move(b));
    }

    return true;
}

}  // namespace r2r::core
