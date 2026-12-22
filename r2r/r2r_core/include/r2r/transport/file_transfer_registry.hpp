#pragma once

#include "r2r/transport/stream_sha256.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace r2r::transport {

/**
 * Current file transfer is registered in process status.
 *
 * The nature of the difference with the general blob channel (BlobStagingArea / BlobOutbox): byte of the file** never**
 * Stay in memory. Only metadata (tens of bytes) + for each entry is an open fd + one increment
 * Sha256 Context (hundreds of bytes). The data in Handler is pread/pwrite directly swallowing disks.
 * So you support an unlimited file size (hundreds of GB). No 512MB capacity wall, only one leakproof.
 * TTL Cleaning (default free 300s) - Halfway transtasks do not permanently occupy fd and temporary files.
 *
 * Two models:
 *   -Recv: This node is the recipient (Push Target / Dropside). Open at <final>.r2rtmp.<token>
 *     and open with O_RDWR; pwrite to offset + Hashi; fsync, when close
 *     More than Hashi, atom rename into the final file.
 *   - Send: This node is the source (pull source / reader). Open the source file with O_RDONLY;
 *     read pread a + incremental Hash; close is at fd and returns to calculated Hash.
 *
 * Order block directly incremental Hash; mess blocks only register offset ranges, fill gaps and read back from page caches
 * Hash in the file order. The maximum number of 64 to be processed, the memory use is independent of the file size.
 * TTL is the last active block operation in which continuous transtask is not recycled because the total time spent exceeds TTL.
 *
 * Thread security: All open methods hold mutex_. handler runs inside Zenoh, so these methods are
 * Do only local IO + status updates and never launch network get.
 */

enum class FileMode { Recv, Send };

struct FileOpenResult {
    bool success = false;
    std::string token;
    uint64_t total_size = 0;   // Size of send mode backfill source
    std::string message;
};

struct FileChunkResult {
    bool success = false;
    uint64_t bytes = 0;        // recv: This writing bytes; send: This reading bytes
    bool eof = false;          // send: Have you reached the end of the document
    std::string message;
};

struct FileCloseResult {
    bool success = false;
    std::string sha256;        // Summary calculated for this end
    std::string message;
};

class FileTransferRegistry {
public:
    explicit FileTransferRegistry(std::string node_uuid, int ttl_ms = 300000,
                                  size_t max_concurrent = 1024);
    ~FileTransferRegistry();

    FileTransferRegistry(const FileTransferRegistry&) = delete;
    FileTransferRegistry& operator=(const FileTransferRegistry&) = delete;

    /**
     * recv mode is open: create temporary files for writing to final_path and take over the pit.
     * final_path must have been analyzed by handler through resolve_remote_path as a safe and absolute path.
     * force=false and final_path already exists fails. expected_sha256 for close matching (empty).
     */
    FileOpenResult open_recv(const std::string& final_path, bool force,
                             uint64_t total_size, const std::string& expected_sha256);

    /// send mode opens: Opens src_path for read-only, backfills total_size.
    FileOpenResult open_send(const std::string& src_path);

    /// recv: Write data to offset, increase Hashi in sequence.
    FileChunkResult write_chunk(const std::string& token, uint64_t offset,
                                const uint8_t* data, size_t len);

    /// Send: from infset read len byte to out, increase Hashi in sequence; eof.
    FileChunkResult read_chunk(const std::string& token, uint64_t offset, size_t len,
                               std::vector<uint8_t>& out);

    /**
     * End of line.
     *  - recv: fsync + close; if peer_sha256 is compared to the end, it's not the end.
     *    If you do not comply, delete the temporary document to report the error; if you meet (or fail to give) the atomic rename becomes the final document.
     *  - send: close fd, return home count for Hashi (to match its local Hashiby).
     * peer_sha256 is empty (send mode ignores it).
     */
    FileCloseResult close(const std::string& token, const std::string& peer_sha256);

    /// Actively suspending and cleaning a transfer (at fd, deleting temporary files, releasing ctx).
    void abort(const std::string& token);

    /// Recovers zombie entries exceeding TTL, returns the number of recycles. open calls automatically.
    /// now can be injected for single propulsion clock; default takes steady_clock::now().
    size_t sweep_expired();
    size_t sweep_expired(std::chrono::steady_clock::time_point now);

    /// Current active transtasks (for testing / diagnostics).
    size_t active_count() const;

private:
    struct Entry {
        FileMode mode;
        std::string final_path;                 // recv: final path to target; send: source path
        std::string tmp_path;                    // recv Special purpose: <final>.r2rtmp.<token>
        int fd = -1;
        uint64_t total_size = 0;
        uint64_t bytes_done = 0;
        bool force = false;
        bool rehash_required = false;
        std::map<uint64_t, uint64_t> pending_hash;
        uint64_t hashed_upto = 0;                // Incremental Hashi to offset
        std::string expected_sha256;             // recv: End-to-end declaration at open (empty)
        std::unique_ptr<StreamSha256> hasher;
        std::chrono::steady_clock::time_point created_at;
    };

    bool hash_chunk(Entry& entry, uint64_t offset, const uint8_t* data, size_t length,
                    std::string& error);

    // Generates token and takes the pit. The caller is locked.
    std::string make_token_locked();
    // Off fd, delete temporary file (recv), remove from Map. Caller is locked.
    void cleanup_locked(std::map<std::string, Entry>::iterator it);

    std::string node_uuid_;
    int ttl_ms_;
    size_t max_concurrent_;
    uint64_t seq_ = 0;

    mutable std::mutex mutex_;
    std::map<std::string, Entry> entries_;
};

} // namespace r2r::transport
