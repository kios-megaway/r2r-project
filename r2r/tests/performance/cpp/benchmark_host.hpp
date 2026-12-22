#pragma once
#include <r2r/core/native_rpc.hpp>
#include <cstdlib>
#include <map>
#include <r2r/core/msg_types.hpp>
#include <r2r/core/native_message_codec.hpp>
#include <r2r/core/worker_zenoh_bridge.hpp>
#include <r2r/primitive.hpp>

// Standalone host for the public SDK. Calls the same codecs and bridge as
// native_worker.cpp; it omits Daemon startup, task dispatch and stream
// planning.
class BenchmarkHost {
public:
  using Json = r2r::Json;
  r2r::core::WorkerZenohBridge bridge;
  std::atomic<bool> stopped{false};
  r2r_host_v1 abi{
      R2R_PRIMITIVE_ABI_VERSION, sizeof(r2r_host_v1), this, call, release,
      R2R_HOST_CAP_TOPIC_VALUE | R2R_HOST_CAP_RPC_VALUE | R2R_HOST_CAP_VALUE_ARGS | R2R_HOST_CAP_LOCAL_RPC,  value_call};
  explicit BenchmarkHost(const std::string &endpoint, bool server,
                         bool binary = true) {
    if (!binary)
      abi.capabilities = 0;
    Json config = {{"mode", server ? "peer" : "client"},
                   {"scouting",
                    {{"multicast", {{"enabled", false}}},
                     {"gossip", {{"enabled", false}}},
                     {"delay", 0}}}};
    config[server ? "listen" : "connect"] = {
        {"endpoints", Json::array({endpoint})}};
    std::string error;
    if (!bridge.open(config.dump(), &error))
      throw std::runtime_error(error);
  }
  ~BenchmarkHost() { bridge.close(); }

private:
  std::map<std::string, std::string> types_;
  static void release(r2r_buffer_v1 buffer) {
    std::free(const_cast<uint8_t *>(buffer.data));
  }
  static void result(const void *data, size_t size, r2r_buffer_v1 *output) {
    auto *ptr = static_cast<uint8_t *>(std::malloc(size ? size : 1));
    if (!ptr)
      throw std::bad_alloc();
    if (size)
      std::memcpy(ptr, data, size);
    *output = {ptr, size};
  }
  static void text(const std::string &value, r2r_buffer_v1 *output) {
    result(value.data(), value.size(), output);
  }
  static int call(void *self, const char *operation, const char *arguments,
                  const uint8_t *data, size_t size,
                  r2r_buffer_v1 *output) noexcept {
    try {
      return static_cast<BenchmarkHost *>(self)->dispatch(
          operation, Json::parse(arguments), data, size, output);
    } catch (const std::exception &error) {
      try {
        text(error.what(), output);
      } catch (...) {
      }
      return -1;
    }
  }
  static int value_call(void *self, const char *operation, const char *args,
                        const r2r_value_v1 *input,
                        r2r_value_receiver_v1 receiver, void *context,
                        r2r_buffer_v1 *output) noexcept {
    try {
      auto decoded=r2r::detail::decode_value_call(args,input);
      auto& host=*static_cast<BenchmarkHost*>(self);
      if(std::strncmp(operation,"ros_rpc_",8)==0)
        return r2r::core::native_value_rpc(host.bridge,operation,decoded.args,decoded.payload,receiver,context);
      return host.dispatch(operation,decoded.args,nullptr,0,output,decoded.payload,receiver,context);
    } catch (const std::exception &e) {
      try {
        text(e.what(), output);
      } catch (...) {
      }
      return -1;
    }
  }
  int dispatch(const std::string &op, const Json &args, const uint8_t *data,
               size_t size, r2r_buffer_v1 *output,
               const r2r_value_v1 *input_value = nullptr,
               r2r_value_receiver_v1 receiver = nullptr,
               void *receiver_context = nullptr) {
    using namespace r2r::core;
    std::string error;
    if (op == "cancelled") {
      text(stopped ? "1" : "0", output);
      return 1;
    }
    if (op == "ros_interface_hash") {
      text(ros_interface_hash(args.at("type")), output);
      return 1;
    }
    if (op.rfind("ros_rpc_", 0) == 0) {
      const std::string key = args.at("key");
      if (op == "ros_rpc_declare") {
        if (!bridge.declare_rpc(key, "", args.value("max_pending", 64), &error))
          throw std::runtime_error(error);
        return 1;
      }
      if (op == "ros_rpc_undeclare") {
        bridge.undeclare_rpc(key);
        return 1;
      }
      if (op == "ros_rpc_query") {
        std::string reply;
        if (!bridge.query_rpc(
                key, std::string(reinterpret_cast<const char *>(data), size),
                args.value("timeout_ms", 15000), reply, "", &error))
          throw std::runtime_error(error);
        text(reply, output);
        return 1;
      }
      if (op == "ros_rpc_receive") {
        WorkerZenohBridge::RpcMessage message;
        if (!bridge.receive_rpc(key, args.value("timeout_ms", 100), message))
          return 0;
        text(Json({{"id", message.id},
                   {"request", Json::parse(message.payload)}})
                 .dump(),
             output);
        return 1;
      }
      if (op == "ros_rpc_reply")
        return bridge.reply_rpc(
                   key, args.at("id"),
                   std::string(reinterpret_cast<const char *>(data), size))
                   ? 1
                   : 0;
    }
    if (op == "topic_stats") {
      Json queues = Json::object();
      for (const auto& [id, stats] : bridge.input_queue_stats())
        queues[id] = {{"messages", stats.messages}, {"bytes", stats.bytes}, {"dropped", stats.dropped},
                      {"oversized", stats.oversized}};
      text(queues.dump(), output);
      return 1;
    }
    const std::string topic = args.at("topic"), input = "topic:in:" + topic,
                      output_id = "topic:out:" + topic,
                      key = "r2r/pubsub/" + topic;
    if (op == "topic_advertise") {
      if (!bridge.advertise_topic(output_id, key, args.at("congestion_control"), &error))
        throw std::runtime_error(error);
      return 1;
    }
    if (op == "topic_subscribe") {
      WorkerZenohBridge::StreamOptions options;
      options.queue_max_messages = args.at("queue_max_messages");
      options.queue_max_bytes = args.at("queue_max_bytes");
      const auto policy = args.at("overflow_policy");
      if (policy == "latest")
        options.overflow_policy = WorkerZenohBridge::OverflowPolicy::Latest;
      else if (policy == "drop_newest")
        options.overflow_policy = WorkerZenohBridge::OverflowPolicy::DropNewest;
      if (!bridge.declare_subscriber(input, key, options, &error))
        throw std::runtime_error(error);
      types_[topic] = args.value("type", std::string());
      return 1;
    }
    if (op == "topic_unsubscribe") {
      bridge.undeclare(input);
      types_.erase(topic);
      return 1;
    }
    if (op == "topic_publish" || op == "topic_publish_raw") {
      std::vector<uint8_t> encoded;
      if (op == "topic_publish") {
        encoded = input_value?encode_native_topic_value(args.at("type"),input_value)
                             :encode_native_topic_message(args.at("type"),Json::parse(data,data+size));
        data = encoded.data();
        size = encoded.size();
      }
      if (!bridge.declare_publisher(output_id, key, &error) ||
          !bridge.publish(output_id, reinterpret_cast<const char *>(data), size,
                          &error))
        throw std::runtime_error(error);
      return 1;
    }
    if (op == "topic_receive" || op == "topic_receive_raw") {
      WorkerZenohBridge::ReceivedData received;
      if (!bridge.read_owned(input, args.value("timeout_ms", 1000), received))
        return 0;
      const auto bytes = received.view();
      if (op == "topic_receive_raw")
        result(bytes.data(), bytes.size(), output);
      else {
        if(receiver)receive_native_topic_value(types_.at(topic),bytes,{},receiver,receiver_context);
        else text(decode_native_topic_message(types_.at(topic),bytes,{}).dump(),output);
      }
      return 1;
    }
    throw std::runtime_error("Unsupported benchmark host operation: " + op);
  }
};
