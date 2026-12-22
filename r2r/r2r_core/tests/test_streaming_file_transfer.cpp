// Unit testing for current file transfer (separate from Zenoh)
//
// It covers three of the most vulnerable places of silence:
//   1. StreamSha256 increment Hash - must be consistent with the one-time sha256 in order to feed in blocks without affecting the result
//   FileTransferRegistry Life Cycle - open/chunk/close happy path, Sha256
//      Deleting temporary files without endings, TTL recovery level fd delete temporary files, double close/ unknown token
//   3. recursive directory retweeting symbol links - Spacing / normal symlink cannot enter the transfer list
//
// The real block-by-block IO logic is all file_transfer_registry.cpp (not dependent on Zenoh), so it can be measured individually.

#include "catch.hpp"

#include "r2r/transport/stream_sha256.hpp"
#include "r2r/transport/file_transfer_registry.hpp"

#include <openssl/sha.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace r2r::transport;

namespace {

std::string oneshot_sha256(const std::vector<uint8_t>& data) {
    unsigned char md[SHA256_DIGEST_LENGTH];
    SHA256(data.data(), data.size(), md);
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        out.push_back(hex[md[i] >> 4]);
        out.push_back(hex[md[i] & 0xF]);
    }
    return out;
}

std::vector<uint8_t> make_bytes(size_t n, uint8_t seed = 1) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>((i * 131 + seed) & 0xFF);
    return v;
}

fs::path uniq_tmp(const std::string& tag) {
    return fs::temp_directory_path() /
           ("r2r_ft_test_" + tag + "_" + std::to_string(::getpid()) + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
}

}  // namespace

TEST_CASE("StreamSha256 与一次性 sha256 逐位一致", "[stream_sha256]") {
    for (size_t n : {size_t{0}, size_t{1}, size_t{1024 * 1024}, size_t{4 * 1024 * 1024 + 1}}) {
        auto data = make_bytes(n, 7);
        StreamSha256 h;
        REQUIRE(h.valid());
        // Fragmented block feeding, authenticating consistent with the one-time result of the whole block
        size_t off = 0;
        const size_t step = 100003;  // It's a prime number of steps. It's not right.
        while (off < data.size()) {
            size_t chunk = std::min(step, data.size() - off);
            h.update(data.data() + off, chunk);
            off += chunk;
        }
        REQUIRE(h.finalize() == oneshot_sha256(data));
    }
}

TEST_CASE("Registry recv happy path：写块 + 校验 + 原子 rename", "[file_registry]") {
    fs::path dst = uniq_tmp("recv") / "sub" / "out.bin";
    auto data = make_bytes(3 * 1024 * 1024 + 777, 42);
    std::string sha = oneshot_sha256(data);

    FileTransferRegistry reg("nodeT");
    auto o = reg.open_recv(dst.string(), /*force=*/false, data.size(), sha);
    REQUIRE(o.success);
    REQUIRE(reg.active_count() == 1);

    // Split 1MiB block sequentially
    const size_t chunk = 1024 * 1024;
    for (uint64_t off = 0; off < data.size(); off += chunk) {
        size_t len = std::min<uint64_t>(chunk, data.size() - off);
        auto c = reg.write_chunk(o.token, off, data.data() + off, len);
        REQUIRE(c.success);
    }

    auto cl = reg.close(o.token, sha);
    REQUIRE(cl.success);
    REQUIRE(cl.sha256 == sha);
    REQUIRE(reg.active_count() == 0);

    // Existence of final documents, consistency of content; temporary documents have disappeared
    REQUIRE(fs::exists(dst));
    std::ifstream ifs(dst, std::ios::binary);
    std::vector<uint8_t> got((std::istreambuf_iterator<char>(ifs)),
                             std::istreambuf_iterator<char>());
    REQUIRE(got == data);

    fs::remove_all(dst.parent_path().parent_path());
}

TEST_CASE("Registry sha256 不符：删临时文件、不落最终盘", "[file_registry]") {
    fs::path dst = uniq_tmp("mismatch") / "out.bin";
    auto data = make_bytes(2 * 1024 * 1024, 5);
    std::string real_sha = oneshot_sha256(data);

    FileTransferRegistry reg("nodeT");
    auto o = reg.open_recv(dst.string(), false, data.size(), real_sha);
    REQUIRE(o.success);

    // Use a byte for writing, the actual content of which will be inconsistent with the statement.
    auto corrupted = data;
    corrupted[123] ^= 0xFF;
    const size_t chunk = 1024 * 1024;
    for (uint64_t off = 0; off < corrupted.size(); off += chunk) {
        size_t len = std::min<uint64_t>(chunk, corrupted.size() - off);
        reg.write_chunk(o.token, off, corrupted.data() + off, len);
    }

    auto cl = reg.close(o.token, real_sha);  // It's the original Hashi.
    REQUIRE_FALSE(cl.success);
    REQUIRE(cl.message.find("sha256") != std::string::npos);
    // The final file doesn't exist, and the temporary file is deleted.
    REQUIRE_FALSE(fs::exists(dst));
    REQUIRE(reg.active_count() == 0);

    fs::remove_all(dst.parent_path());
}

TEST_CASE("Registry send 模式：读块 + eof + 返回哈希", "[file_registry]") {
    fs::path src = uniq_tmp("send");
    auto data = make_bytes(1024 * 1024 + 333, 9);
    std::string sha = oneshot_sha256(data);
    {
        std::ofstream ofs(src, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(data.data()), data.size());
    }

    FileTransferRegistry reg("nodeT");
    auto o = reg.open_send(src.string());
    REQUIRE(o.success);
    REQUIRE(o.total_size == data.size());

    std::vector<uint8_t> got;
    const size_t chunk = 256 * 1024;
    bool eof = false;
    for (uint64_t off = 0; off < o.total_size; off += chunk) {
        std::vector<uint8_t> buf;
        auto c = reg.read_chunk(o.token, off, chunk, buf);
        REQUIRE(c.success);
        got.insert(got.end(), buf.begin(), buf.end());
        eof = c.eof;
    }
    REQUIRE(eof);
    REQUIRE(got == data);

    auto cl = reg.close(o.token, "");
    REQUIRE(cl.success);
    REQUIRE(cl.sha256 == sha);  // send, HUS.

    fs::remove(src);
}

TEST_CASE("Registry TTL 回收：超时条目被清、临时文件被删", "[file_registry]") {
    fs::path dst = uniq_tmp("ttl") / "out.bin";
    FileTransferRegistry reg("nodeT", /*ttl_ms=*/50);
    auto o = reg.open_recv(dst.string(), false, 1024, "");
    REQUIRE(o.success);
    // A temporary document should exist at the moment (<final>.r2rtmp.*)
    bool tmp_exists = false;
    for (const auto& e : fs::directory_iterator(dst.parent_path())) {
        if (e.path().string().find(".r2rtmp.") != std::string::npos) tmp_exists = true;
    }
    REQUIRE(tmp_exists);

    // Advance "Future" 100 ms trigger recovery
    auto future = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    size_t swept = reg.sweep_expired(future);
    REQUIRE(swept == 1);
    REQUIRE(reg.active_count() == 0);
    // Temporary file deleted
    for (const auto& e : fs::directory_iterator(dst.parent_path())) {
        REQUIRE(e.path().string().find(".r2rtmp.") == std::string::npos);
    }

    fs::remove_all(dst.parent_path());
}

TEST_CASE("Registry 未知 token / 双 close", "[file_registry]") {
    fs::path dst = uniq_tmp("dbl") / "out.bin";
    auto data = make_bytes(1024, 3);
    std::string sha = oneshot_sha256(data);

    FileTransferRegistry reg("nodeT");
    // Unknown token
    auto bad = reg.write_chunk("nope", 0, data.data(), data.size());
    REQUIRE_FALSE(bad.success);
    auto badc = reg.close("nope", "");
    REQUIRE_FALSE(badc.success);

    auto o = reg.open_recv(dst.string(), false, data.size(), sha);
    reg.write_chunk(o.token, 0, data.data(), data.size());
    auto c1 = reg.close(o.token, sha);
    REQUIRE(c1.success);
    // Second close and token should fail (entry removed)
    auto c2 = reg.close(o.token, sha);
    REQUIRE_FALSE(c2.success);

    fs::remove_all(dst.parent_path());
}

TEST_CASE("递归遍历跳符号链接", "[recursive][symlink]") {
    // Builds a tree with normal files, subdirectories, suspensions, symlink, symlink pointing to files.
    fs::path root = uniq_tmp("tree");
    fs::create_directories(root / "sub");
    { std::ofstream(root / "a.txt") << "aaa"; }
    { std::ofstream(root / "sub" / "b.txt") << "bbb"; }
    std::error_code ec;
    fs::create_symlink("/nonexistent/target", root / "dangling", ec);
    fs::create_symlink(root / "a.txt", root / "link_to_a", ec);
    fs::create_directory_symlink(root / "sub", root / "link_to_sub", ec);

    // Recapturing the logic of handle_list_tree_query / do_recursive_push
    std::vector<std::string> files;
    std::vector<std::string> skipped;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::none, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        const auto& de = *it;
        std::error_code sec;
        if (fs::is_symlink(de.symlink_status(sec))) {
            skipped.push_back(de.path().filename().string());
            if (de.is_directory(sec)) it.disable_recursion_pending();
            continue;
        }
        if (de.is_directory(sec)) continue;
        files.push_back(fs::relative(de.path(), root, sec).generic_string());
    }

    // There should only be two regular files; three symlink have all been skipped
    REQUIRE(files.size() == 2);
    REQUIRE(skipped.size() == 3);
    bool has_a = false, has_b = false;
    for (auto& f : files) { if (f == "a.txt") has_a = true; if (f == "sub/b.txt") has_b = true; }
    REQUIRE(has_a);
    REQUIRE(has_b);

    fs::remove_all(root);
}

TEST_CASE("Registry hashes out-of-order windows in file order", "[file_registry]") {
    const auto root = uniq_tmp("window"); fs::create_directories(root);
    const auto destination = root / "result";
    const auto bytes = make_bytes(3 * 1024 * 1024 + 37, 17);
    const auto expected = oneshot_sha256(bytes);
    const size_t chunk = 1024 * 1024;
    FileTransferRegistry registry("window");
    const auto receiving = registry.open_recv(destination.string(), false, bytes.size(), "");
    REQUIRE(receiving.success);
    for (const size_t index : {3, 1, 0, 2}) {
        const size_t offset = index * chunk;
        REQUIRE(registry.write_chunk(receiving.token, offset, bytes.data() + offset,
            std::min(chunk, bytes.size() - offset)).success);
    }
    auto closed = registry.close(receiving.token, expected);
    INFO(closed.message); REQUIRE(closed.success); CHECK(closed.sha256 == expected);
    const auto sending = registry.open_send(destination.string()); REQUIRE(sending.success);
    for (const size_t index : {3, 1, 0, 2}) {
        std::vector<uint8_t> output;
        REQUIRE(registry.read_chunk(sending.token, index * chunk, chunk, output).success);
    }
    closed = registry.close(sending.token, ""); REQUIRE(closed.success); CHECK(closed.sha256 == expected);
    fs::remove_all(root);
}

TEST_CASE("Registry rejects incomplete, oversized and modified chunks", "[file_registry]") {
    const auto root = uniq_tmp("invalid"); fs::create_directories(root);
    FileTransferRegistry registry("invalid");
    const auto bytes = make_bytes(100);
    auto receiving = registry.open_recv((root / "incomplete").string(), false, bytes.size(), "");
    REQUIRE(receiving.success);
    CHECK_FALSE(registry.write_chunk(receiving.token, 99, bytes.data(), bytes.size()).success);
    REQUIRE(registry.write_chunk(receiving.token, 0, bytes.data(), 10).success);
    CHECK_FALSE(registry.close(receiving.token, "").success);
    CHECK_FALSE(fs::exists(root / "incomplete")); CHECK(registry.active_count() == 0);
    receiving = registry.open_recv((root / "modified").string(), false, bytes.size(), "");
    REQUIRE(registry.write_chunk(receiving.token, 0, bytes.data(), bytes.size()).success);
    const uint8_t changed = bytes[0] ^ 255;
    REQUIRE(registry.write_chunk(receiving.token, 0, &changed, 1).success);
    CHECK_FALSE(registry.close(receiving.token, oneshot_sha256(bytes)).success);
    CHECK_FALSE(fs::exists(root / "modified"));
    fs::remove_all(root);
}

TEST_CASE("Registry publication respects a concurrent writer and explicit abort", "[file_registry]") {
    const auto root = uniq_tmp("race"); fs::create_directories(root);
    FileTransferRegistry registry("race"); const auto bytes = make_bytes(10);
    auto receiving = registry.open_recv((root / "target").string(), false, bytes.size(), "");
    REQUIRE(registry.write_chunk(receiving.token, 0, bytes.data(), bytes.size()).success);
    { std::ofstream(root / "target") << "other writer"; }
    CHECK_FALSE(registry.close(receiving.token, oneshot_sha256(bytes)).success);
    std::ifstream input(root / "target"); std::string value; std::getline(input, value);
    CHECK(value == "other writer");
    receiving = registry.open_recv((root / "aborted").string(), false, bytes.size(), "");
    CHECK_FALSE(registry.close(receiving.token, "__abort__").success);
    CHECK_FALSE(fs::exists(root / "aborted")); CHECK(registry.active_count() == 0);
    for (const auto& entry : fs::directory_iterator(root)) CHECK(entry.path().string().find(".r2rtmp") == std::string::npos);
    fs::remove_all(root);
}
