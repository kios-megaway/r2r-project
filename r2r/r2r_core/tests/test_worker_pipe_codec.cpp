// Worker Plumb decoded unit testing
//
// Why are these examples worth living alone?
// ----------------------
// The motive for changing the pure JSON frame is to get the blob to pass through the primary byte pipe, which has two characteristics that will allow
// "Looks like you can run" failed on big data:
//
//   1. read() returns only ** current ** bytes. Buffer default 64 KiB, one 2 MiB
//      blob necessarily arrives multiple times, and the missing data are obtained without cycling. One must exceed **
//      The example of ** in the buffer zone - the example of a small blob - distinguishes this error from zero.
//      (Recognition confirmed: After replacing read_exact with a single read, it just happened that 2 MiB was a failure.
//
//      Note the sides** asymmetric**: block the fd write() won't be short, POSIX requires it to block
//      All delivered. 4 MiB is measured to write at once, to read sideways slowly, and write() is still returning to 4194304.
//      There's no example in this document that write_all's cycle is necessary -- it's defensive.
//      (EINTR, possible future O_NOMBLONK) is not repairing observed deficiencies.
//
//   2. End-to-end closure has two meanings: none of the bytes has been read as elegant exit (EOF), half of which is read.
//      This is why the caller decided whether "normal ending" or "marked worker's death" is the only way to end it.
//      Confusion can make a breakdown look like a normal exit.
//
// Also overwhelms damage input: magic, head, blob, upper proofing of cumulative bytes. These fields
// They all come from another process, and if they don't stop the damage, they're gonna resize, a random u64.

#include "catch.hpp"

#include "r2r/core/worker_pipe_codec.hpp"

#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace r2r::core;

namespace {

/// RAII packaging for piping to avoid leakage of fd when examples fail
struct PipePair {
    int fds[2]{-1, -1};

    PipePair() { REQUIRE(::pipe(fds) == 0); }

    ~PipePair() {
        close_read();
        close_write();
    }

    int r() const { return fds[0]; }
    int w() const { return fds[1]; }

    void close_read() {
        if (fds[0] >= 0) {
            ::close(fds[0]);
            fds[0] = -1;
        }
    }
    void close_write() {
        if (fds[1] >= 0) {
            ::close(fds[1]);
            fds[1] = -1;
        }
    }
};

r2r::Blob make_blob(size_t size, uint8_t seed = 0) {
    r2r::Blob b;
    b.name = "blob_" + std::to_string(size);
    b.mime_type = "application/octet-stream";
    b.shape = {static_cast<int64_t>(size), 3};
    b.timestamp_us = 1234567890;
    b.source_port = "frames";  // blob by port route: source_port also has to go through the frame.
    b.data.resize(size);
    for (size_t i = 0; i < size; ++i) {
        b.data[i] = static_cast<uint8_t>((i * 31 + seed) & 0xFF);
    }
    return b;
}

/// Write a frame at the back of the line, read the main line.
///
/// The frame larger than the piped buffer zone (64 KiB) must be measured as follows: single-line writing will be blocked when the buffer zone is full.
/// It's never going to get there. It's the most important shape of this paper.
bool write_in_thread_and_read(const WorkerPipeMessage& in, WorkerPipeMessage& out,
                              std::string* read_err = nullptr) {
    PipePair p;
    std::atomic<bool> write_ok{false};
    std::string write_err;

    std::thread writer([&] { write_ok = write_pipe_message(p.w(), in, &write_err); });

    bool read_ok = read_pipe_message(p.r(), out, read_err);
    writer.join();

    REQUIRE(write_err.empty());
    REQUIRE(write_ok.load());
    return read_ok;
}

void require_blob_eq(const r2r::Blob& a, const r2r::Blob& b) {
    REQUIRE(a.name == b.name);
    REQUIRE(a.mime_type == b.mime_type);
    REQUIRE(a.shape == b.shape);
    REQUIRE(a.timestamp_us == b.timestamp_us);
    REQUIRE(a.source_port == b.source_port);
    REQUIRE(a.data.size() == b.data.size());
    // Byte comparison, not just length: misdirected, serial length is often the same
    REQUIRE(std::memcmp(a.data.data(), b.data.data(), a.data.size()) == 0);
}

}  // namespace

// =============================================================================
// To and from: Head to blob
// =============================================================================

TEST_CASE("只有头没有 blob 时往返一致", "[pipe]") {
    WorkerPipeMessage in;
    in.header["primitive_id"] = "R2R.Test.Simple";
    in.header["params_json"] = R"({"duration":3})";

    WorkerPipeMessage out;
    REQUIRE(write_in_thread_and_read(in, out));

    REQUIRE(out.header == in.header);
    REQUIRE(out.blobs.empty());
}

TEST_CASE("单个 blob 往返内容与元数据一致", "[pipe]") {
    WorkerPipeMessage in;
    in.header["primitive_id"] = "R2R.Test.BlobEcho";
    in.blobs.push_back(make_blob(1024, 7));

    WorkerPipeMessage out;
    REQUIRE(write_in_thread_and_read(in, out));

    REQUIRE(out.header == in.header);
    REQUIRE(out.blobs.size() == 1);
    require_blob_eq(out.blobs[0], in.blobs[0]);
}

TEST_CASE("blob 数据含全部 256 种字节值", "[pipe]") {
    // '\0' and 0xFF are the easiest places to be cut off by C strings.
    // There must be a mistake when using JSON to pass binary, so this is an example of locking down "data segments without any alteration".
    WorkerPipeMessage in;
    in.header["k"] = "v";
    r2r::Blob b;
    b.name = "all_bytes";
    b.data.resize(256);
    for (size_t i = 0; i < 256; ++i) b.data[i] = static_cast<uint8_t>(i);
    in.blobs.push_back(b);

    WorkerPipeMessage out;
    REQUIRE(write_in_thread_and_read(in, out));

    REQUIRE(out.blobs.size() == 1);
    require_blob_eq(out.blobs[0], in.blobs[0]);
    // Visible confirmation '\0' did not cut the follow-up.
    REQUIRE(out.blobs[0].data[0] == 0);
    REQUIRE(out.blobs[0].data[255] == 255);
}

TEST_CASE("多个 blob 顺序与内容一一对应", "[pipe]") {
    // Each blob uses different seed: two blob data bands can be caught if they're linked to each other.
    // It's not obvious that a string is longer than a number or a total.
    WorkerPipeMessage in;
    in.header["n"] = 3;
    in.blobs.push_back(make_blob(100, 1));
    in.blobs.push_back(make_blob(2048, 2));
    in.blobs.push_back(make_blob(37, 3));

    WorkerPipeMessage out;
    REQUIRE(write_in_thread_and_read(in, out));

    REQUIRE(out.blobs.size() == 3);
    for (size_t i = 0; i < 3; ++i) require_blob_eq(out.blobs[i], in.blobs[i]);
}

TEST_CASE("空 blob 往返后仍是空且元数据保留", "[pipe]") {
    // Data bands with 0 length do not write any bytes, read side cannot read - the easiest on the border
    // This post is part of our special coverage Syria Protests 2011.
    WorkerPipeMessage in;
    in.header["k"] = "v";
    r2r::Blob b;
    b.name = "empty";
    b.mime_type = "text/plain";
    b.shape = {0};
    b.timestamp_us = 42;
    in.blobs.push_back(b);

    WorkerPipeMessage out;
    REQUIRE(write_in_thread_and_read(in, out));

    REQUIRE(out.blobs.size() == 1);
    REQUIRE(out.blobs[0].data.empty());
    REQUIRE(out.blobs[0].name == "empty");
    REQUIRE(out.blobs[0].timestamp_us == 42);
}

TEST_CASE("空 blob 与非空 blob 混在一起不影响后续", "[pipe]") {
    // If the zero-long segment is wrongly processed, the most likely expression is subsequent blob error rather than immediate failure.
    WorkerPipeMessage in;
    in.header["k"] = "v";
    in.blobs.push_back(r2r::Blob{});
    in.blobs.push_back(make_blob(500, 9));
    in.blobs.push_back(r2r::Blob{});
    in.blobs.push_back(make_blob(300, 11));

    WorkerPipeMessage out;
    REQUIRE(write_in_thread_and_read(in, out));

    REQUIRE(out.blobs.size() == 4);
    REQUIRE(out.blobs[0].data.empty());
    require_blob_eq(out.blobs[1], in.blobs[1]);
    REQUIRE(out.blobs[2].data.empty());
    require_blob_eq(out.blobs[3], in.blobs[3]);
}

// =============================================================================
// Beyond the pipe buffer - the core use of this document
// =============================================================================

TEST_CASE("blob 远大于管道缓冲区时仍能完整往返", "[pipe]") {
    // 2 MiB is twice the 32 in the 64 KiB buffer zone, and read is bound to be cut several times.
    // read_exact for a single time read, only this one will fail.
    // All the little blob examples above are still green -- that's why it exists.
    // On a different side: For a single write, all will be adopted as a rule. See the header of the document.
    WorkerPipeMessage in;
    in.header["primitive_id"] = "R2R.Test.BigBlob";
    in.blobs.push_back(make_blob(2 * 1024 * 1024, 5));

    WorkerPipeMessage out;
    REQUIRE(write_in_thread_and_read(in, out));

    REQUIRE(out.blobs.size() == 1);
    REQUIRE(out.blobs[0].data.size() == 2u * 1024 * 1024);
    require_blob_eq(out.blobs[0], in.blobs[0]);
}

TEST_CASE("多个大 blob 累计远超缓冲区", "[pipe]") {
    WorkerPipeMessage in;
    in.header["k"] = "v";
    for (uint8_t i = 0; i < 4; ++i) {
        in.blobs.push_back(make_blob(700 * 1024, static_cast<uint8_t>(i + 1)));
    }

    WorkerPipeMessage out;
    REQUIRE(write_in_thread_and_read(in, out));

    REQUIRE(out.blobs.size() == 4);
    for (size_t i = 0; i < 4; ++i) require_blob_eq(out.blobs[i], in.blobs[i]);
}

TEST_CASE("大头（远超缓冲区的 JSON）也能完整往返", "[pipe]") {
    // The head goes the same way. read_exact: a params_json of hundreds of KB.
    // Will arrive several times, single read takes incomplete.
    WorkerPipeMessage in;
    in.header["big"] = std::string(300 * 1024, 'x');

    WorkerPipeMessage out;
    REQUIRE(write_in_thread_and_read(in, out));

    REQUIRE(out.header["big"].get<std::string>().size() == 300u * 1024);
    REQUIRE(out.header == in.header);
}

// =============================================================================
// The two meanings of EOF
// =============================================================================

TEST_CASE("对端未写任何数据即关闭是干净 EOF", "[pipe]") {
    PipePair p;
    p.close_write();

    WorkerPipeMessage out;
    std::string err;
    REQUIRE_FALSE(read_pipe_message(p.r(), out, &err));
    // The caller distinguished between an "exact exit" and a "worker crash," so the string is a contract.
    REQUIRE(err == "EOF");
}

TEST_CASE("帧写到一半关闭是错误而非干净 EOF", "[pipe]") {
    PipePair p;
    // Just write a part of the lead. Simulate the peer crashes while sending it.
    uint8_t partial[6] = {0x52, 0x32, 0x52, 0x50, 0x00, 0x00};
    REQUIRE(write_all(p.w(), partial, sizeof(partial)));
    p.close_write();

    WorkerPipeMessage out;
    std::string err;
    REQUIRE_FALSE(read_pipe_message(p.r(), out, &err));
    // It has to be clean, EOF: Confusion makes a breakdown as a normal exit.
    REQUIRE(err != "EOF");
    REQUIRE(err == "EOF mid-frame");
}

TEST_CASE("blob 数据段写到一半关闭报错", "[pipe]") {
    // Head integrity, blob announces length but incomplete data -- closest to the "to-end push data drops"
    WorkerPipeMessage in;
    in.header["k"] = "v";
    in.blobs.push_back(make_blob(4096, 3));

    // Write the whole frame into the memory, then send only the first part.
    PipePair full;
    std::atomic<bool> ok{false};
    std::thread writer([&] { ok = write_pipe_message(full.w(), in, nullptr); });
    std::vector<uint8_t> framed(200);
    REQUIRE(read_exact(full.r(), framed.data(), framed.size()));
    // Read the rest of the text and finish the line.
    std::thread drain([&] {
        uint8_t sink[8192];
        while (::read(full.r(), sink, sizeof(sink)) > 0) {
        }
    });
    writer.join();
    full.close_write();
    drain.join();
    REQUIRE(ok.load());

    PipePair p;
    REQUIRE(write_all(p.w(), framed.data(), framed.size()));
    p.close_write();

    WorkerPipeMessage out;
    std::string err;
    REQUIRE_FALSE(read_pipe_message(p.r(), out, &err));
    REQUIRE(err == "EOF mid-frame");
}

// =============================================================================
// Damage to input 's upper border verification
// =============================================================================

TEST_CASE("魔数不符立即失败", "[pipe]") {
    // The meaning of magic numbers: once the flow is misdirected, the length fields that follow are random.
    // If you don't stop first, you'll press an astronomical number.
    PipePair p;
    uint8_t bad[12] = {0};
    bad[0] = 0xDE;
    bad[1] = 0xAD;
    REQUIRE(write_all(p.w(), bad, sizeof(bad)));
    p.close_write();

    WorkerPipeMessage out;
    std::string err;
    REQUIRE_FALSE(read_pipe_message(p.r(), out, &err));
    REQUIRE(err.find("magic") != std::string::npos);
}

TEST_CASE("头长为 0 被拒", "[pipe]") {
    PipePair p;
    uint8_t frame[12] = {0x52, 0x32, 0x52, 0x50, 0, 0, 0, 0, 0, 0, 0, 0};
    REQUIRE(write_all(p.w(), frame, sizeof(frame)));
    p.close_write();

    WorkerPipeMessage out;
    std::string err;
    REQUIRE_FALSE(read_pipe_message(p.r(), out, &err));
    REQUIRE(err.find("header length") != std::string::npos);
}

TEST_CASE("头长超上限被拒且不分配缓冲", "[pipe]") {
    PipePair p;
    uint8_t frame[12] = {0x52, 0x32, 0x52, 0x50, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0};
    REQUIRE(write_all(p.w(), frame, sizeof(frame)));
    p.close_write();

    WorkerPipeMessage out;
    std::string err;
    REQUIRE_FALSE(read_pipe_message(p.r(), out, &err));
    REQUIRE(err.find("header length") != std::string::npos);
}

TEST_CASE("blob 个数超上限被拒", "[pipe]") {
    PipePair p;
    uint8_t frame[12] = {0x52, 0x32, 0x52, 0x50, 0, 0, 0, 2, 0xFF, 0xFF, 0xFF, 0xFF};
    REQUIRE(write_all(p.w(), frame, sizeof(frame)));
    p.close_write();

    WorkerPipeMessage out;
    std::string err;
    REQUIRE_FALSE(read_pipe_message(p.r(), out, &err));
    REQUIRE(err.find("blob count") != std::string::npos);
}

TEST_CASE("头不是合法 JSON 被拒", "[pipe]") {
    PipePair p;
    const char* junk = "not json";
    uint8_t frame[12] = {0x52, 0x32, 0x52, 0x50, 0, 0, 0, 8, 0, 0, 0, 0};
    REQUIRE(write_all(p.w(), frame, sizeof(frame)));
    REQUIRE(write_all(p.w(), junk, 8));
    p.close_write();

    WorkerPipeMessage out;
    std::string err;
    REQUIRE_FALSE(read_pipe_message(p.r(), out, &err));
    REQUIRE(err.find("header parse") != std::string::npos);
}

TEST_CASE("单个 blob 声明长度超上限被拒", "[pipe]") {
    // It must be stopped before reese: u64 damaged direct reesize is OOM
    PipePair p;
    std::string header = R"({"k":"v"})";
    uint8_t prelude[12] = {0x52, 0x32, 0x52, 0x50, 0, 0, 0, 0, 0, 0, 0, 1};
    prelude[7] = static_cast<uint8_t>(header.size());
    REQUIRE(write_all(p.w(), prelude, sizeof(prelude)));
    REQUIRE(write_all(p.w(), header.data(), header.size()));

    std::string meta = R"({"name":"x"})";
    uint8_t seg[12] = {0};
    seg[3] = static_cast<uint8_t>(meta.size());
    // data_len = 0xFFFFFFFFFFFFFFFF
    for (int i = 4; i < 12; ++i) seg[i] = 0xFF;
    REQUIRE(write_all(p.w(), seg, sizeof(seg)));
    p.close_write();

    WorkerPipeMessage out;
    std::string err;
    REQUIRE_FALSE(read_pipe_message(p.r(), out, &err));
    REQUIRE(err.find("too large") != std::string::npos);
}

TEST_CASE("写侧拒绝超限的 blob 总量", "[pipe]") {
    // On the side, too, the problem is revealed earlier than on the side of the page, when the illegal frame is not in the pipe.
    // This is not the real distribution of 512 MB, but rather the construction of a message stating the excess amount -- use
    // Multiple blobs add up to the upper limit too slowly, so you can check side-check the count.
    WorkerPipeMessage in;
    in.header["k"] = "v";
    in.blobs.resize(kMaxPipeBlobCount + 1);

    PipePair p;
    std::string err;
    REQUIRE_FALSE(write_pipe_message(p.w(), in, &err));
    REQUIRE(err.find("too many blobs") != std::string::npos);
}

// =============================================================================
// write_all / read_exact itself
// =============================================================================

TEST_CASE("write_all 写入远超缓冲区的数据不丢字节", "[pipe]") {
    // The actual test is that write_all + read_exact combines to move 1 MiB without losing bytes.
    // ** can't prove ** that the write_all cycle is necessary: block the fd on the write() won't be shortwritten.
    // It's going to be a one-time write. It's going through. Keep it because it can still be caught.
    // An error like writing to miscalculate.
    const size_t kSize = 1024 * 1024;
    std::vector<uint8_t> src(kSize);
    for (size_t i = 0; i < kSize; ++i) src[i] = static_cast<uint8_t>(i & 0xFF);

    PipePair p;
    std::atomic<bool> ok{false};
    std::thread writer([&] { ok = write_all(p.w(), src.data(), src.size(), nullptr); });

    std::vector<uint8_t> dst(kSize);
    REQUIRE(read_exact(p.r(), dst.data(), dst.size()));
    writer.join();

    REQUIRE(ok.load());
    REQUIRE(std::memcmp(src.data(), dst.data(), kSize) == 0);
}

TEST_CASE("read_exact 读满才返回", "[pipe]") {
    // It's written twice, at a short interval: once read() doesn't get it all.
    // This is where the missing data will be handed over.
    PipePair p;
    const char* part1 = "hello";
    const char* part2 = "world";

    std::thread writer([&] {
        REQUIRE(write_all(p.w(), part1, 5));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        REQUIRE(write_all(p.w(), part2, 5));
    });

    char buf[11] = {0};
    REQUIRE(read_exact(p.r(), buf, 10));
    writer.join();

    REQUIRE(std::string(buf) == "helloworld");
}

TEST_CASE("read_exact 零长度读立即成功", "[pipe]") {
    // Boundaries: cannot be blocked by going back once because the length is 0
    PipePair p;
    REQUIRE(read_exact(p.r(), nullptr, 0));
}

TEST_CASE("write_all 对端已关闭时失败而非挂住", "[pipe]") {
    // SIGPIPE has to be ignored first. This is an example used to assume that SIG_IGN is already running.
    // As a result, the entire test process was killed by a signal, Catch2.
    // – This project has never set itself up,
    // SIG_IGN in daemon is run by Rust of Zenoh or attached to Python.
    // Now by the explicit guarantee of ignore_sigpipe(), this example is also its regression test.
    ignore_sigpipe();

    PipePair p;
    p.close_read();

    // The reading end is off, the writing will receive the EPIPE, and should get the wrong return instead of being killed by a signal.
    std::string err;
    std::vector<uint8_t> data(1024, 0xAB);
    bool ok = write_all(p.w(), data.data(), data.size(), &err);
    REQUIRE_FALSE(ok);
    REQUIRE_FALSE(err.empty());
}

// =============================================================================
// Continuous multiple frames (Worker reused shape)
// =============================================================================

TEST_CASE("同一管道上连续多帧互不干扰", "[pipe]") {
    // Worker is reused: a process carries multiple steps and frames one pipe after the other.
    // Any single frame that reads more or less more bytes will not match the magic number of the next frame -- this is the case.
    // I can capture all the "one byte of the wrong length."
    PipePair p;

    std::vector<WorkerPipeMessage> msgs;
    for (int i = 0; i < 5; ++i) {
        WorkerPipeMessage m;
        m.header["seq"] = i;
        if (i % 2 == 0) {
            m.blobs.push_back(make_blob(static_cast<size_t>(100 * (i + 1)),
                                        static_cast<uint8_t>(i)));
        }
        msgs.push_back(std::move(m));
    }

    std::atomic<bool> all_written{false};
    std::thread writer([&] {
        for (const auto& m : msgs) {
            if (!write_pipe_message(p.w(), m, nullptr)) return;
        }
        all_written = true;
    });

    for (int i = 0; i < 5; ++i) {
        WorkerPipeMessage out;
        std::string err;
        REQUIRE(read_pipe_message(p.r(), out, &err));
        REQUIRE(out.header["seq"].get<int>() == i);
        REQUIRE(out.blobs.size() == msgs[i].blobs.size());
        for (size_t k = 0; k < out.blobs.size(); ++k) {
            require_blob_eq(out.blobs[k], msgs[i].blobs[k]);
        }
    }
    writer.join();
    REQUIRE(all_written.load());
}
