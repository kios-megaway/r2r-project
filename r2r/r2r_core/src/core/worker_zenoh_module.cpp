#include "r2r/core/worker_zenoh_module.hpp"
#include "r2r/core/python_json.hpp"
#include "r2r/core/python_native_stream.hpp"
#include "r2r/core/python_topic_codec.hpp"
#include "r2r/core/worker_blob_store.hpp"
#include "r2r/core/worker_cancel.hpp"
#include "r2r/core/worker_time.hpp"
#include "r2r/core/signal_statistics.hpp"
#include "r2r/core/signal_wire.hpp"
#include "r2r/core/shm_signal_queue.hpp"

#include <cstdlib>
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>

#include <Python.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

namespace py = pybind11;

namespace {
// daemon Exported by Project extensions.shm_capacity_mb; no / illegal = 0 (with CCD capacity)
size_t shm_capacity_from_env() {
    const char* e = std::getenv("R2R_SHM_CAPACITY_MB");
    if (!e || !*e) return 0;
    long mb = std::strtol(e, nullptr, 10);
    if (mb <= 0 || mb > 4096) return 0;
    return static_cast<size_t>(mb) << 20;
}
}  // namespace

namespace r2r::core {

WorkerZenohBridge& worker_zenoh_bridge() {
    static WorkerZenohBridge instance;
    return instance;
}

namespace {

// Static storage: Create_extension_module requires mobile_def to have a longer life cycle than the module itself
py::module_::module_def g_worker_zenoh_module_def;

void init_worker_zenoh_module(py::module_& m) {
    bind_native_stream_host(m);
    m.doc() = "R2R Worker 进程内的 Zenoh 桥接（由 C++ 持有会话）";

    m.def(
        "open",
        [](const std::string& config_json) {
            std::string err;
            bool ok;
            {
                // Open session on network I/O, release GIL, avoid blocking other Python threads
                py::gil_scoped_release release;
                ok = worker_zenoh_bridge().open(config_json, &err);
            }
            if (!ok) throw std::runtime_error("Zenoh open failed: " + err);
            return true;
        },
        py::arg("config_json") = "{}");

    m.def("declare_rpc", [](const std::string& key, const std::string& secret, size_t limit) {
        std::string error; bool ok;
        { py::gil_scoped_release release; ok = worker_zenoh_bridge().declare_rpc(key, secret, limit, &error); }
        if (!ok) throw std::runtime_error(error);
    }, py::arg("key"), py::arg("secret_file") = "", py::arg("max_pending") = 64);
    m.def("receive_rpc", [](const std::string& key, int timeout) -> py::object {
        WorkerZenohBridge::RpcMessage message; bool ok;
        { py::gil_scoped_release release; ok = worker_zenoh_bridge().receive_rpc(key, timeout, message); }
        if (!ok) return py::none();
        return py::make_tuple(message.id, py::bytes(message.payload));
    }, py::arg("key"), py::arg("timeout_ms") = 200);
    m.def("reply_rpc", [](const std::string& key, uint64_t id, py::bytes data) {
        std::string payload = data; py::gil_scoped_release release;
        return worker_zenoh_bridge().reply_rpc(key, id, payload);
    });
    m.def("query_rpc", [](const std::string& key, py::bytes data, int timeout, const std::string& secret) {
        std::string payload = data, reply, error; bool ok;
        { py::gil_scoped_release release; ok = worker_zenoh_bridge().query_rpc(key, payload, timeout, reply, secret, &error); }
        if (!ok) throw std::runtime_error(error);
        return py::bytes(reply);
    }, py::arg("key"), py::arg("data"), py::arg("timeout_ms") = 3000, py::arg("secret_file") = "");
    py::class_<PythonTopicFrame>(m, "_TopicFrame", py::buffer_protocol())
        .def_buffer([](PythonTopicFrame& frame) {
            return py::buffer_info(frame.bytes.data(), sizeof(uint8_t), py::format_descriptor<uint8_t>::format(),
                                   1, {frame.bytes.size()}, {1}, true);
        });
    const auto publish_topic = [](const std::string& id, const std::string& topic,
                                  const char* data, size_t size) {
        std::string error;
        bool ok;
        { py::gil_scoped_release release;
          ok = worker_zenoh_bridge().publish_topic(id, topic, data, size, &error); }
        if (!ok && (error.find("Stream subscriber readiness timeout") != std::string::npos ||
                    error.find("Stream readiness probe publish failed") != std::string::npos))
            throw std::runtime_error(error);
        return ok;
    };
    m.def("publish_topic", [publish_topic](const std::string& id, const std::string& topic,
                                          const PythonTopicFrame& frame) {
        return publish_topic(id, topic, reinterpret_cast<const char*>(frame.bytes.data()), frame.bytes.size());
    }, py::arg("stream_id"), py::arg("topic"), py::arg("frame"));
    m.def("publish_topic", [publish_topic](const std::string& id, const std::string& topic,
                                          const py::bytes& data) {
        char* buffer = nullptr;
        ssize_t size = 0;
        if (PYBIND11_BYTES_AS_STRING_AND_SIZE(data.ptr(), &buffer, &size))
            throw std::runtime_error("Failed to read bytes payload");
        return publish_topic(id, topic, buffer, static_cast<size_t>(size));
    }, py::arg("stream_id"), py::arg("topic"), py::arg("data"));
    m.def("publish_topic_frame", [](const std::string& id, const PythonTopicFrame& frame) {
        std::string error;
        bool ok;
        { py::gil_scoped_release release;
          ok = worker_zenoh_bridge().publish(id, reinterpret_cast<const char*>(frame.bytes.data()), frame.bytes.size(), &error); }
        if (!ok && (error.find("Stream subscriber readiness timeout") != std::string::npos ||
                    error.find("Stream readiness probe publish failed") != std::string::npos))
            throw std::runtime_error(error);
        return ok;
    });
    py::class_<PythonTopicCodec>(m, "_TopicCodec")
        .def(py::init<const std::string&, const std::string&>())
        .def("encode", &PythonTopicCodec::encode)
        .def("prepare", &PythonTopicCodec::prepare)
        .def("decode", &PythonTopicCodec::decode);
    m.def("json_size", [](py::handle value) {
        PythonRpcValue view(value);
        auto size = python_json_size(*view.get());
        if (size > native_rpc_detail::max_bytes) throw std::runtime_error("bridge message exceeds 4 MiB");
        return size;
    });
    m.def("json_fingerprint", [](py::handle value) {
        PythonRpcValue view(value);
        return python_json_fingerprint(*view.get());
    });
    m.def("declare_rpc_local", [](const std::string& key, const std::string& secret, size_t limit) {
        std::string error; bool ok;
        { py::gil_scoped_release release; ok = worker_zenoh_bridge().declare_rpc(key, secret, limit, &error, true); }
        if (!ok) throw std::runtime_error(error);
    }, py::arg("key"), py::arg("secret_file") = "", py::arg("max_pending") = 64);
    m.def("local_rpc_endpoint", [](const std::string& key) {
        auto address = worker_zenoh_bridge().local_rpc_address(key);
        r2r::detail::TopicValueView view(address);
        return python_rpc_value(*view.get());
    });
    m.def("rpc_transport_stats", [] {
        auto stats = worker_zenoh_bridge().rpc_transport_stats();
        r2r::detail::TopicValueView view(stats);
        return python_rpc_value(*view.get());
    });
    m.def("receive_rpc_value", [](const std::string& key, int timeout) -> py::object {
        WorkerZenohBridge::RpcMessage message; bool ok;
        { py::gil_scoped_release release; ok = worker_zenoh_bridge().receive_rpc(key, timeout, message); }
        if (!ok) return py::none();
        const char* encoding = native_rpc_packed(message.payload) ? "msgpack" : "json";
        try {
            return py::make_tuple(message.id, decode_python_rpc(message.payload), encoding);
        } catch (const std::exception& error) {
            return py::make_tuple(message.id, py::none(), encoding, error.what());
        }
    }, py::arg("key"), py::arg("timeout_ms") = 200);
    m.def("reply_rpc_value", [](const std::string& key, uint64_t id, py::handle value, const std::string& encoding) {
        PythonRpcValue view(value);
        py::gil_scoped_release release;
        auto payload = encode_native_rpc(view.get(), encoding);
        if (payload.size() > native_rpc_detail::max_bytes) throw std::runtime_error("RPC payload exceeds 4 MiB");
        return worker_zenoh_bridge().reply_rpc(key, id, payload);
    }, py::arg("key"), py::arg("id"), py::arg("value"), py::arg("encoding") = "json");
    m.def("query_rpc_value", [](const std::string& key, py::handle value, int timeout,
                              const std::string& secret, const std::string& encoding, py::handle endpoint) {
        PythonRpcValue view(value), local(endpoint);
        std::string reply, error; bool ok;
        { py::gil_scoped_release release;
          auto payload = encode_native_rpc(view.get(), encoding);
          if (payload.size() > native_rpc_detail::max_bytes) throw std::runtime_error("RPC payload exceeds 4 MiB");
          auto address = r2r::detail::decode_topic_value(local.get());
          ok = address.is_object()
              ? worker_zenoh_bridge().query_rpc_local(key, payload, timeout, reply, address, secret, &error)
              : worker_zenoh_bridge().query_rpc(key, payload, timeout, reply, secret, &error); }
        if (!ok) throw std::runtime_error(error);
        return decode_python_rpc(reply);
    }, py::arg("key"), py::arg("value"), py::arg("timeout_ms") = 3000,
       py::arg("secret_file") = "", py::arg("encoding") = "json", py::arg("local_endpoint") = py::none());
    m.def("undeclare_rpc", [](const std::string& key) {
        py::gil_scoped_release release; worker_zenoh_bridge().undeclare_rpc(key);
    });

    m.def("is_open", []() { return worker_zenoh_bridge().is_open(); });

    m.def("close", []() {
        py::gil_scoped_release release;
        worker_zenoh_bridge().close();
    });

    // transport takes "shm" or "zenoh" (failed "zenoh"). Default to give historical call points
    // There is no change to the primitive in Zenoh only. Unidentifiable values are returned to Zenoh, no error reported -
    // The transfer method is a performance option and the whole stream should not be interrupted by a misspelled string.
    m.def("advertise_topic", [](const std::string& id, const std::string& topic,
                                const std::string& congestion_control) {
        std::string error;
        bool ok;
        { py::gil_scoped_release release;
          ok = worker_zenoh_bridge().advertise_topic(id, topic, congestion_control, &error); }
        if (!ok) throw std::runtime_error(error);
        return true;
    }, py::arg("stream_id"), py::arg("topic"), py::arg("congestion_control") = "drop");

    m.def(
        "declare_publisher",
        [](const std::string& stream_id, const std::string& topic,
           const std::string& transport, const std::vector<std::string>& expected_consumers) {
            WorkerZenohBridge::StreamOptions opts;
            opts.transport = WorkerZenohBridge::parse_transport(transport);
            opts.shm_capacity = shm_capacity_from_env();
            opts.expected_consumers = expected_consumers;

            std::string err;
            bool ok;
            {
                py::gil_scoped_release release;
                ok = worker_zenoh_bridge().declare_publisher(stream_id, topic, opts, &err);
            }
            if (!ok) throw std::runtime_error("declare_publisher failed: " + err);
            return true;
        },
        py::arg("stream_id"), py::arg("topic"), py::arg("transport") = "zenoh",
        py::arg("expected_consumers") = std::vector<std::string>{});

    m.def(
        "declare_subscriber",
        [](const std::string& stream_id, const std::string& topic,
           const std::string& transport, size_t queue_max_messages,
           size_t queue_max_bytes, const std::string& overflow_policy,
           const std::string& consumer_id) {
            WorkerZenohBridge::StreamOptions opts;
            opts.transport = WorkerZenohBridge::parse_transport(transport);
            opts.shm_capacity = shm_capacity_from_env();
            opts.consumer_id = consumer_id;
            if (queue_max_messages) opts.queue_max_messages = queue_max_messages;
            if (queue_max_bytes) opts.queue_max_bytes = queue_max_bytes;
            if (overflow_policy == "drop_oldest") opts.overflow_policy = WorkerZenohBridge::OverflowPolicy::DropOldest;
            else if (overflow_policy == "drop_newest") opts.overflow_policy = WorkerZenohBridge::OverflowPolicy::DropNewest;
            else if (overflow_policy == "latest") opts.overflow_policy = WorkerZenohBridge::OverflowPolicy::Latest;
            else if (!overflow_policy.empty()) throw py::value_error("Invalid overflow_policy: " + overflow_policy);

            std::string err;
            bool ok;
            {
                py::gil_scoped_release release;
                ok = worker_zenoh_bridge().declare_subscriber(stream_id, topic, opts, &err);
            }
            if (!ok) throw std::runtime_error("declare_subscriber failed: " + err);
            return true;
        },
        py::arg("stream_id"), py::arg("topic"), py::arg("transport") = "zenoh",
        py::arg("queue_max_messages") = 0, py::arg("queue_max_bytes") = 0,
        py::arg("overflow_policy") = "", py::arg("consumer_id") = "");

    // @r2r.blob out-of-band path: serve returns key, fetch pulls back bytes by key. Failed to throw RuntimeError.
    m.def(
        "serve_blob",
        [](const py::bytes& data) {
            char* buf = nullptr;
            ssize_t len = 0;
            if (PYBIND11_BYTES_AS_STRING_AND_SIZE(data.ptr(), &buf, &len) != 0)
                throw std::runtime_error("Failed to read bytes payload");
            std::string payload(buf, static_cast<size_t>(len));
            std::string err, key;
            {
                py::gil_scoped_release release;
                key = worker_zenoh_bridge().serve_blob(payload, &err);
            }
            if (key.empty()) throw std::runtime_error("serve_blob failed: " + err);
            return key;
        },
        py::arg("data"));

    m.def(
        "fetch_blob",
        [](const std::string& key, int timeout_ms) {
            std::string out, err;
            bool ok;
            {
                py::gil_scoped_release release;
                ok = worker_zenoh_bridge().fetch_blob(key, timeout_ms, out, &err);
            }
            if (!ok) throw std::runtime_error(err);
            return py::bytes(out);
        },
        py::arg("key"), py::arg("timeout_ms") = 10000);

    m.def("served_blob_count", []() { return worker_zenoh_bridge().served_blob_count(); });
    m.def("served_blob_bytes", []() { return worker_zenoh_bridge().served_blob_bytes(); });

    // Output stream single frame upper limit (SHM ring capacity; Zenoh returns unlimited) 0 =, Python write() is wrong accordingly
    m.def(
        "max_message_size",
        [](const std::string& stream_id) { return worker_zenoh_bridge().max_message_size(stream_id); },
        py::arg("stream_id"));

    // For testing and screening purposes: Identify which path a particular stream actually leads.
    // The compilation period is marked for SHM, but Zenoh will be returned if the connection fails to run, so " configuration says SHM"
    // It's not the same as " actually goes to SHM", but it has to check here instead of the configuration.
    m.def(
        "transport_of",
        [](const std::string& stream_id) {
            return worker_zenoh_bridge().transport_of(stream_id) ==
                           WorkerZenohBridge::Transport::SHM
                       ? "shm"
                       : "zenoh";
        },
        py::arg("stream_id"));

    // Undo a single stream (unsubscribbe for freedom of pub/ sub). Excerpt the map entry, which is undeclare.
    // See WorkerZenohBridge::undeclare. No blocking, no network handshakes, no release of GIL.
    m.def(
        "undeclare",
        [](const std::string& stream_id) { return worker_zenoh_bridge().undeclare(stream_id); },
        py::arg("stream_id"));

    m.def(
        "publish",
        [](const std::string& stream_id, const py::bytes& data) {
            // bytes is immutable and the call retains its reference until put returns.
            // Zenoh copies the borrowed payload before returning.
            char* buf = nullptr;
            ssize_t len = 0;
            if (PYBIND11_BYTES_AS_STRING_AND_SIZE(data.ptr(), &buf, &len) != 0) {
                throw std::runtime_error("Failed to read bytes payload");
            }

            std::string err;
            bool ok;
            {
                py::gil_scoped_release release;
                ok = worker_zenoh_bridge().publish(stream_id, buf, static_cast<size_t>(len), &err);
            }
            // Ordinary bounded-queue/SHM congestion retains the existing
            // bool write() API. Missing managed subscribers are configuration
            // failures, not transient drop-policy decisions: expose the reason.
            if (!ok && (err.find("Stream subscriber readiness timeout") != std::string::npos ||
                        err.find("Stream readiness probe publish failed") != std::string::npos))
                throw std::runtime_error(err);
            return ok;
        },
        py::arg("stream_id"), py::arg("data"));

    m.def("declare_debug_mirror", [](const std::string& id, const std::string& topic) {
        py::gil_scoped_release release; std::string error;
        if (!worker_zenoh_bridge().declare_debug_mirror(id, topic, &error)) throw std::runtime_error(error);
    });
    m.def("publish_debug", [](const std::string& id, const py::bytes& data) {
        char* buffer = nullptr; ssize_t size = 0;
        if (PYBIND11_BYTES_AS_STRING_AND_SIZE(data.ptr(), &buffer, &size)) throw std::runtime_error("invalid capture bytes");
        py::gil_scoped_release release;
        return worker_zenoh_bridge().publish_debug(id, buffer, size);
    });

    py::class_<WorkerZenohBridge::ReceivedData>(m, "_ReceivedFrame", py::buffer_protocol())
        .def_buffer([](WorkerZenohBridge::ReceivedData& data) {
            const auto bytes = data.view();
            return py::buffer_info(const_cast<char*>(bytes.data()), sizeof(char),
                py::format_descriptor<char>::format(), 1, {bytes.size()}, {1}, true);
        });
    m.def("read_view", [](const std::string& id, int timeout) -> py::object {
        auto data = std::make_unique<WorkerZenohBridge::ReceivedData>();
        bool ok;
        { py::gil_scoped_release release; ok = worker_zenoh_bridge().read_owned(id, timeout, *data); }
        if (!ok) return py::none();
        return py::cast(std::move(data));
    }, py::arg("stream_id"), py::arg("timeout_ms") = 1000);

    m.def(
        "read",
        [](const std::string& stream_id, int timeout_ms) -> py::object {
            WorkerZenohBridge::ReceivedData data;
            bool ok;
            {
                // read() will block the GIL until time is out.
                // Otherwise, all other Python codes in the process will be hung.
                py::gil_scoped_release release;
                ok = worker_zenoh_bridge().read_owned(stream_id, timeout_ms, data);
            }
            if (!ok) return py::none();
            const auto bytes = data.view();
            return py::bytes(bytes.data(), bytes.size());
        },
        py::arg("stream_id"), py::arg("timeout_ms") = 1000);

    m.def(
        "pending_count",
        [](const std::string& stream_id) { return worker_zenoh_bridge().pending_count(stream_id); },
        py::arg("stream_id"));

    // Collaboration cancels queries. Only one atomic reading, no system call, can be placed in a tight cycle.
    m.def("is_cancelled", []() { return worker_is_cancelled(); });

    // -------------------------------------------------------------------------
    // Blob access: input by bottom mark, output added in the order in which it is called
    //
    // Data arriving by primary byte via conduit (see worker_pipe_codec.hpp), only here
    // C++ buffer and Python bytes convert once, not do base64.
    // -------------------------------------------------------------------------

    m.def("blob_count", []() { return worker_blob_store().input_count(); });

    m.def(
        "blob_meta",
        [](size_t index) -> py::object {
            std::string name, mime, source_port;
            std::vector<int64_t> shape;
            int64_t ts = 0;
            size_t size = 0;
            if (!worker_blob_store().get_input_meta(index, name, mime, shape, ts, size,
                                                    source_port)) {
                return py::none();
            }
            py::dict d;
            d["name"] = name;
            d["mime_type"] = mime;
            d["shape"] = shape;
            d["timestamp_us"] = ts;
            d["size"] = size;
            d["port"] = source_port;  // Source port name (blob by port route)
            return std::move(d);
        },
        py::arg("index"),
        // If you take only metadata and don't copy them: you can read size/shape in the primitive and decide whether you want to read it or not.
        // 100 MB's blob does not have to move into the Python pile for a glimpse of shape.
        "取入参 blob 的元数据（不含数据），越界返回 None");

    m.def(
        "blob_data",
        [](size_t index) -> py::object {
            py::object result = py::none();
            bool found = worker_blob_store().with_input_data(
                index, [&result](const uint8_t* p, size_t n) {
                    // bytes: Data will not be removed by clear during loan.
                    // Here, a copy is bound to happen (Python bytes owns its own buffer).
                    // But only once -- twice if you take a copy of the Blob and then turn the bytes.
                    result = py::bytes(reinterpret_cast<const char*>(p), n);
                });
            if (!found) return py::none();
            return result;
        },
        py::arg("index"), "取入参 blob 的数据（bytes），越界返回 None");

    m.def(
        "add_return_blob",
        [](const py::bytes& data, const std::string& name, const std::string& mime,
           const std::vector<int64_t>& shape, int64_t timestamp_us,
           const std::string& port) {
            // Remove buffer pointer while holding GIL; no access to Python object memory after GIL is released
            char* buf = nullptr;
            ssize_t len = 0;
            if (PYBIND11_BYTES_AS_STRING_AND_SIZE(data.ptr(), &buf, &len) != 0) {
                throw std::runtime_error("Failed to read bytes payload");
            }

            r2r::Blob b;
            b.name = name;
            b.mime_type = mime;
            b.shape = shape;
            b.timestamp_us = timestamp_us;
            b.source_port = port;  // Producer output port name for blob route.
            b.data.assign(reinterpret_cast<const uint8_t*>(buf),
                          reinterpret_cast<const uint8_t*>(buf) + len);

            worker_blob_store().add_return_blob(std::move(b));
            return true;
        },
        py::arg("data"), py::arg("name") = "", py::arg("mime_type") = "",
        py::arg("shape") = std::vector<int64_t>{}, py::arg("timestamp_us") = 0,
        py::arg("port") = "",
        "追加一个返回 blob，随结果帧回传给 daemon");

    m.def("return_blob_count", []() { return worker_blob_store().return_count(); });

    // -------------------------------------------------------------------------
    // Time after correction
    //
    // synchronise cluster time only for offset, Python could not reach the primitive in the daemon process -
    // They can only use time.time(), which is an uncorrected system clock.
    // Only the C++ side is set up, which is exactly the time stamp of the Python language in the production of business data.
    //
    // Reads as a single atom load, unsystematic call, which can be placed in a tight cycle.
    // Do not release GIL: these calls are not blocked, but are released two more times.
    // -------------------------------------------------------------------------

    m.def("time_us", []() { return worker_time_us(); },
          "校正后的当前时间（微秒，Unix epoch）");

    m.def("time_offset_us", []() { return worker_time_offset_us(); },
          "当前时间偏移（微秒）");

    // On the other hand, the Python side distinction between "firing to zero" and "mechanism is not available".
    // Without it, the time_us() silently degenerates into an uncorrected system clock.
    m.def("time_available", []() { return worker_time_available(); },
          "是否挂接了时间偏移共享槽位");

    m.def("get_stats", []() {
        auto s = worker_zenoh_bridge().get_stats();
        py::dict d;
        d["publishers"] = s.publishers;
        d["subscribers"] = s.subscribers;
        d["messages_published"] = s.messages_published;
        d["messages_received"] = s.messages_received;
        d["bytes_published"] = s.bytes_published;
        d["bytes_received"] = s.bytes_received;
        // shm_dropped is the direct proof of slow consumers: the frame is thrown out of the loop and the frame is checked out first.
        d["shm_publishers"] = s.shm_publishers;
        d["shm_subscribers"] = s.shm_subscribers;
        d["shm_dropped"] = s.shm_dropped;
        d["queued_messages"] = s.queued_messages;
        d["queued_bytes"] = s.queued_bytes;
        d["queue_dropped"] = s.queue_dropped;
        return d;
    });

    m.def("input_queue_stats", []() {
        py::dict result;
        for (const auto& [id, s] : worker_zenoh_bridge().input_queue_stats()) {
            py::dict d;
            d["messages"] = s.messages;
            d["bytes"] = s.bytes;
            d["dropped"] = s.dropped;
            d["dropped_bytes"] = s.dropped_bytes;
            d["oversized"] = s.oversized;
            d["high_water_messages"] = s.high_water_messages;
            d["high_water_bytes"] = s.high_water_bytes;
            d["oldest_age_ms"] = s.oldest_age_ms;
            result[py::str(id)] = d;
        }
        return result;
    });

    // -------------------------------------------------------------------------
    // Signal route by API
    // -------------------------------------------------------------------------
    m.def("emit_signal",
        [](const std::string& session_id,
           const std::string& step_id,
           const std::string& signal_name,
           const py::dict& data) {
            // Construct Signal Message
            // Signal topic format : r2r/signal/{session_id}/{step_id}/{signal_name}
            std::string topic = "r2r/signal/" + session_id + "/" + step_id + "/" + signal_name;

            // Convert Python dict to JSON string
            py::object json_module = py::module_::import("json");
            py::object dumps = json_module.attr("dumps");
            std::string json_str = signal_wire(session_id, step_id, signal_name, nlohmann::json::parse(std::string(py::str(dumps(data))))).dump();

            bool ok = false;
            bool use_shm = false;
            {
                py::gil_scoped_release release;
                auto& bridge = worker_zenoh_bridge();

                // Policy: Prioritize shared memory, back to Zenoh if failure occurs
                // Control signals require broadcast delivery to the scheduler and
                // every subscribed Worker. A shared destructive queue loses fan-out.
                if (!ok) {
                    std::string stream_id = topic;
                    std::string err;

                    // First state that publisher will not be misreported.
                    if (!bridge.declare_publisher(stream_id, topic, &err)) {
                        spdlog::warn("[WorkerZenoh] emit_signal: failed to declare publisher for {}: {}",
                                    topic, err);
                        ok = false;
                    } else {
                        // Send a signal.
                        ok = bridge.publish(stream_id, json_str.data(), json_str.size(), &err);
                        if (ok) {
                            use_shm = false;
                            spdlog::debug("[WorkerZenoh] emit_signal: sent via Zenoh, signal '{}'", signal_name);
                        } else {
                            spdlog::warn("[WorkerZenoh] emit_signal: publish failed for {}: {}",
                                        topic, err);
                        }
                    }
                }

                // Recording statistical information
                if (ok) {
                    r2r::core::SignalStatistics::instance().record_emit(signal_name, use_shm);
                }
            }
            return ok;
        },
        py::arg("session_id"), py::arg("step_id"), py::arg("signal_name"), py::arg("data"));

    // -------------------------------------------------------------------------
    // Source log by-pass (probe command)
    //
    // Simulates emit_signal, but ** only takes Zenoh**, does not touch SHM signal queue: SHM takes the / time sequence
    // Semantic, log does not need to and should not contaminate that path. topic is independent of r2r/task/log/{session}/{step}.
    // Logs generated from permanent tasks (execute does not return, call cancellation) are sent in real time - this is the only one
    // The path to return without semi-dual work pipe or execute. The failure of the launch silently downgrades in no way affects the logic of the primitive.
    // -------------------------------------------------------------------------
    m.def("emit_log",
        [](const std::string& session_id,
           const std::string& step_id,
           const std::string& level,
           const std::string& primitive,
           const std::string& message,const std::string& metadata) {
            std::string topic = "r2r/task/log/" + session_id + "/" + step_id;

            // Constructed as nlohmann, automatically handles / transliteration of quotes in messages.
            nlohmann::json payload;
            payload["level"] = level;
            payload["message"] = message;
            payload["primitive"] = primitive;
            payload["step_id"] = step_id;
            payload["session_id"] = session_id;
            payload["timestamp_us"] = worker_time_us();
            if(!metadata.empty()) {
                if(const auto* uid=std::getenv("R2R_NODE_UUID"))payload["node_uid"]=uid;
                const auto details=nlohmann::json::parse(metadata);
                if(details.is_object())for(const auto* key:{"invocation_id","parent_id","batch_id","instance_id","generation","service_id","attempt"})
                    if(details.contains(key))payload[key]=details[key];
            }
            std::string json_str = payload.dump();

            bool ok = false;
            {
                py::gil_scoped_release release;
                auto& bridge = worker_zenoh_bridge();
                std::string stream_id = topic;
                std::string err;
                // Declare_publicher, etc., repeats every log of a permanent assignment only once.
                if (!bridge.declare_publisher(stream_id, topic, &err)) {
                    spdlog::warn("[WorkerZenoh] emit_log: declare_publisher failed for {}: {}",
                                 topic, err);
                } else {
                    ok = bridge.publish(stream_id, json_str.data(), json_str.size(), &err);
                    if (!ok) {
                        spdlog::warn("[WorkerZenoh] emit_log: publish failed for {}: {}", topic, err);
                    }
                }
            }
            return ok;
        },
        py::arg("session_id"), py::arg("step_id"), py::arg("level"),
        py::arg("primitive"), py::arg("message"),py::arg("metadata")="");

    m.def("subscribe_signal",
        [](const std::string& signal_topic) -> bool {
            auto& bridge = worker_zenoh_bridge();
            std::string err;
            bool ok;
            {
                py::gil_scoped_release release;
                ok = bridge.subscribe_signal(signal_topic, &err);
            }
            if (!ok) {
                spdlog::warn("[WorkerZenoh] subscribe_signal failed: {}", err);
            }
            return ok;
        },
        py::arg("signal_topic"));

    m.def("set_signal_session",
        [](const std::string& session_id) {
            auto& bridge = worker_zenoh_bridge();
            bridge.set_signal_session(session_id);
            spdlog::debug("[WorkerZenoh] set_signal_session: session_id='{}'", session_id);
        },
        py::arg("session_id"),
        "Set the current signal session ID for shared memory signal queue");

    m.def("wait_signal",
        [](const std::string& signal_name, int timeout_ms) -> py::object {
            auto& bridge = worker_zenoh_bridge();

            // Construct subscription to topic
            // Note: This needs to get session_id and from_step_id somewhere.
            // Temporary scheme: Subscription to wildcard topic, receiving any signal sent to the current step
            // Complete realization requires Python side-to-side session_id

            std::string signal_data;
            bool success;
            {
                py::gil_scoped_release release;
                success = bridge.wait_signal(signal_name, timeout_ms, &signal_data);
            }

            if (!success) {
                // Timeout or Failed, Return None
                return py::none();
            }

            // Parsing JSON data and constructing a return value
            try {
                py::object json_module = py::module_::import("json");
                py::object loads = json_module.attr("loads");
                py::object data_obj = loads(signal_data);

                // Construct Back Dictionary
                py::dict result;
                result["data"] = data_obj;

                py::dict metadata;
                metadata["from_step"] = "unknown";  // TODO: Extract from topic
                metadata["timestamp_us"] = 0;       // TODO: Use actual time stamp
                metadata["signal_name"] = signal_name;
                result["metadata"] = metadata;

                return result;
            } catch (const std::exception& e) {
                spdlog::error("[WorkerZenoh] wait_signal: failed to parse JSON: {}", e.what());
                return py::none();
            }
        },
        py::arg("signal_name"), py::arg("timeout_ms") = -1);

    // -------------------------------------------------------------------------
    // Signal statistics API
    // -------------------------------------------------------------------------
    m.def("get_signal_stats",
        [](const std::string& signal_name) -> py::dict {
            py::gil_scoped_release release;
            auto stats = r2r::core::SignalStatistics::instance().get_stats(signal_name);

            py::gil_scoped_acquire acquire;
            py::dict result;
            result["signal_name"] = signal_name;
            result["emit_count"] = stats.emit_count.load();
            result["receive_count"] = stats.receive_count.load();
            result["timeout_count"] = stats.timeout_count.load();
            result["drop_count"] = stats.drop_count.load();
            result["avg_latency_us"] = stats.avg_latency_us();
            result["min_latency_us"] = stats.min_latency_us.load();
            result["max_latency_us"] = stats.max_latency_us.load();
            result["shm_count"] = stats.shm_count.load();
            result["zenoh_count"] = stats.zenoh_count.load();

            return result;
        },
        py::arg("signal_name"),
        "Get statistics for a specific signal");

    m.def("get_all_signal_stats",
        []() -> py::list {
            py::gil_scoped_release release;
            auto all_stats = r2r::core::SignalStatistics::instance().get_all_stats();

            py::gil_scoped_acquire acquire;
            py::list result;

            for (const auto& stats : all_stats) {
                py::dict stat_dict;
                stat_dict["signal_name"] = stats.signal_name;
                stat_dict["emit_count"] = stats.emit_count.load();
                stat_dict["receive_count"] = stats.receive_count.load();
                stat_dict["timeout_count"] = stats.timeout_count.load();
                stat_dict["drop_count"] = stats.drop_count.load();
                stat_dict["avg_latency_us"] = stats.avg_latency_us();
                stat_dict["min_latency_us"] = stats.min_latency_us.load();
                stat_dict["max_latency_us"] = stats.max_latency_us.load();
                stat_dict["shm_count"] = stats.shm_count.load();
                stat_dict["zenoh_count"] = stats.zenoh_count.load();

                result.append(stat_dict);
            }

            return result;
        },
        "Get statistics for all signals");

    m.def("print_signal_stats",
        []() {
            py::gil_scoped_release release;
            r2r::core::SignalStatistics::instance().print_stats();
        },
        "Print signal statistics to log");

    m.def("reset_signal_stats",
        [](const std::string& signal_name = "") {
            py::gil_scoped_release release;
            if (signal_name.empty()) {
                r2r::core::SignalStatistics::instance().reset();
            } else {
                r2r::core::SignalStatistics::instance().reset(signal_name);
            }
        },
        py::arg("signal_name") = "",
        "Reset signal statistics (all if signal_name is empty)");
}

extern "C" PyObject* worker_zenoh_module_init() {
    try {
        auto m = py::module_::create_extension_module("r2r_worker_zenoh", nullptr,
                                                     &g_worker_zenoh_module_def);
        init_worker_zenoh_module(m);
        return m.ptr();
    } catch (const std::exception& e) {
        PyErr_SetString(PyExc_ImportError, e.what());
        return nullptr;
    }
}

}  // namespace

#ifdef R2R_WORKER_ZENOH_EXTENSION
// As an entry to the ros2_r2r_bridge when building the generic extension module; the Worker embedded path does not go here
extern "C" PYBIND11_EXPORT PyObject* PyInit_r2r_worker_zenoh() { return worker_zenoh_module_init(); }
#endif

void register_worker_zenoh_module() {
    // The interpreter has been initialised and therefore uses a path other than the PyImport_AppendInittab:
    // Directly construct the module object and plug it into sys.modules so that the subsequent import can be hit
    if (Py_IsInitialized() == 0) {
        spdlog::error("[WorkerZenoh] register_worker_zenoh_module: interpreter not initialized");
        return;
    }

    PyObject* mod = worker_zenoh_module_init();
    if (!mod) {
        spdlog::error("[WorkerZenoh] Failed to create r2r_worker_zenoh module");
        PyErr_Print();
        return;
    }

    PyObject* sys_modules = PyImport_GetModuleDict();  // Quote
    if (PyDict_SetItemString(sys_modules, "r2r_worker_zenoh", mod) != 0) {
        spdlog::error("[WorkerZenoh] Failed to insert module into sys.modules");
        PyErr_Print();
        Py_DECREF(mod);
        return;
    }
    Py_DECREF(mod);  // sys.modules already holds references

    spdlog::info("[WorkerZenoh] r2r_worker_zenoh module registered");
}

}  // namespace r2r::core
