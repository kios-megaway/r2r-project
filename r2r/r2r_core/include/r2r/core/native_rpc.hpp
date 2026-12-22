#pragma once
#include <r2r/core/native_rpc_codec.hpp>
#include <r2r/core/worker_zenoh_bridge.hpp>
#include <r2r/detail/topic_value.hpp>
#include <cstring>
#include <string>
#include <string_view>

namespace r2r::core {
inline int native_value_rpc(WorkerZenohBridge& bridge,const std::string& op,const nlohmann::json& args,
                            const r2r_value_v1* input,r2r_value_receiver_v1 receiver,void* context) {
    using Json=nlohmann::json;
    const auto key=args.at("key").get<std::string>();
    const auto accept=[&](const r2r_value_v1* value) {
        if(receiver && receiver(context,value)<0)throw std::runtime_error("RPC value receiver failed");
        return 1;
    };
    std::string error;
    Json response=Json::object();
    if(op=="ros_rpc_query") {
        std::string reply;
        auto payload=encode_native_rpc(input,args.value("encoding",std::string()));
        const bool ok=args.contains("local_endpoint") && args.at("local_endpoint").is_object()
            ?bridge.query_rpc_local(key,payload,args.value("timeout_ms",3000),reply,args.at("local_endpoint"),args.value("secret_file",std::string()),&error)
            :bridge.query_rpc(key,payload,args.value("timeout_ms",3000),reply,args.value("secret_file",std::string()),&error);
        if(!ok)throw std::runtime_error(error);
        if(native_rpc_packed(reply)) {
            native_rpc_detail::ValueReader view(reply);
            return accept(view.get());
        }
        response=decode_native_rpc(reply);
    } else if(op=="ros_rpc_receive") {
        WorkerZenohBridge::RpcMessage message;
        if(!bridge.receive_rpc(key,args.value("timeout_ms",100),message))return 0;
        if(native_rpc_packed(message.payload)) {
            native_rpc_detail::ValueReader view(message.payload);
            r2r_value_v1 fields[3]{};
            fields[0].name="id";fields[0].name_size=2;fields[0].kind=R2R_VALUE_UINT;fields[0].scalar=message.id;
            fields[1]=*view.get();fields[1].name="request";fields[1].name_size=7;
            fields[2].name="encoding";fields[2].name_size=8;fields[2].kind=R2R_VALUE_STRING;fields[2].data="msgpack";fields[2].size=7;
            r2r_value_v1 envelope{};envelope.kind=R2R_VALUE_OBJECT;envelope.data=fields;envelope.size=3;
            return accept(&envelope);
        }
        response["id"]=message.id;response["request"]=decode_native_rpc(message.payload);response["encoding"]="json";
    } else if(op=="ros_rpc_reply") {
        return bridge.reply_rpc(key,args.at("id").get<uint64_t>(),encode_native_rpc(input,args.value("encoding",std::string())))?1:0;
    } else if(op=="ros_rpc_declare") {
        if(!bridge.declare_rpc(key,args.value("secret_file",std::string()),args.value("max_pending",64),&error,args.value("local",false)))
            throw std::runtime_error(error);
    } else if(op=="ros_rpc_local_endpoint")response=bridge.local_rpc_address(key);
    else if(op=="ros_rpc_undeclare")bridge.undeclare_rpc(key);
    else throw std::runtime_error("unsupported RPC operation");
    r2r::detail::TopicValueView view(response);
    return accept(view.get());
}
} // namespace r2r::core
