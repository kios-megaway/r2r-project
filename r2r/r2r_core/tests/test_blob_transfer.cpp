// Blob cell testing for transfer across nodes
//
// The focus is on areas that are not immediately or only exposed to specific data when there is a mistake:
//   1. Snippet frame - payload contains '\0', pre-suffix bytes, damage to the upper border verification entered
//   The failure path of 2. reorganization - missing pieces, length mismatches must fail and missing data cannot be handed over
//   The life cycle of the 3. temporary storage area -- TTL and capacity caps -- is the only line of defence when the "reverse collapses"
//   Envelope compatibility - no blob time line format must be consistent word for word before change
//
// The transfer layer only handles bytes, and these logics are all in blob_transfer, so you can leave the Zenoh test.

#include "catch.hpp"

#include "r2r/transport/blob_transfer.hpp"

#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace r2r::transport;

namespace {

r2r::Blob make_blob(size_t size, uint8_t seed = 0) {
    r2r::Blob b;
    b.name = "test_blob";
    b.mime_type = "application/octet-stream";
    b.shape = {static_cast<int64_t>(size)};
    b.timestamp_us = 1234567890;
    b.source_port = "frames";  // blob by port route: Large blob fraction path also needs to be confirmed source_port
    b.data.resize(size);
    for (size_t i = 0; i < size; ++i) {
        b.data[i] = static_cast<uint8_t>((i * 31 + seed) & 0xFF);
    }
    return b;
}

/// Push all the blob pieces into the holding area and simulate a successful transfer.
void push_all(BlobStagingArea& area, const r2r::Blob& blob, const BlobMeta& meta) {
    for (size_t seq = 0; seq < meta.shard_count; ++seq) {
        std::vector<uint8_t> shard;
        REQUIRE(slice_shard(blob, seq, shard));
        REQUIRE(area.put_shard(meta.id, seq, shard));
    }
}

}  // namespace

// =============================================================================
// Metadata & Quantum
// =============================================================================

TEST_CASE("元数据记录分片数并向上取整", "[blob]") {
    // It's exactly three boundaries: full division, one byte, empty blob.
    REQUIRE(make_blob_meta(make_blob(kBlobShardSize), "id").shard_count == 1);
    REQUIRE(make_blob_meta(make_blob(kBlobShardSize + 1), "id").shard_count == 2);
    REQUIRE(make_blob_meta(make_blob(kBlobShardSize * 3), "id").shard_count == 3);
    REQUIRE(make_blob_meta(make_blob(1), "id").shard_count == 1);

    // shard_count for empty blob is 0: empty data obtained directly during reorganization without special branching
    auto empty = make_blob_meta(make_blob(0), "id");
    REQUIRE(empty.shard_count == 0);
    REQUIRE(empty.total_size == 0);
}

TEST_CASE("元数据经 JSON 往返后保持一致", "[blob]") {
    auto blob = make_blob(kBlobShardSize * 2 + 77);
    auto meta = make_blob_meta(blob, "node-a-42");

    auto restored = BlobMeta::from_json(meta.to_json());
    REQUIRE(restored.id == meta.id);
    REQUIRE(restored.name == meta.name);
    REQUIRE(restored.mime_type == meta.mime_type);
    REQUIRE(restored.shape == meta.shape);
    REQUIRE(restored.timestamp_us == meta.timestamp_us);
    REQUIRE(restored.total_size == meta.total_size);
    REQUIRE(restored.shard_count == meta.shard_count);
    REQUIRE(restored.shard_size == meta.shard_size);
    REQUIRE(restored.source_port == meta.source_port);
}

TEST_CASE("shard_size 缺失时回落到本地常量而非 0", "[blob]") {
    // 0 will allow all the deviations in the reorganization to collapse to the same position.
    nlohmann::json j;
    j["id"] = "x";
    j["shard_size"] = 0;
    REQUIRE(BlobMeta::from_json(j).shard_size == kBlobShardSize);

    nlohmann::json j2;
    j2["id"] = "y";
    REQUIRE(BlobMeta::from_json(j2).shard_size == kBlobShardSize);
}

TEST_CASE("切分覆盖全部数据且末片可短", "[blob]") {
    auto blob = make_blob(kBlobShardSize * 2 + 100);
    auto meta = make_blob_meta(blob, "id");

    std::vector<uint8_t> rebuilt;
    for (size_t seq = 0; seq < meta.shard_count; ++seq) {
        std::vector<uint8_t> shard;
        REQUIRE(slice_shard(blob, seq, shard));
        // The first two are full. The last one is only 100 bytes.
        if (seq < 2) {
            REQUIRE(shard.size() == kBlobShardSize);
        } else {
            REQUIRE(shard.size() == 100);
        }
        rebuilt.insert(rebuilt.end(), shard.begin(), shard.end());
    }
    REQUIRE(rebuilt == blob.data);

    // The cross-border fragments must fail. They can't go back to empty space.
    std::vector<uint8_t> oob;
    REQUIRE_FALSE(slice_shard(blob, meta.shard_count, oob));
}

// =============================================================================
// Snippet load frame
// =============================================================================

TEST_CASE("分片载荷往返保留任意字节", "[blob]") {
    // Data with '0 ': C-stringing is cut here
    std::vector<uint8_t> data = {'a', 0, 'b', 0, 0, 0xFF, 0x7F, 'z'};
    auto framed = frame_shard_push("blob-1", 7, data.data(), data.size());

    std::string id;
    size_t seq = 0;
    std::vector<uint8_t> out;
    REQUIRE(parse_shard_push(framed, id, seq, out));
    REQUIRE(id == "blob-1");
    REQUIRE(seq == 7);
    REQUIRE(out == data);
}

TEST_CASE("空数据分片可框定与解析", "[blob]") {
    auto framed = frame_shard_push("blob-empty", 0, nullptr, 0);
    std::string id;
    size_t seq = 0;
    std::vector<uint8_t> out;
    REQUIRE(parse_shard_push(framed, id, seq, out));
    REQUIRE(id == "blob-empty");
    REQUIRE(out.empty());
}

TEST_CASE("损坏的分片载荷被拒绝而非越界读", "[blob]") {
    // The length prefix comes from the network and cross-recognizes the memory if the damage is not verified at the upper level
    std::string too_short = "abc";
    std::string id;
    size_t seq = 0;
    std::vector<uint8_t> out;
    REQUIRE_FALSE(parse_shard_push(too_short, id, seq, out));

    // header_len claims to be much longer than actual
    std::string bad_len;
    bad_len.resize(8);
    bad_len[0] = 0x7F; bad_len[1] = 0xFF; bad_len[2] = 0xFF; bad_len[3] = 0xFF;
    REQUIRE_FALSE(parse_shard_push(bad_len, id, seq, out));

    // header_len for 0
    std::string zero_len(8, '\0');
    REQUIRE_FALSE(parse_shard_push(zero_len, id, seq, out));

    // header is not legal, JSON.
    std::string bad_json;
    bad_json.resize(4 + 5);
    bad_json[0] = 0; bad_json[1] = 0; bad_json[2] = 0; bad_json[3] = 5;
    std::memcpy(&bad_json[4], "{{{{{", 5);
    REQUIRE_FALSE(parse_shard_push(bad_json, id, seq, out));

    // header is legal, JSON, but id is missing.
    auto no_id = frame_shard_push("", 0, nullptr, 0);
    REQUIRE_FALSE(parse_shard_push(no_id, id, seq, out));
}

TEST_CASE("长度前缀为大端，不随本机字节序变化", "[blob]") {
    // Directly memcpy, a uint32_t will write this byte into the online format.
    // The length of astrometric numbers can be read between isomer nodes.
    auto framed = frame_shard_push("x", 0, nullptr, 0);
    uint32_t h_len = (static_cast<uint32_t>(static_cast<unsigned char>(framed[0])) << 24) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(framed[1])) << 16) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(framed[2])) << 8) |
                     static_cast<uint32_t>(static_cast<unsigned char>(framed[3]));
    REQUIRE(h_len == framed.size() - 4);
    // The head is short, so the big end means the first two bytes must be zero.
    REQUIRE(framed[0] == 0);
    REQUIRE(framed[1] == 0);
}

// =============================================================================
// Retention area: reorganization
// =============================================================================

TEST_CASE("多片 blob 可完整重组", "[blob]") {
    BlobStagingArea area;
    auto blob = make_blob(kBlobShardSize * 2 + 333, 7);
    auto meta = make_blob_meta(blob, "b1");

    push_all(area, blob, meta);
    REQUIRE(area.blob_count() == 1);

    r2r::Blob out;
    REQUIRE(area.assemble(meta, out));
    REQUIRE(out.data == blob.data);
    REQUIRE(out.name == blob.name);
    REQUIRE(out.mime_type == blob.mime_type);
    REQUIRE(out.shape == blob.shape);
    REQUIRE(out.timestamp_us == blob.timestamp_us);

    // Released immediately after reorganization: otherwise the reserve will grow with unlimited number of sessions
    REQUIRE(area.blob_count() == 0);
    REQUIRE(area.total_bytes() == 0);
}

TEST_CASE("分片乱序到达仍能正确重组", "[blob]") {
    // The network doesn't guarantee the order of arrival.
    BlobStagingArea area;
    auto blob = make_blob(kBlobShardSize * 3 + 10);
    auto meta = make_blob_meta(blob, "b2");

    std::vector<size_t> order = {3, 0, 2, 1};
    for (size_t seq : order) {
        std::vector<uint8_t> shard;
        REQUIRE(slice_shard(blob, seq, shard));
        REQUIRE(area.put_shard(meta.id, seq, shard));
    }

    r2r::Blob out;
    REQUIRE(area.assemble(meta, out));
    REQUIRE(out.data == blob.data);
}

TEST_CASE("空 blob 无需任何分片即可重组", "[blob]") {
    BlobStagingArea area;
    auto blob = make_blob(0);
    auto meta = make_blob_meta(blob, "b-empty");

    r2r::Blob out;
    REQUIRE(area.assemble(meta, out));
    REQUIRE(out.data.empty());
    REQUIRE(out.name == blob.name);
}

TEST_CASE("缺分片时重组失败且不返回残缺数据", "[blob]") {
    // A missing piece is not available, and without "partial success" the missing data is more difficult to trace in the primitive.
    BlobStagingArea area;
    auto blob = make_blob(kBlobShardSize * 3);
    auto meta = make_blob_meta(blob, "b3");

    for (size_t seq : {size_t{0}, size_t{2}}) {  // Intentionally skipped seq 1
        std::vector<uint8_t> shard;
        REQUIRE(slice_shard(blob, seq, shard));
        REQUIRE(area.put_shard(meta.id, seq, shard));
    }

    r2r::Blob out;
    std::string err;
    REQUIRE_FALSE(area.assemble(meta, out, &err));
    REQUIRE(out.data.empty());
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("暂存区完全没有该 blob 时重组失败", "[blob]") {
    BlobStagingArea area;
    auto meta = make_blob_meta(make_blob(1024), "never-pushed");

    r2r::Blob out;
    std::string err;
    REQUIRE_FALSE(area.assemble(meta, out, &err));
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("总长与元数据不符时重组失败", "[blob]") {
    // This is where there's a difference between the two ends of the interpretation of the cut method (e.g. shard_size is different).
    // If passed silently, the misplaced data will be given to the primitive.
    BlobStagingArea area;
    auto blob = make_blob(1000);
    auto meta = make_blob_meta(blob, "b4");
    push_all(area, blob, meta);

    // You're lying to the chief.
    meta.total_size = 2000;

    r2r::Blob out;
    std::string err;
    REQUIRE_FALSE(area.assemble(meta, out, &err));
    REQUIRE(out.data.empty());
}

TEST_CASE("批量重组任一失败则整批失败", "[blob]") {
    // The caller's access to the blob must match the metadata, and one less will be marked for error.
    BlobStagingArea area;
    auto b1 = make_blob(500, 1);
    auto b2 = make_blob(500, 2);
    auto m1 = make_blob_meta(b1, "ok");
    auto m2 = make_blob_meta(b2, "missing");

    push_all(area, b1, m1);  // Just the first one.

    std::vector<r2r::Blob> out;
    std::string err;
    REQUIRE_FALSE(area.assemble_all({m1, m2}, out, &err));
    REQUIRE(out.empty());
}

TEST_CASE("批量重组全部成功时顺序与元数据一致", "[blob]") {
    BlobStagingArea area;
    auto b1 = make_blob(300, 1);
    auto b2 = make_blob(700, 2);
    auto m1 = make_blob_meta(b1, "first");
    auto m2 = make_blob_meta(b2, "second");
    push_all(area, b1, m1);
    push_all(area, b2, m2);

    std::vector<r2r::Blob> out;
    REQUIRE(area.assemble_all({m1, m2}, out));
    REQUIRE(out.size() == 2);
    REQUIRE(out[0].data == b1.data);
    REQUIRE(out[1].data == b2.data);
}

// =============================================================================
// Suspended area: Life cycle (the only line of defence when the end collapses)
// =============================================================================

TEST_CASE("超出容量上限时拒收而非静默丢弃", "[blob]") {
    // The silence would expose the failure to an unrelated reorganization.
    BlobStagingArea area(60000, 1000);  // Maximum 1000 bytes

    std::vector<uint8_t> chunk(600, 'x');
    REQUIRE(area.put_shard("b", 0, chunk));

    std::string err;
    REQUIRE_FALSE(area.put_shard("b", 1, chunk, &err));
    REQUIRE_FALSE(err.empty());
    REQUIRE(area.total_bytes() == 600);
}

TEST_CASE("TTL 到期的分片被回收", "[blob]") {
    // The sender could have dropped half, or then RPC would never come.
    BlobStagingArea area(50, 1024 * 1024);  // TTL 50ms

    std::vector<uint8_t> chunk(100, 'y');
    REQUIRE(area.put_shard("stale", 0, chunk));
    REQUIRE(area.blob_count() == 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    REQUIRE(area.sweep_expired() == 1);
    REQUIRE(area.blob_count() == 0);
    REQUIRE(area.total_bytes() == 0);
}

TEST_CASE("回收超时条目后可继续接收新分片", "[blob]") {
    // Otherwise, an old collection of data will make any subsequent push permanently rejected.
    BlobStagingArea area(50, 1000);

    std::vector<uint8_t> chunk(800, 'z');
    REQUIRE(area.put_shard("old", 0, chunk));

    std::this_thread::sleep_for(std::chrono::milliseconds(120));

    // put_shard will be the first sweep, so this should work.
    REQUIRE(area.put_shard("new", 0, chunk));
    REQUIRE(area.blob_count() == 1);
    REQUIRE(area.total_bytes() == 800);
}

TEST_CASE("重复推送同一分片不重复计费", "[blob]") {
    // Sender doubles when retrying; byte counts are too high and ultimately misreported beyond the limit
    BlobStagingArea area;
    std::vector<uint8_t> chunk(400, 'r');

    REQUIRE(area.put_shard("b", 0, chunk));
    REQUIRE(area.total_bytes() == 400);
    REQUIRE(area.put_shard("b", 0, chunk));
    REQUIRE(area.total_bytes() == 400);
}

TEST_CASE("discard 释放分片与字节计数", "[blob]") {
    BlobStagingArea area;
    std::vector<uint8_t> chunk(250, 'd');
    REQUIRE(area.put_shard("b", 0, chunk));

    REQUIRE(area.discard("b"));
    REQUIRE(area.blob_count() == 0);
    REQUIRE(area.total_bytes() == 0);
    REQUIRE_FALSE(area.discard("b"));  // Repeat, discard is secure.
}

TEST_CASE("TTL 为 0 时不回收", "[blob]") {
    BlobStagingArea area(0, 1024 * 1024);
    std::vector<uint8_t> chunk(100, 'k');
    REQUIRE(area.put_shard("keep", 0, chunk));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(area.sweep_expired() == 0);
    REQUIRE(area.blob_count() == 1);
}

// =============================================================================
// RPC Envelope
// =============================================================================

TEST_CASE("无 blob 时不包信封，线上格式逐字不变", "[blob]") {
    // This ensures that the behaviour of the old nodes remains unchanged and allows the recipient to determine directly the existence of a blob.
    std::string params = R"({"target":"kitchen","speed":1.5})";
    REQUIRE(wrap_rpc_envelope(params, {}, "node-a") == params);
}

TEST_CASE("信封往返保留 params 原文与元数据", "[blob]") {
    // params has to leave it as it is: resolution re-sequencing throws the key sequence and the number format
    std::string params = R"({"z":1,"a":2,"f":1.50})";
    auto meta = make_blob_meta(make_blob(2048), "node-a-1");

    auto payload = wrap_rpc_envelope(params, {meta}, "node-a");

    std::string params_out, sender;
    std::vector<BlobMeta> metas;
    REQUIRE(unwrap_rpc_envelope(payload, params_out, metas, sender));
    REQUIRE(params_out == params);
    REQUIRE(sender == "node-a");
    REQUIRE(metas.size() == 1);
    REQUIRE(metas[0].id == "node-a-1");
    REQUIRE(metas[0].total_size == 2048);
}

TEST_CASE("非信封载荷原样返回且 metas 为空", "[blob]") {
    // Compatible call and old version nodes without blob
    std::string plain = R"({"foo":1})";
    std::string params_out, sender;
    std::vector<BlobMeta> metas;

    REQUIRE_FALSE(unwrap_rpc_envelope(plain, params_out, metas, sender));
    REQUIRE(params_out == plain);
    REQUIRE(metas.empty());
    REQUIRE(sender.empty());
}

TEST_CASE("非 JSON 载荷不被误判为信封", "[blob]") {
    std::string garbage = "not json at all {{{";
    std::string params_out, sender;
    std::vector<BlobMeta> metas;
    REQUIRE_FALSE(unwrap_rpc_envelope(garbage, params_out, metas, sender));
    REQUIRE(params_out == garbage);
    REQUIRE(metas.empty());
}

TEST_CASE("多个 blob 的元数据顺序稳定", "[blob]") {
    // The order is the lower sign on the side of the primitive, and the wrong place will get the other blob.
    std::vector<BlobMeta> metas;
    for (int i = 0; i < 5; ++i) {
        metas.push_back(make_blob_meta(make_blob(100 * (i + 1)), "id-" + std::to_string(i)));
    }

    auto payload = wrap_rpc_envelope("{}", metas, "n");
    std::string params_out, sender;
    std::vector<BlobMeta> out;
    REQUIRE(unwrap_rpc_envelope(payload, params_out, out, sender));
    REQUIRE(out.size() == 5);
    for (int i = 0; i < 5; ++i) {
        REQUIRE(out[i].id == "id-" + std::to_string(i));
        REQUIRE(out[i].total_size == static_cast<size_t>(100 * (i + 1)));
    }
}

// =============================================================================
// End-to-end (simulate a complete + reorganization within the process)
// =============================================================================

TEST_CASE("模拟完整跨节点流程：推送、信封、重组", "[blob]") {
    // Send Side
    auto blob = make_blob(kBlobShardSize * 2 + 4096, 9);
    std::string params = R"({"model":"yolo"})";

    auto meta = make_blob_meta(blob, "sender-node-1");
    std::vector<std::string> wire_shards;
    for (size_t seq = 0; seq < meta.shard_count; ++seq) {
        std::vector<uint8_t> shard;
        REQUIRE(slice_shard(blob, seq, shard));
        wire_shards.push_back(frame_shard_push(meta.id, seq, shard.data(), shard.size()));
    }
    auto wire_rpc = wrap_rpc_envelope(params, {meta}, "sender-node");

    // Receiver side: receive the score first.
    BlobStagingArea area;
    for (const auto& w : wire_shards) {
        std::string id;
        size_t seq = 0;
        std::vector<uint8_t> data;
        REQUIRE(parse_shard_push(w, id, seq, data));
        REQUIRE(area.put_shard(id, seq, std::move(data)));
    }

    // Repossession of RPC, local reorganization from the reserve area.
    std::string params_out, sender;
    std::vector<BlobMeta> metas;
    REQUIRE(unwrap_rpc_envelope(wire_rpc, params_out, metas, sender));
    REQUIRE(params_out == params);

    std::vector<r2r::Blob> blobs;
    REQUIRE(area.assemble_all(metas, blobs));
    REQUIRE(blobs.size() == 1);
    REQUIRE(blobs[0].data == blob.data);
    REQUIRE(blobs[0].data.size() == kBlobShardSize * 2 + 4096);

    // Reassembly reserved areas should be cleared.
    REQUIRE(area.blob_count() == 0);
}

TEST_CASE("10 MB blob 分片重组无损", "[blob]") {
    // The target size is 1-100 MB, with 10 MB as the representative of the conventional mass.
    auto blob = make_blob(10 * 1024 * 1024, 3);
    auto meta = make_blob_meta(blob, "big");
    REQUIRE(meta.shard_count == 20);

    BlobStagingArea area(60000, 64u * 1024u * 1024u);
    push_all(area, blob, meta);

    r2r::Blob out;
    REQUIRE(area.assemble(meta, out));
    REQUIRE(out.data.size() == blob.data.size());
    REQUIRE(std::memcmp(out.data.data(), blob.data.data(), blob.data.size()) == 0);
}

// =============================================================================
// Return direction: BlobOutbox (responder deposit, caller pull)
//
// Why is it separate from BlobStagingArea: the opposite direction, the same pattern of failure.
// "Received but incomplete": the missing part of the return direction is "not available" on the end. The examples of 29 are used on the return direction
// Zero Distinction - This section is supplemented by a reciprocal coverage.
// =============================================================================

TEST_CASE("Outbox put 返回与 blob 一一对应的元数据", "[blob][outbox]") {
    BlobOutbox box("node-a");
    std::vector<r2r::Blob> blobs = {make_blob(1000, 1), make_blob(kBlobShardSize * 2 + 5, 2)};

    auto metas = box.put(blobs);
    REQUIRE(metas.size() == 2);
    REQUIRE(metas[0].total_size == 1000);
    REQUIRE(metas[0].shard_count == 1);
    REQUIRE(metas[1].total_size == kBlobShardSize * 2 + 5);
    REQUIRE(metas[1].shard_count == 3);
    REQUIRE(box.count() == 2);
    REQUIRE(box.total_bytes() == 1000 + kBlobShardSize * 2 + 5);

    // The metadata must be attached to blob's own properties, otherwise the caller's reorganized blob will lose identity information.
    REQUIRE(metas[0].name == blobs[0].name);
    REQUIRE(metas[0].mime_type == blobs[0].mime_type);
    REQUIRE(metas[0].shape == blobs[0].shape);
    REQUIRE(metas[0].timestamp_us == blobs[0].timestamp_us);
}

TEST_CASE("Outbox 生成的 id 含节点标识且互不重复", "[blob][outbox]") {
    // id hit two simultaneous responders that covered each other's blob.
    BlobOutbox box("node-xyz");
    auto m1 = box.put({make_blob(10, 1)});
    auto m2 = box.put({make_blob(10, 2)});
    auto m3 = box.put({make_blob(10, 3), make_blob(10, 4)});

    REQUIRE(m1[0].id.find("node-xyz") != std::string::npos);
    std::vector<std::string> ids = {m1[0].id, m2[0].id, m3[0].id, m3[1].id};
    for (size_t i = 0; i < ids.size(); ++i) {
        for (size_t k = i + 1; k < ids.size(); ++k) {
            REQUIRE(ids[i] != ids[k]);
        }
    }
}

TEST_CASE("Outbox get_shard 覆盖全部数据且末片可短", "[blob][outbox]") {
    BlobOutbox box("n");
    auto blob = make_blob(kBlobShardSize * 2 + 100, 7);
    auto metas = box.put({blob});

    std::vector<uint8_t> rebuilt;
    for (size_t seq = 0; seq < metas[0].shard_count; ++seq) {
        std::vector<uint8_t> shard;
        REQUIRE(box.get_shard(metas[0].id, seq, shard));
        REQUIRE(shard.size() == (seq < 2 ? kBlobShardSize : size_t{100}));
        rebuilt.insert(rebuilt.end(), shard.begin(), shard.end());
    }
    REQUIRE(rebuilt == blob.data);
}

TEST_CASE("Outbox 越界分片与未知 id 均失败", "[blob][outbox]") {
    // If cross-border return to empty space succeeds, the caller will spell out a short blob and think it's complete.
    BlobOutbox box("n");
    auto metas = box.put({make_blob(1000, 1)});

    std::vector<uint8_t> shard;
    REQUIRE_FALSE(box.get_shard(metas[0].id, 1, shard));
    REQUIRE_FALSE(box.get_shard("no-such-id", 0, shard));
}

TEST_CASE("Outbox release 释放条目与字节计数", "[blob][outbox]") {
    BlobOutbox box("n");
    auto metas = box.put({make_blob(2048, 1)});
    REQUIRE(box.total_bytes() == 2048);

    REQUIRE(box.release(metas[0].id));
    REQUIRE(box.count() == 0);
    REQUIRE(box.total_bytes() == 0);
    REQUIRE_FALSE(box.release(metas[0].id));  // Repeat release safe.

    // Unable to retake after release: the caller repeats to fail explicitly, not to get the invalid data
    std::vector<uint8_t> shard;
    REQUIRE_FALSE(box.get_shard(metas[0].id, 0, shard));
}

TEST_CASE("Outbox 超容量时整批拒绝而非部分接受", "[blob][outbox]") {
    // Some acceptances do not match the amount of metadata that the caller actually has at the blob level.
    // It'll be used by the wrong index.
    BlobOutbox box("n", 60000, 1000);
    auto metas = box.put({make_blob(600, 1), make_blob(600, 2)});
    REQUIRE(metas.empty());
    REQUIRE(box.count() == 0);
    REQUIRE(box.total_bytes() == 0);

    std::string err;
    REQUIRE(box.put({make_blob(2000, 1)}, &err).empty());
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("Outbox TTL 回收未被取走的 blob", "[blob][outbox]") {
    // The caller may collapse after obtaining metadata or give up over time. If there is no TTL
    // A failed peer can eat up the memory.
    BlobOutbox box("n", 50, 1024 * 1024);
    auto metas = box.put({make_blob(500, 1)});
    REQUIRE(box.count() == 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    REQUIRE(box.sweep_expired() == 1);
    REQUIRE(box.count() == 0);
    REQUIRE(box.total_bytes() == 0);
}

TEST_CASE("Outbox 回收超时条目后可继续接收", "[blob][outbox]") {
    // Otherwise, an old collection of data will make all subsequent returns permanent.
    BlobOutbox box("n", 50, 1000);
    REQUIRE_FALSE(box.put({make_blob(800, 1)}).empty());

    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    // put, inside, sweep, so this should work.
    REQUIRE_FALSE(box.put({make_blob(800, 2)}).empty());
    REQUIRE(box.count() == 1);
}

TEST_CASE("Outbox TTL 为 0 时不回收", "[blob][outbox]") {
    BlobOutbox box("n", 0, 1024 * 1024);
    REQUIRE_FALSE(box.put({make_blob(100, 1)}).empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(box.sweep_expired() == 0);
    REQUIRE(box.count() == 1);
}

// =============================================================================
// Return direction: fitch_and_assemble (call side)
// =============================================================================

TEST_CASE("fetch_and_assemble 正常重组并带回元数据", "[blob][fetch]") {
    BlobOutbox box("n");
    auto blob = make_blob(kBlobShardSize * 2 + 77, 5);
    auto metas = box.put({blob});

    auto fetcher = [&](const std::string& id, size_t seq, std::vector<uint8_t>& out) {
        return box.get_shard(id, seq, out);
    };

    r2r::Blob out;
    REQUIRE(fetch_and_assemble(metas[0], fetcher, out));
    REQUIRE(out.data == blob.data);
    // The metadata must be brought back together, otherwise the blob from the caller has no I.D.
    REQUIRE(out.name == blob.name);
    REQUIRE(out.mime_type == blob.mime_type);
    REQUIRE(out.shape == blob.shape);
    REQUIRE(out.timestamp_us == blob.timestamp_us);
}

TEST_CASE("fetch_and_assemble 逐片串行拉取，次数等于分片数", "[blob][fetch]") {
    // Stuck to known properties: pulls are line-by-line (3 slices = 3 round trips).
    // This routine fails and reminds you to update — not to let the performance change quietly change the syntax.
    BlobOutbox box("n");
    auto metas = box.put({make_blob(kBlobShardSize * 3, 1)});
    REQUIRE(metas[0].shard_count == 3);

    std::vector<size_t> seen;
    auto fetcher = [&](const std::string& id, size_t seq, std::vector<uint8_t>& out) {
        seen.push_back(seq);
        return box.get_shard(id, seq, out);
    };

    r2r::Blob out;
    REQUIRE(fetch_and_assemble(metas[0], fetcher, out));
    REQUIRE(seen == std::vector<size_t>{0, 1, 2});  // Strict order, no repetition.
}

TEST_CASE("某片拉取失败时整体失败且不返回残缺数据", "[blob][fetch]") {
    // blob is not available without one piece. The missing data are more difficult to trace than the direct failure.
    BlobOutbox box("n");
    auto metas = box.put({make_blob(kBlobShardSize * 3, 1)});

    auto fetcher = [&](const std::string& id, size_t seq, std::vector<uint8_t>& out) {
        if (seq == 1) return false;  // I can't get the second one.
        return box.get_shard(id, seq, out);
    };

    r2r::Blob out;
    std::string err;
    REQUIRE_FALSE(fetch_and_assemble(metas[0], fetcher, out, &err));
    REQUIRE(out.data.empty());
    REQUIRE_FALSE(err.empty());
}

TEST_CASE("拉取失败后不再继续请求后续分片", "[blob][fetch]") {
    // Short circuits are important: keep taking the rest of the pieces over and over again when the other end is out of reach.
    // It expands the failure time along the lines of the fraction.
    BlobOutbox box("n");
    auto metas = box.put({make_blob(kBlobShardSize * 4, 1)});

    int calls = 0;
    auto fetcher = [&](const std::string&, size_t, std::vector<uint8_t>&) {
        ++calls;
        return false;
    };

    r2r::Blob out;
    REQUIRE_FALSE(fetch_and_assemble(metas[0], fetcher, out));
    REQUIRE(calls == 1);
}

TEST_CASE("拉回的总长与元数据不符时失败", "[blob][fetch]") {
    // This is where the dichotomy between the two ends comes. If you pass silently,
    // Can not delete folder: %s: No such folder
    BlobOutbox box("n");
    auto blob = make_blob(1000, 1);
    auto metas = box.put({blob});

    auto meta = metas[0];
    meta.total_size = 5000;  // You're lying to the chief.

    auto fetcher = [&](const std::string& id, size_t seq, std::vector<uint8_t>& out) {
        return box.get_shard(id, seq, out);
    };

    r2r::Blob out;
    std::string err;
    REQUIRE_FALSE(fetch_and_assemble(meta, fetcher, out, &err));
    REQUIRE(out.data.empty());
}

TEST_CASE("空 blob 的返回方向无需任何分片", "[blob][fetch]") {
    BlobMeta meta = make_blob_meta(make_blob(0), "empty-ret");
    REQUIRE(meta.shard_count == 0);

    int calls = 0;
    auto fetcher = [&](const std::string&, size_t, std::vector<uint8_t>&) {
        ++calls;
        return false;
    };

    r2r::Blob out;
    REQUIRE(fetch_and_assemble(meta, fetcher, out));
    REQUIRE(out.data.empty());
    REQUIRE(calls == 0);  // I shouldn't have asked for it once.
}

// =============================================================================
// Return direction: decode the request and answer
// =============================================================================

TEST_CASE("拉取请求编解码往返", "[blob][fetch]") {
    std::string id;
    size_t seq = 0;
    REQUIRE(decode_fetch_request(encode_fetch_request("blob-9", 42), id, seq));
    REQUIRE(id == "blob-9");
    REQUIRE(seq == 42);
}

TEST_CASE("非法拉取请求被拒绝", "[blob][fetch]") {
    std::string id;
    size_t seq = 0;
    REQUIRE_FALSE(decode_fetch_request("not json", id, seq));
    REQUIRE_FALSE(decode_fetch_request(R"({"seq":1})", id, seq));  // Missing id
    REQUIRE_FALSE(decode_fetch_request(R"({"id":""})", id, seq));  // id is empty
}

TEST_CASE("分片应答与推送帧同格式，可用同一解析器", "[blob][fetch]") {
    // The two share parse_shard_push. This will fail if the format is split in the future.
    std::vector<uint8_t> data = {0, 'x', 0xFF, 0, 'y'};
    auto framed = frame_shard_reply("ret-1", 3, data.data(), data.size());

    std::string id;
    size_t seq = 0;
    std::vector<uint8_t> out;
    REQUIRE(parse_shard_push(framed, id, seq, out));
    REQUIRE(id == "ret-1");
    REQUIRE(seq == 3);
    REQUIRE(out == data);
}

TEST_CASE("模拟完整返回方向：暂存、逐片拉取、释放", "[blob][fetch]") {
    // Response side
    BlobOutbox box("responder-node");
    auto blob = make_blob(kBlobShardSize * 2 + 1234, 9);
    auto metas = box.put({blob});
    REQUIRE(metas.size() == 1);

    // Metadata travels to and from JSON (actually answerable network)
    auto wire = encode_blob_metas(metas);
    auto decoded = decode_blob_metas(wire);
    REQUIRE(decoded.size() == 1);

    // Call side: pull one by one, decoded en route through frame
    auto fetcher = [&](const std::string& id, size_t seq, std::vector<uint8_t>& out) {
        std::vector<uint8_t> shard;
        if (!box.get_shard(id, seq, shard)) return false;
        auto framed = frame_shard_reply(id, seq, shard.data(), shard.size());

        std::string got_id;
        size_t got_seq = 0;
        if (!parse_shard_push(framed, got_id, got_seq, out)) return false;
        // Retrospect: If you don't check for a mismatch, you'll put another piece in.
        return got_id == id && got_seq == seq;
    };

    r2r::Blob out;
    REQUIRE(fetch_and_assemble(decoded[0], fetcher, out));
    REQUIRE(out.data == blob.data);

    // After release, the reserve area should be cleared.
    REQUIRE(box.release(decoded[0].id));
    REQUIRE(box.count() == 0);
    REQUIRE(box.total_bytes() == 0);
}
