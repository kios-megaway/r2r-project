/**
 * @file test_blob_manager.cpp
 * @brief WorkerBlobStore unit testing
 *
 * Test coverage:
 * 1. Blob input storage and retrieval
 * Blob Output Storage
 * 3. clean-up mechanism
 * 4. Metadata access
 */

#include "catch.hpp"
#include "r2r/core/worker_blob_store.hpp"
#include "r2r/types.hpp"
#include <vector>

using namespace r2r::core;

TEST_CASE("WorkerBlobStore - 输入 Blob", "[blob]") {
    WorkerBlobStore store;

    SECTION("设置和获取输入 Blob") {
        std::vector<r2r::Blob> blobs;

        r2r::Blob blob1;
        blob1.name = "test_blob_1";
        blob1.mime_type = "application/octet-stream";
        blob1.data = {1, 2, 3, 4, 5};
        blobs.push_back(blob1);

        r2r::Blob blob2;
        blob2.name = "test_blob_2";
        blob2.data = {10, 20, 30};
        blobs.push_back(blob2);

        store.set_input_blobs(blobs);

        REQUIRE(store.input_count() == 2);

        r2r::Blob retrieved;
        bool found = store.get_input(0, retrieved);
        REQUIRE(found);
        REQUIRE(retrieved.name == "test_blob_1");
        REQUIRE(retrieved.data.size() == 5);
    }

    SECTION("越界访问") {
        std::vector<r2r::Blob> blobs;
        r2r::Blob blob;
        blob.data = {1, 2, 3};
        blobs.push_back(blob);

        store.set_input_blobs(blobs);

        r2r::Blob retrieved;
        bool found = store.get_input(999, retrieved);
        REQUIRE_FALSE(found);
    }

    SECTION("空输入") {
        std::vector<r2r::Blob> empty_blobs;
        store.set_input_blobs(empty_blobs);

        REQUIRE(store.input_count() == 0);
    }
}

TEST_CASE("WorkerBlobStore - 元数据访问", "[blob]") {
    WorkerBlobStore store;

    SECTION("获取输入元数据") {
        std::vector<r2r::Blob> blobs;
        r2r::Blob blob;
        blob.name = "meta_test";
        blob.mime_type = "image/png";
        blob.shape = {224, 224, 3};
        blob.timestamp_us = 123456;
        blob.data = {0xAA, 0xBB, 0xCC};
        blob.source_port = "frames";
        blobs.push_back(blob);

        store.set_input_blobs(blobs);

        std::string name, mime, source_port;
        std::vector<int64_t> shape;
        int64_t ts;
        size_t size;

        bool found = store.get_input_meta(0, name, mime, shape, ts, size, source_port);
        REQUIRE(found);
        REQUIRE(name == "meta_test");
        REQUIRE(mime == "image/png");
        REQUIRE(shape.size() == 3);
        REQUIRE(ts == 123456);
        REQUIRE(size == 3);
        REQUIRE(source_port == "frames");
    }
}

TEST_CASE("WorkerBlobStore - 零拷贝访问", "[blob]") {
    WorkerBlobStore store;

    SECTION("使用 with_input_data") {
        std::vector<r2r::Blob> blobs;
        r2r::Blob blob;
        blob.data = {0x11, 0x22, 0x33, 0x44};
        blobs.push_back(blob);

        store.set_input_blobs(blobs);

        bool callback_called = false;
        size_t data_size = 0;

        bool found = store.with_input_data(0, [&](const uint8_t* ptr, size_t size) {
            callback_called = true;
            data_size = size;
            REQUIRE(ptr != nullptr);
            REQUIRE(size == 4);
            REQUIRE(ptr[0] == 0x11);
        });

        REQUIRE(found);
        REQUIRE(callback_called);
        REQUIRE(data_size == 4);
    }
}

TEST_CASE("WorkerBlobStore - 输出 Blob", "[blob]") {
    WorkerBlobStore store;

    SECTION("添加返回 Blob") {
        r2r::Blob output_blob;
        output_blob.name = "output_1";
        output_blob.data = {99, 88, 77};

        REQUIRE_NOTHROW(store.add_return_blob(output_blob));
    }

    SECTION("获取所有输出") {
        r2r::Blob blob1;
        blob1.name = "out1";
        blob1.data = {1, 2};

        r2r::Blob blob2;
        blob2.name = "out2";
        blob2.data = {3, 4, 5};

        store.add_return_blob(blob1);
        store.add_return_blob(blob2);

        auto outputs = store.take_return_blobs();
        REQUIRE(outputs.size() == 2);
        REQUIRE(outputs[0].name == "out1");
        REQUIRE(outputs[1].name == "out2");
    }

    SECTION("take 后清空") {
        r2r::Blob blob;
        blob.data = {1};
        store.add_return_blob(blob);

        auto outputs1 = store.take_return_blobs();
        REQUIRE(outputs1.size() == 1);

        auto outputs2 = store.take_return_blobs();
        REQUIRE(outputs2.empty());
    }
}

TEST_CASE("WorkerBlobStore - 清理", "[blob]") {
    WorkerBlobStore store;

    SECTION("清空输入") {
        std::vector<r2r::Blob> blobs;
        r2r::Blob blob;
        blob.data = {1, 2, 3};
        blobs.push_back(blob);

        store.set_input_blobs(blobs);
        REQUIRE(store.input_count() == 1);

        store.clear_input_blobs();
        REQUIRE(store.input_count() == 0);
    }

    SECTION("清空输出") {
        r2r::Blob blob;
        blob.data = {1};
        store.add_return_blob(blob);

        store.clear_return_blobs();

        auto outputs = store.take_return_blobs();
        REQUIRE(outputs.empty());
    }
}

