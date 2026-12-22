#include <r2r/core/native_rpc.hpp>
#include "r2r/core/signal_wire.hpp"
#include <r2r/core/native_primitive.hpp>
#include <r2r/core/memory_client.hpp>
#include <r2r/core/memory_store.hpp>
#include <r2r/core/native_message_codec.hpp>
#include <r2r/core/topic_buffer_pool.hpp>
#include <r2r/core/worker_cancel.hpp>
#include <r2r/core/worker_time.hpp>
#include <r2r/core/worker_cpu_affinity.hpp>
#include <r2r/core/cpu_affinity_policy.hpp>
#include <r2r/core/worker_pipe_codec.hpp>
#include <r2r/core/worker_zenoh_bridge.hpp>
#include <r2r/primitive_abi.h>
#include <r2r/detail/topic_value.hpp>
#include <r2r/arbitration.hpp>
#include <dlfcn.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <atomic>
#include <deque>
#include <regex>
#include <openssl/rand.h>
#include <r2r/core/request_contract.hpp>
#include <r2r/core/msg_types.hpp>
#include <stdexcept>
#include <spdlog/spdlog.h>
namespace r2r::core {
namespace {
using Json=nlohmann::json;
void buffer(const void* data,size_t size,r2r_buffer_v1* out) {
    auto p=new uint8_t[size]; if(size) std::memcpy(p,data,size); *out={p,size};
}
void text_buffer(const std::string& text,r2r_buffer_v1* out) { buffer(text.data(),text.size(),out); }
void free_buffer(r2r_buffer_v1 b) { delete[] b.data; }
class Module {
public:
    explicit Module(const NativePackage& package) {
        handle_=::dlopen(package.library.c_str(),RTLD_NOW|RTLD_LOCAL);
        if(!handle_) throw std::runtime_error(::dlerror());
        try {
            auto entry=reinterpret_cast<r2r_plugin_entry_v1>(::dlsym(handle_,"r2r_get_plugin_v1"));
            if(!entry) throw std::runtime_error("missing r2r_get_plugin_v1 (rebuild using R2RPrimitiveSDK)");
            api=entry();
            if(!api || api->abi_version!=1 || api->struct_size<R2R_PLUGIN_V1_BASE_SIZE) throw std::runtime_error("incompatible plugin ABI");
            if(!api->primitive_id || package.spec.id!=api->primitive_id) throw std::runtime_error("plugin id differs from package manifest");
            if(!api->create || !api->init || !api->execute || !api->cleanup || !api->destroy || !api->release)
                throw std::runtime_error("incomplete plugin entry");
            declaration_=std::make_unique<PrimitiveSpec>(derive_declaration(package));
            declaration_json=declaration_->to_json();
        } catch(...) { ::dlclose(handle_); handle_=nullptr; throw; }
    }
    uint64_t capabilities() const {
        return api->struct_size>=R2R_PLUGIN_V1_HANDLER_SIZE?api->capabilities: R2R_NATIVE_CAP_EXECUTE;
    }
    const PrimitiveSpec& declaration() const { return *declaration_; }
    PrimitiveSpec derive_declaration(const NativePackage& package) const {
        auto spec=package.spec.to_json();
        const bool serve=capabilities() & R2R_NATIVE_CAP_SERVE;
        const bool arbitrate=capabilities() & R2R_NATIVE_CAP_ARBITRATE;
        for (const auto& field : {std::pair<const char*,bool>{"supports_service",serve},{"supports_arbitration",arbitrate}})
            if(package.manifest.contains(field.first) && package.manifest[field.first]!=field.second)
                throw std::runtime_error(std::string(field.first)+" does not match the native implementation");
        if(serve || arbitrate) {
            if(!api->invoke || !api->configure || !api->setup || !api->teardown)
                throw std::runtime_error("incomplete native handler ABI");
            spec["supports_service"]=serve; spec["supports_arbitration"]=arbitrate;
            if(serve) {
                if(package.manifest.contains("operation_protocol") && package.manifest["operation_protocol"]!="r2r.operation.v1")
                    throw std::runtime_error("serve() requires r2r.operation.v1");
                spec["operation_protocol"]="r2r.operation.v1";
            }
            if(arbitrate) {
                if(package.manifest.contains("arbitration_protocol") && package.manifest["arbitration_protocol"]!="r2r.arbitration.v1" && package.manifest["arbitration_protocol"]!="r2r.arbitration.v2")
                    throw std::runtime_error("unsupported arbitration protocol");
                spec["arbitration_protocol"]=package.manifest.value("arbitration_protocol",std::string("r2r.arbitration.v1"));
                if(spec["arbitration_protocol"]=="r2r.arbitration.v2" && !(capabilities() & R2R_NATIVE_CAP_ARBITRATION_V2))
                    throw std::runtime_error("native plugin lacks arbitration v2 SDK capability; rebuild with a v2-capable SDK");
            }
        } else if(package.manifest.contains("operation_protocol") || package.manifest.contains("arbitration_protocol")) throw std::runtime_error("handler protocol requires serve() or arbitrate()");
        const auto scheduling=spec.value("scheduling",Json::object());
        if(scheduling.value("replica_safe",false)) {
            const auto stream=scheduling.value("stream",Json::object());
            if(!stream.empty() && !stream.contains("processing") && !(capabilities() & R2R_NATIVE_CAP_STREAM))
                throw std::runtime_error("scheduled Stream requires stream.processing with execute()/serve(), or process_stream()");
            if(stream.value("input_mode",std::string())=="broadcast" && !(capabilities() & R2R_NATIVE_CAP_STREAM_AGGREGATE))
                throw std::runtime_error("broadcast streams require aggregate_stream_results()");
            if((capabilities() & (R2R_NATIVE_CAP_STREAM|R2R_NATIVE_CAP_STREAM_AGGREGATE)) &&
                (api->struct_size<sizeof(r2r_plugin_v1) || !api->stream))
                throw std::runtime_error("incomplete native Stream ABI");
            if(stream.contains("processing"))for(const auto* direction:{"inputs","outputs"}) {
                const auto ports=spec.value(direction,Json::array());
                if(ports.size()!=1 || ports[0].value("method",std::string("stream"))!="stream")
                    throw std::runtime_error("scheduled Stream requires one input and one output Stream port");
            }
            if(!serve && !(scheduling.value("stream",Json::object()).contains("processing") && (capabilities() & R2R_NATIVE_CAP_EXECUTE)))
                throw std::runtime_error("replica_safe requires serve() or Stream processing execute()");
            if(spec.value("execution",Json::object()).value("side_effects",Json())!=Json::array())
                throw std::runtime_error("replica_safe requires execution.side_effects=[]");
            if(scheduling.value("stateful_handoff",false)) {
                if(api->struct_size<R2R_PLUGIN_V1_STATE_SIZE || !(capabilities() & R2R_NATIVE_CAP_STATE) || !api->state)
                    throw std::runtime_error("stateful replicas require export_state() and import_state()");
                if(scheduling.value("state_model",std::string())=="mergeable" && !(capabilities() & R2R_NATIVE_CAP_MERGE_STATE))
                    throw std::runtime_error("mergeable replicas require export_delta() and merge_state()");
            }
        }
        return PrimitiveSpec::from_json(spec);
    }
    ~Module() { try { clear(); } catch(const std::exception& e) { spdlog::error("Native cleanup failed: {}",e.what()); } if(handle_) ::dlclose(handle_); }
    std::string take(r2r_buffer_v1 b) {
        std::string value;
        try { if(b.size) value.assign(reinterpret_cast<const char*>(b.data),b.size); }
        catch(...) { api->release(b); throw; }
        api->release(b); return value;
    }
    void check(int status,r2r_buffer_v1 b) { auto error=take(b); if(status<0) throw std::runtime_error(error.empty()?"native plugin failed":error); }
    void initialize(const Json& config) {
        if(cleanup_failed) throw std::runtime_error("previous cleanup failed; recycle the Worker");
        if(instance && (config.is_null() || config==config_)) return;
        clear();
        auto actual=config.is_null()?Json::object():config;
        r2r_buffer_v1 error{}; instance=api->create(&error);
        if(!instance) { auto message=take(error); throw std::runtime_error("native create failed: "+message); }
        api->release(error);
        auto text=actual.dump(); error={};
        try { int status=api->init(instance,text.c_str(),&error); check(status,error); config_=actual; }
        catch(...) { try { clear(); } catch(...) {} throw; }
    }
    void clear() {
        if(!instance) return;
        auto value=instance; instance=nullptr; config_=nullptr;
        r2r_buffer_v1 error{};
        int status=api->cleanup(value,&error); api->destroy(value); check(status,error);
    }
    const r2r_plugin_v1* api=nullptr;
    void* instance=nullptr;
    bool cleanup_failed=false;
    Json declaration_json;
private:
    std::unique_ptr<PrimitiveSpec> declaration_;
    void* handle_=nullptr;
    Json config_;
};
class Host {
public:
    WorkerZenohBridge bridge;
    bool opened=false;
    std::mutex open_mutex, blobs_mutex, topic_mutex;
    Json request,params;
    std::vector<r2r::Blob> input,output;
    std::set<std::string> inputs,outputs;
    std::set<std::string> debug_mirrors;
    std::map<std::string,std::string> input_types, output_types;
    std::map<std::string,std::string> topic_types;
    std::string session,step;
    std::function<bool()> request_cancelled;
    std::function<void(const Json&)> status_report;
    const Json* declaration=nullptr;
    r2r_host_v1 api{1,sizeof(r2r_host_v1),this,call,free_buffer,R2R_HOST_CAP_TOPIC_VALUE | R2R_HOST_CAP_RPC_VALUE | R2R_HOST_CAP_VALUE_ARGS | R2R_HOST_CAP_LOCAL_RPC,value_call};
    void open() {
        std::lock_guard<std::mutex> lock(open_mutex);
        std::string error;
        if(!opened) {
            const char* config=std::getenv("R2R_ZENOH_CONFIG");
            if(!bridge.open(config?config:"{}",&error)) throw std::runtime_error(error);
        }
        // Native requests release their signal subscriptions after execute().
        // Restore before emit too, so emit-then-wait works on every invocation.
        if(!bridge.subscribe_signal("r2r/signal/**",&error)) throw std::runtime_error(error);
        opened=true;
    }
    void begin(const WorkerPipeMessage& message) {
        request_cancelled={}; status_report={};
        request=message.header; params=Json::parse(request.value("params_json","{}"));
        input=message.blobs; output.clear(); inputs.clear(); outputs.clear();debug_mirrors.clear();
        const bool debug=params.value("__debug_trace",false);
        api.call=debug?debug_call:call;
        session=request.value("session_id",""); step=request.value("step_id","");
        bridge.set_signal_session(session);
        auto tunnels=params.value("__tunnels",Json::object());
        if(!tunnels.empty()) open();
        for(auto& item:tunnels.items()) {
            auto& c=item.value(); auto key=item.key();
            auto direction=c.value("direction",key.rfind("in:",0)==0?"input":"output");
            auto colon=key.find(':'); auto port=c.value("primitive_port",colon==std::string::npos?key:key.substr(colon+1));
            WorkerZenohBridge::StreamOptions options;
            if(c.value("type","")=="shm") options.transport=WorkerZenohBridge::Transport::SHM;
            if(direction=="input") options.consumer_id=c.value("__consumer_id","");
            else options.expected_consumers=c.value("__expected_consumers",std::vector<std::string>{});
            std::string error;
            bool ok;
            if(direction=="input") { inputs.insert(port); ok=bridge.declare_subscriber("in:"+port,c.at("topic"),options,&error); }
            else { outputs.insert(port); ok=bridge.declare_publisher("out:"+port,c.at("topic"),options,&error); }
            if(!ok) throw std::runtime_error("cannot declare port "+port+": "+error);
            if(debug && direction=="output" && options.transport==WorkerZenohBridge::Transport::SHM) {
                if(bridge.declare_debug_mirror("debug:"+port,c.at("topic").get<std::string>()+"/__r2r_debug",&error))debug_mirrors.insert(port);
            }
        }
    }
    static int call(void* opaque,const char* operation,const char* json,const uint8_t* data,size_t size,r2r_buffer_v1* result) noexcept {
        try { return static_cast<Host*>(opaque)->invoke(operation,Json::parse(json),data,size,result); }
        catch(const std::exception& e) { try{text_buffer(e.what(),result);}catch(...){} return -1; }
        catch(...) { return -1; }
    }
    static int value_call(void* opaque,const char* operation,const char* json,const r2r_value_v1* input,
                          r2r_value_receiver_v1 receiver,void* context,r2r_buffer_v1* error) noexcept {
        try {
            auto& host=*static_cast<Host*>(opaque);
            const bool publish = std::strcmp(operation, "topic_publish") == 0;
            if (!json && (publish || std::strcmp(operation, "topic_receive") == 0)) {
                r2r::detail::TopicCallView args;
                if (r2r::detail::topic_call_view(input, publish, args)) {
                    const auto topic = checked_topic_name(std::string(args.topic));
                    if (publish)
                        return host.topic_publish(topic, std::string(args.type), args.payload, nullptr, 0);
                    return host.topic_receive(topic, args.timeout_ms, false, error, receiver, context);
                }
            }
            auto decoded=r2r::detail::decode_value_call(json,input);
            if(std::strncmp(operation,"ros_rpc_",8)==0) {
                if(!host.opened)host.open();
                return native_value_rpc(host.bridge,operation,decoded.args,decoded.payload,receiver,context);
            }
            if(std::strcmp(operation,"topic_publish") && std::strcmp(operation,"topic_receive"))
                throw std::runtime_error("unsupported topic value operation");
            return host.topic_call(operation,decoded.args,nullptr,0,error,decoded.payload,receiver,context);
        } catch(const std::exception& e){try{text_buffer(e.what(),error);}catch(...){}return -1;}
        catch(...){return -1;}
    }
    static int debug_call(void* opaque,const char* operation,const char* json,const uint8_t* data,size_t size,r2r_buffer_v1* result) noexcept {
        const auto status=call(opaque,operation,json,data,size,result);
        if(status<=0)return status;
        try {
            auto& host=*static_cast<Host*>(opaque);const std::string op(operation);
            if(op!="write" && op!="write_json")return status;
            const auto arg=Json::parse(json);const auto port=arg.at("port").get<std::string>();
            if(!host.debug_mirrors.count(port) || !host.bridge.debug_capture_active("debug:"+port))return status;
            std::vector<uint8_t> encoded;
            if(op=="write_json") {
                encoded=encode_native_message(host.output_types.count(port)?host.output_types.at(port):"",Json::parse(data,data+size));
                data=encoded.data();size=encoded.size();
            }
            std::string error;
            host.bridge.publish_debug("debug:"+port,reinterpret_cast<const char*>(data),size);
        } catch(...) {}
        return status;
    }
    static std::string topic_name(const Json& arg) {
        return checked_topic_name(arg.at("topic").get<std::string>());
    }
    static std::string checked_topic_name(std::string topic) {
        if(topic.empty() || topic.size()>1024 || topic.front()=='/' || topic.back()=='/' ||
           topic.find("//")!=std::string::npos || topic.find_first_of("*?#$ \t\r\n")!=std::string::npos)
            throw std::runtime_error("invalid relative topic name");
        return topic;
    }
    int topic_call(const std::string& operation,const Json& arg,const uint8_t* data,size_t size,r2r_buffer_v1* result,
                   const r2r_value_v1* input=nullptr,r2r_value_receiver_v1 receiver=nullptr,void* receiver_context=nullptr) {
        std::string error;
        if(operation=="topic_stats") {
            Json stats=Json::object();
            for(const auto& item:bridge.input_queue_stats()) if(item.first.rfind("topic:in:",0)==0) {
                const auto& q=item.second;
                stats[item.first.substr(9)]={{"messages",q.messages},{"bytes",q.bytes},{"dropped",q.dropped},
                    {"dropped_bytes",q.dropped_bytes},{"oversized",q.oversized},{"oldest_age_ms",q.oldest_age_ms}};
            }
            text_buffer(stats.dump(),result); return 1;
        }
        const auto topic=topic_name(arg), key="r2r/pubsub/"+topic, in="topic:in:"+topic;
        if(operation=="topic_advertise") {
            if(!opened) open();
            if(!bridge.advertise_topic("topic:out:"+topic,key,arg.at("congestion_control").get<std::string>(),&error))
                throw std::runtime_error(error);
            return 1;
        }
        if(operation=="topic_unsubscribe") {bridge.undeclare(in);std::lock_guard<std::mutex> lock(topic_mutex);topic_types.erase(topic);return 1;}
        if(operation=="topic_subscribe") {
            const auto requested=arg.value("type",std::string());
            const auto type=requested.empty()?std::string():normalize_type_name(requested).full;
            if(!type.empty() && !MsgTypeRegistry::global().contains(type)) throw std::runtime_error("unknown topic message type");
            WorkerZenohBridge::StreamOptions options;
            auto number=[&](const char* field,size_t low,size_t high) {
                const auto& value=arg.at(field);
                if(!value.is_number_integer() || value.get<int64_t>()<0 || value.get<uint64_t>()<low || value.get<uint64_t>()>high)
                    throw std::runtime_error(std::string("invalid ")+field);
                return value.get<size_t>();
            };
            options.queue_max_messages=number("queue_max_messages",1,65536);
            options.queue_max_bytes=number("queue_max_bytes",1,1073741824);
            const auto policy=arg.at("overflow_policy").get<std::string>();
            if(policy=="latest")options.overflow_policy=WorkerZenohBridge::OverflowPolicy::Latest;
            else if(policy=="drop_newest")options.overflow_policy=WorkerZenohBridge::OverflowPolicy::DropNewest;
            else if(policy!="drop_oldest")throw std::runtime_error("invalid topic overflow policy");
            if(!opened) open();
            bridge.undeclare(in);
            {std::lock_guard<std::mutex> lock(topic_mutex);topic_types.erase(topic);}
            if(!bridge.declare_subscriber(in,key,options,&error))throw std::runtime_error(error);
            {std::lock_guard<std::mutex> lock(topic_mutex);topic_types[topic]=type;}return 1;
        }
        if (operation == "topic_publish")
            return topic_publish(topic, arg.value("type", std::string()), input, data, size);
        if (operation == "topic_publish_raw")
            return send_topic(topic, data, size);
        if (operation == "topic_receive" || operation == "topic_receive_raw") {
            if (!arg.at("timeout_ms").is_number_integer())
                throw std::runtime_error("timeout_ms must be an integer");
            const auto& value = arg.at("timeout_ms");
            if (value.is_number_unsigned() ? value.get<uint64_t>() > 3600000
                                           : value.get<int64_t>() < -1 || value.get<int64_t>() > 3600000)
                throw std::runtime_error("timeout_ms must be -1..3600000");
            return topic_receive(topic, value.get<int>(), operation == "topic_receive_raw", result, receiver, receiver_context);
        }
        throw std::runtime_error("unsupported topic operation");
    }
    int topic_publish(const std::string& topic, const std::string& type, const r2r_value_v1* input,
                      const uint8_t* data, size_t size) {
        if (!type.empty() && input && input->kind == R2R_VALUE_OBJECT && input->size == 1 && input->data) {
            const auto& field = *static_cast<const r2r_value_v1*>(input->data);
            if (field.kind == R2R_VALUE_STRING && TopicBufferPool::eligible(field.size)) {
                const auto pool = TopicBufferPool::shared();
                TopicFrame frame(pool->take(), pool);
                encode_native_topic_value(type, input, frame.bytes);
                return send_topic(topic, frame.bytes.data(), frame.bytes.size());
            }
        }
        std::vector<uint8_t> encoded;
        if (input) {
            if (!type.empty()) encoded = encode_native_topic_value(type, input);
            else { const auto text = r2r::detail::decode_topic_value(input).dump(); encoded.assign(text.begin(), text.end()); }
        } else if (!type.empty()) {
            if (!data || !size) throw std::runtime_error("missing topic message");
            encoded = encode_native_topic_message(type, Json::parse(data, data + size));
        } else if (size) encoded.assign(data, data + size);
        return send_topic(topic, encoded.data(), encoded.size());
    }
    int send_topic(const std::string& topic, const uint8_t* data, size_t size) {
        if (size > 64 * 1024 * 1024) throw std::runtime_error("topic frame exceeds 64 MiB");
        if (!opened) open();
        std::string error;
        if (!bridge.publish_topic("topic:out:" + topic, "r2r/pubsub/" + topic,
                                  size ? reinterpret_cast<const char*>(data) : "", size, &error))
            throw std::runtime_error(error);
        return 1;
    }
    int topic_receive(const std::string& topic, int timeout, bool raw, r2r_buffer_v1* result,
                      r2r_value_receiver_v1 receiver, void* receiver_context) {
        std::string error;
        const auto in = "topic:in:" + topic;
        std::string type;
        {std::lock_guard<std::mutex> lock(topic_mutex);const auto found=topic_types.find(topic);
         if(found==topic_types.end())throw std::runtime_error("subscribe before receiving topic");type=found->second;}
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(std::max(0,timeout));
        do {
            if(worker_is_cancelled() || (request_cancelled && request_cancelled()))return 0;
            const auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
            WorkerZenohBridge::ReceivedData received;
            if(bridge.read_owned(in,timeout<0?50:std::max(0,std::min(50,int(remaining))),received)) {
                const auto bytes=received.view();
                if(raw) buffer(bytes.data(),bytes.size(),result);
                else {
                    const auto blob_end=std::chrono::steady_clock::now()+std::chrono::seconds(2);
                    if(type.empty() && bytes.size()>=42 && std::memcmp(bytes.data(),"R2RM",4)==0) {
                        const auto length=size_t(uint8_t(bytes[40]))|(size_t(uint8_t(bytes[41]))<<8);
                        if(length>bytes.size()-42)throw std::runtime_error("truncated topic type");
                        type.assign(bytes.data()+42,length);
                    }
                    const NativeBlobFetch fetch=[&](const auto& key,auto& value) {
                        const auto left=std::chrono::duration_cast<std::chrono::milliseconds>(blob_end-std::chrono::steady_clock::now()).count();
                        return left>0 && !(worker_is_cancelled() || (request_cancelled && request_cancelled())) && bridge.fetch_blob(key,int(left),value,&error,64*1024*1024);
                    };
                    if(receiver && !type.empty())receive_native_topic_value(type,bytes,fetch,receiver,receiver_context);
                    else {
                        auto message=type.empty()?Json::parse(bytes.begin(),bytes.end()):decode_native_topic_message(type,bytes,fetch);
                        if(receiver) {
                            r2r::detail::TopicValueView view(message);
                            if(receiver(receiver_context,view.get())<0)throw std::runtime_error("topic value receiver failed");
                        } else text_buffer(message.dump(),result);
                    }
                }
                return 1;
            }
        } while(timeout<0 || std::chrono::steady_clock::now()<deadline);
        return 0;
    }
    int invoke(const std::string& operation,const Json& arg,const uint8_t* data,size_t size,r2r_buffer_v1* result) {
        if(operation=="memory") {
            Json response;
            try {response={{"data",local_memory_request(arg)}};}
            catch(const r2r::core::MemoryError& error) {response={{"error",{{"code",error.code},{"message",error.what()}}}};}
            text_buffer(response.dump(),result);return 1;
        }
        if(operation=="ros_interface_hash") { text_buffer(ros_interface_hash(arg.at("type")),result); return 1; }
        if(operation.rfind("ros_rpc_",0)==0) {
            if(!opened) open();
            const auto key=arg.at("key").get<std::string>();
            std::string error;
            if(operation=="ros_rpc_query") {
                std::string reply;
                if(!bridge.query_rpc(key,std::string(reinterpret_cast<const char*>(data),size),arg.value("timeout_ms",3000),reply,arg.value("secret_file",std::string()),&error))
                    throw std::runtime_error(error);
                text_buffer(reply,result);return 1;
            }
            if(operation=="ros_rpc_declare") {
                if(!bridge.declare_rpc(key,arg.value("secret_file",std::string()),arg.value("max_pending",64),&error))throw std::runtime_error(error);
                return 1;
            }
            if(operation=="ros_rpc_receive") {
                WorkerZenohBridge::RpcMessage message;
                if(!bridge.receive_rpc(key,arg.value("timeout_ms",100),message))return 0;
                auto body=Json::parse(message.payload,nullptr,false);
                text_buffer(Json({{"id",message.id},{"request",body.is_discarded()?Json():body}}).dump(),result);return 1;
            }
            if(operation=="ros_rpc_reply") {
                return bridge.reply_rpc(key,arg.at("id").get<uint64_t>(),std::string(reinterpret_cast<const char*>(data),size))?1:0;
            }
            if(operation=="ros_rpc_undeclare") {bridge.undeclare_rpc(key);return 1;}
            throw std::runtime_error("unsupported ROS RPC operation");
        }
        if(operation=="cancelled") { text_buffer((worker_is_cancelled() || (request_cancelled && request_cancelled()))?"1":"0",result); return 1; }
        if(operation=="report_status") {
            if(!arg.at("healthy").is_boolean() || !arg.at("details").is_object()) throw std::invalid_argument("invalid health status");
            if(status_report) status_report(arg);
            return 1;
        }
        if(operation=="input_blob") {
            size_t index=arg.contains("port")?params.at("__blob_input_indices").at(arg.at("port").get<std::string>()).get<size_t>():arg.at("index").get<size_t>();
            const auto& blob=input.at(index); buffer(blob.data.data(),blob.data.size(),result); return 1;
        }
        if(operation=="output_blob") {
            r2r::Blob blob; blob.source_port=arg.at("port"); blob.name=blob.source_port; blob.timestamp_us=worker_time_us(); blob.mime_type=arg.value("mime","application/octet-stream");
            if(size) blob.data.assign(data,data+size);
            std::lock_guard<std::mutex> lock(blobs_mutex); output.push_back(std::move(blob)); return 1;
        }
        std::string error;
        if(operation=="write" || operation=="write_json") {
            auto port=arg.at("port").get<std::string>();
            if(!outputs.count(port)) throw std::runtime_error("undeclared output port: "+port);
            std::vector<uint8_t> encoded;
            if(operation=="write_json") {
                encoded=encode_native_message(output_types.count(port)?output_types.at(port):"",Json::parse(data,data+size)); data=encoded.data(); size=encoded.size();
            }
            if(!bridge.publish("out:"+port,reinterpret_cast<const char*>(data),size,&error)) throw std::runtime_error(error);
            return 1;
        }
        if(operation=="read" || operation=="read_json") {
            auto port=arg.at("port").get<std::string>();
            if(!inputs.count(port)) throw std::runtime_error("undeclared input port: "+port);
            auto timeout=arg.value("timeout_ms",1000);
            auto end=std::chrono::steady_clock::now()+std::chrono::milliseconds(std::max(0,timeout));
            do {
                if(worker_is_cancelled() || (request_cancelled && request_cancelled())) return 0;
                auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(end-std::chrono::steady_clock::now()).count();
                std::vector<char> bytes;
                if(bridge.read("in:"+port,timeout<0?50:std::max(0,std::min(50,static_cast<int>(remaining))),bytes)) {
                    if(operation=="read_json") text_buffer(decode_native_message(input_types.count(port)?input_types.at(port):"",bytes).dump(),result);
                    else buffer(bytes.data(),bytes.size(),result);
                    return 1;
                }
            } while(timeout<0 || std::chrono::steady_clock::now()<end);
            return 0;
        }
        if(operation.rfind("topic_",0)==0) return topic_call(operation,arg,data,size,result);
        if(operation=="emit" || operation=="wait_signal") {
            open();
            auto signal=arg.at("signal").get<std::string>();
            const auto field=operation=="emit"?"emits":"waits";
            const auto ports=declaration?declaration->value(field,Json::array()):Json::array();
            const bool declared=std::any_of(ports.begin(),ports.end(),[&](const auto& port){return port.value("name",std::string())==signal;});
            const bool wildcard=std::any_of(ports.begin(),ports.end(),[](const auto& port){return port.value("name",std::string())=="*";});
            if(operation=="emit" && declaration!=nullptr && signal.rfind("__",0)!=0 && !declared && !wildcard)
                throw std::runtime_error("signal is not declared in spec.emits: "+signal);
            if(operation=="wait_signal" && declared) {
                const auto mappings=params.value("__port_mappings__",Json::object()).value("signals",Json::object());
                if(!mappings.contains(signal)) throw std::runtime_error("declared signal port has no task mapping: "+signal);
                signal=mappings.at(signal).get<std::string>();
            } else if(operation=="wait_signal" && declaration!=nullptr && signal.rfind("__",0)!=0 && !wildcard)
                throw std::runtime_error("signal is not declared in spec.waits: "+signal);
            if(operation=="emit") {
                auto topic="r2r/signal/"+session+"/"+step+"/"+signal;
                auto stream="signal:"+signal;
                if(!bridge.declare_publisher(stream,topic,&error)) throw std::runtime_error(error);
                auto text=r2r::core::signal_wire(session,step,signal,arg.value("data",Json::object())).dump();
                if(!bridge.publish(stream,text.data(),text.size(),&error)) throw std::runtime_error(error);
                return 1;
            }
            const int timeout=arg.value("timeout_ms",1000);
            auto end=std::chrono::steady_clock::now()+std::chrono::milliseconds(std::max(0,timeout));
            do {
                if(worker_is_cancelled() || (request_cancelled && request_cancelled())) return 0;
                std::string value;
                if(bridge.wait_signal(signal,timeout==0?0:50,&value)) { text_buffer(value,result); return 1; }
            } while(timeout<0 || std::chrono::steady_clock::now()<end);
            return 0;
        }
        throw std::runtime_error("unsupported native host operation: "+operation);
    }
};
#include "native_invocation.hpp"
}
void native_worker_main_loop(int in_fd,int out_fd,const std::string& directory,int) {
    const WorkerCpuAffinity affinity;
    std::unique_ptr<Module> module;
    std::optional<NativePackage> package;
    std::string package_reference;
    Host host;
    WorkerPipeMessage request;
    std::string error;
    while(read_pipe_message(in_fd,request,&error)) {
        WorkerCpuAffinityScope scope(affinity);
        WorkerPipeMessage response;
        response.header={{"success",false},{"message",""},{"exit_code",-1},{"data",Json::object()}};
        try {
            auto policy=CpuAffinityPolicy::parse(request.header);
            affinity.apply(policy.cores,policy.excluded);
            auto kind=request.header.value("request","execute");
            if(kind=="clear_instances") {
                if(module) module->clear();
                response.header["data"]={{"cleared",1}};
            } else {
                if(!package) {
                    package=read_native_package(directory);
                    package_reference=primitive_reference(package->spec.id,package->spec.version);
                }
                const auto requested=request.header.at("primitive_id").get<std::string>();
                if(requested!=package->spec.id && requested!=package_reference) throw std::runtime_error("primitive id is outside this worker package");
                if(!module) module=std::make_unique<Module>(*package);
                if(kind=="describe") response.header["data"]=module->declaration_json;
                else if(kind=="preload" || kind=="execute") {
                    module->initialize(request.header.value("init_config",Json()));
                    affinity.apply(policy.cores,policy.excluded);
                    if(kind=="execute") {
                        host.input_types.clear(); host.output_types.clear();
                        for(const auto& port:package->spec.inputs) host.input_types[port.name]=port.type;
                        for(const auto& port:package->spec.outputs) host.output_types[port.name]=port.type;
                        host.begin(request);
                        const auto execution_start=std::chrono::steady_clock::now();
                        const auto caps=module->capabilities();
                        const bool resident=host.params.value("channel",std::string())=="task_services" || host.params.value("channel",std::string())=="task_goal" || host.params.value("__operation_service",false);
                        if(resident || !(caps & R2R_NATIVE_CAP_EXECUTE)) {
                            const auto& spec=module->declaration();
                            host.declaration=&module->declaration_json;
                            NativeInvocation invocation(*module,host,spec,resident);
                            response.header.update(invocation.run());
                        } else {
                            host.declaration=&module->declaration_json;
                            Json context={{"params",host.params},{"session_id",host.session},{"step_id",host.step}};
                            auto text=context.dump(); r2r_buffer_v1 result{};
                            int status=module->api->execute(module->instance,&host.api,text.c_str(),&result);
                            auto output=module->take(result);
                            if(status<0) throw std::runtime_error(output);
                            response.header["data"]=Json::parse(output);
                        }
                        response.header["execution_ms"]=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-execution_start).count();
                        response.blobs=std::move(host.output);
                    }
                } else throw std::runtime_error("unsupported native worker request: "+kind);
            }
            if(response.header.value("exit_code",-1)==-1) { response.header["success"]=true; response.header["exit_code"]=0; }
        } catch(const std::exception& e) { response.header["message"]=e.what(); }
        host.bridge.release_streams(); host.bridge.release_signals(); host.topic_types.clear(); host.input.clear(); host.output.clear();
        if(!scope.restore()) { ::close(in_fd); ::close(out_fd); ::_exit(2); }
        if(!write_pipe_message(out_fd,response,&error)) break;
    }
}
}
