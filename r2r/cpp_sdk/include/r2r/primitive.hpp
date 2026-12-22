#pragma once
#include <r2r/memory.hpp>
#include <r2r/primitive_abi.h>
#include <r2r/detail/topic_value.hpp>
#include <r2r/arbitration.hpp>
#include <r2r/device_lease.hpp>
#include <nlohmann/json.hpp>
#include <cstring>
#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#include <type_traits>
#include <functional>
#include <memory>
#include <thread>
#include <atomic>
#include <mutex>
#include <exception>

namespace r2r {
using Json = nlohmann::json;
using Bytes = std::vector<uint8_t>;
struct TopicOptions {
    size_t queue_max_messages = 256;
    size_t queue_max_bytes = 64 * 1024 * 1024;
    std::string overflow_policy = "drop_oldest";
};
class Result;
class RosBridgeClient;
class TopicSubscription {
public:
    template<class F, class C> TopicSubscription(std::string topic,F work,C cleanup)
        : topic_(std::move(topic)),cleanup_(std::move(cleanup)),thread_([this,work=std::move(work)] {
            try { work(stopping_); } catch(...) { std::lock_guard<std::mutex> lock(error_mutex_);error_=std::current_exception(); }
        }) {}
    ~TopicSubscription() { close(); }
    TopicSubscription(const TopicSubscription&)=delete;
    TopicSubscription& operator=(const TopicSubscription&)=delete;
    void close() noexcept {
        stopping_=true;
        if(thread_.joinable() && thread_.get_id()==std::this_thread::get_id())return;
        if(thread_.joinable())thread_.join();
        if(cleanup_) { try { cleanup_(); } catch(...) {} cleanup_={}; }
    }
    const std::string& topic() const { return topic_; }
    void rethrow_if_failed() const { std::lock_guard<std::mutex> lock(error_mutex_);if(error_)std::rethrow_exception(error_); }
private:
    std::string topic_;
    std::function<void()> cleanup_;
    std::atomic<bool> stopping_{false};
    mutable std::mutex error_mutex_;
    std::exception_ptr error_;
    std::thread thread_;
};
class TopicSubscriptionHandle {
public:
    explicit TopicSubscriptionHandle(std::shared_ptr<TopicSubscription> state) : state_(std::move(state)) {}
    ~TopicSubscriptionHandle() { if(state_)state_->close(); }
    TopicSubscriptionHandle(const TopicSubscriptionHandle&)=delete;
    TopicSubscriptionHandle& operator=(const TopicSubscriptionHandle&)=delete;
    TopicSubscriptionHandle(TopicSubscriptionHandle&&)=default;
    TopicSubscriptionHandle& operator=(TopicSubscriptionHandle&& other) noexcept {
        if(this!=&other) { if(state_)state_->close();state_=std::move(other.state_); }return *this;
    }
    TopicSubscription* operator->() const { return state_.get(); }
private:
    std::shared_ptr<TopicSubscription> state_;
};
class Context {
public:
    const Json params;
    const std::string session_id, step_id;
    Context(const r2r_host_v1* host, const Json& context)
        : params(context.value("params", Json::object())),
          session_id(context.value("session_id", "")), step_id(context.value("step_id", "")), host_(host) {
        if (!host || host->abi_version != R2R_PRIMITIVE_ABI_VERSION || host->struct_size < R2R_HOST_V1_BASE_SIZE)
            throw std::runtime_error("incompatible R2R host ABI");
    }
    ~Context() { close_subscriptions(); }
    Context(const Context& other) : params(other.params),session_id(other.session_id),step_id(other.step_id),host_(other.host_) {}
    Context& operator=(const Context&)=delete;
    template<class T> T param(const std::string& name, const T& fallback) const { return params.value(name, fallback); }
    RosBridgeClient ros_bridge(const std::string& endpoint="default", int timeout_ms=3000,
                               const std::string& secret_file="") const;
    std::string ros_interface_hash(const std::string& type) const {
        auto bytes=request("ros_interface_hash", {{"type",type}});
        return std::string(bytes.begin(),bytes.end());
    }
    Json ros_rpc(const std::string& operation, const Json& args, const Json& body=Json::object()) const {
        if (ros_rpc_value_supported()) {
            struct Output {
                std::optional<Json> value;
                std::exception_ptr error;
                static int accept(void* opaque,const r2r_value_v1* value) noexcept {
                    auto& self=*static_cast<Output*>(opaque);
                    try {self.value=detail::decode_topic_value(value);return 1;}
                    catch(...) {self.error=std::current_exception();return -1;}
                }
            } output;
            detail::TopicValueView view(body);
            const auto status=call_topic_value(("ros_rpc_"+operation).c_str(),args,view.get(),Output::accept,&output,&output.error);
            if(!status)return nullptr;
            return output.value?std::move(*output.value):Json::object();
        }
        const auto text=body.dump();
        auto result=maybe_request(("ros_rpc_"+operation).c_str(),args,Bytes(text.begin(),text.end()));
        if(!result) return nullptr;
        if(result->empty()) return Json::object();
        return Json::parse(result->begin(),result->end());
    }
    bool ros_rpc_value_supported() const noexcept {
        return value_capability(R2R_HOST_CAP_RPC_VALUE);
    }
    bool ros_rpc_local_supported() const noexcept {return value_capability(R2R_HOST_CAP_LOCAL_RPC);}
    bool cancelled() const {
        if (value_capability(R2R_HOST_CAP_STREAM_VALUE))
            return stream_value("cancelled").value_or(Json(false)).get<bool>();
        return request("cancelled") == Bytes{'1'};
    }
    Json memory_request(const Json& params) const {
        auto result=request("memory",params);
        auto response=Json::parse(result.begin(),result.end());
        if(response.contains("error")) {
            const auto& error=response.at("error");
            throw MemoryError(error.at("code"),error.at("message"));
        }
        return response.at("data");
    }
    Memory memory(const std::string& key="default",const std::string& shared="",const Json& limits=Json::object()) const {
        if(session_id.empty() || (shared.empty() && step_id.empty()))throw std::invalid_argument("memory requires a managed session");
        if(shared.find('/')!=std::string::npos)throw std::invalid_argument("shared must be a namespace segment without /");
        auto ns="session/"+session_id+(shared.empty()?"/step/"+step_id:"/shared/"+shared);
        Memory history([context=Context(*this)](const Json& args){return context.memory_request(args);},ns,key);history.open(limits);return history;
    }
    void write_raw(const std::string& port, const Bytes& bytes) const { request("write", {{"port",port}}, bytes); }
    std::optional<Bytes> read_raw(const std::string& port, int timeout_ms=1000) const {
        return maybe_request("read", {{"port",port},{"timeout_ms",timeout_ms}});
    }
    void write(const std::string& port, const Json& value) const {
        if (value_capability(R2R_HOST_CAP_STREAM_VALUE)) {
            const bool packed = value_capability(R2R_HOST_CAP_STREAM_BYTES);
            const auto compatible = packed ? std::optional<Json>{} : stream_json(value);
            detail::TopicValueView view(compatible ? *compatible : value, packed);
            if (!call_topic_value("write_json", {{"port",port}}, view.get(), nullptr, nullptr, nullptr))
                throw std::runtime_error("stream write timed out");
            return;
        }
        const auto compatible = stream_json(value);
        auto text=(compatible ? *compatible : value).dump();
        request("write_json", {{"port",port}}, Bytes(text.begin(),text.end()));
    }
    std::optional<Json> read(const std::string& port, int timeout_ms=1000) const {
        if (value_capability(R2R_HOST_CAP_STREAM_VALUE))
            return stream_value("read_json", {{"port",port},{"timeout_ms",timeout_ms},
                {"stream_bytes",value_capability(R2R_HOST_CAP_STREAM_BYTES)}});
        auto bytes=maybe_request("read_json", {{"port",port},{"timeout_ms",timeout_ms}});
        if (!bytes) return std::nullopt;
        return Json::parse(bytes->begin(),bytes->end());
    }
    // Byte fields remain Json::binary buffers; read() keeps legacy integer arrays.
    std::optional<Json> read_packed(const std::string& port, int timeout_ms=1000) const {
        if (value_capability(R2R_HOST_CAP_STREAM_VALUE) && value_capability(R2R_HOST_CAP_STREAM_BYTES))
            return stream_value("read_json", {{"port",port},{"timeout_ms",timeout_ms},{"stream_bytes",true}}, true);
        return read(port, timeout_ms);
    }
    void skip(const std::string& reason="") const { request("stream_skip", {{"reason",reason}}); }
    void complete() const { request("stream_complete"); }
    void advertise(const std::string& topic, const std::string& congestion_control="drop") const {
        if (congestion_control != "drop" && congestion_control != "block")
            throw std::invalid_argument("congestion_control must be drop or block");
        request("topic_advertise", {{"topic",topic},{"congestion_control",congestion_control}});
    }
    void publish(const std::string& topic, const Json& value, const std::string& type="") const {
        if (value_topics()) {
            detail::TopicValueView view(value);
            if (!call_topic_io("topic_publish", topic, &type, 0, view.get(), nullptr, nullptr))
                throw std::runtime_error("topic_publish timed out");
        } else {
            auto text = value.dump();
            request("topic_publish", {{"topic",topic},{"type",type}}, Bytes(text.begin(),text.end()));
        }
    }

    void emit_task_event(const std::string& source,const Json& data,const std::string& event_id,
                         const std::string& event_type="",const Json& correlation=nullptr) const {
        auto identifier=[](const std::string& value) {
            return !value.empty() && value.size()<=128 && std::all_of(value.begin(),value.end(),[](unsigned char c) {
                return (c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') || c=='_' || c=='-';
            });
        };
        if(!identifier(session_id) || !identifier(source) || !identifier(event_id) || !data.is_object() || (!correlation.is_null() && !correlation.is_object()))
            throw std::invalid_argument("invalid task event identity or data");
        Json event={{"event_id",event_id},{"data",data}};
        if(!event_type.empty())event["type"]=event_type;
        if(!correlation.is_null())event["correlation"]=correlation;
        publish("task_events/"+session_id+"/"+source,event);
    }
    void publish_raw(const std::string& topic, const Bytes& frame) const {
        request("topic_publish_raw", {{"topic",topic}}, frame);
    }
    void subscribe(const std::string& topic, const std::string& type="", const TopicOptions& options={}) const {
        for(auto& subscription:subscriptions_)if(subscription->topic()==topic)subscription->close();
        request("topic_subscribe", {{"topic",topic},{"type",type},
            {"queue_max_messages",options.queue_max_messages},{"queue_max_bytes",options.queue_max_bytes},
            {"overflow_policy",options.overflow_policy}});
    }
    TopicSubscriptionHandle subscribe(const std::string& topic, std::function<void(const Json&)> callback,
                                                const std::string& type="", const TopicOptions& options={}) const {
        if(!callback)throw std::invalid_argument("topic callback is required");
        subscribe(topic,type,options);
        auto subscription=std::make_shared<TopicSubscription>(topic,[this,topic,callback=std::move(callback)](const auto& stop) {
            while(!stop && !cancelled())if(auto message=receive(topic,50))callback(*message);
        },[this,topic] { request("topic_unsubscribe",{{"topic",topic}}); });
        subscriptions_.push_back(subscription);return TopicSubscriptionHandle(std::move(subscription));
    }
    std::optional<Json> receive(const std::string& topic, int timeout_ms=1000) const {
        if(value_topics()) {
            struct Output {
                std::optional<Json> value;
                std::exception_ptr error;
                static int accept(void* context,const r2r_value_v1* value) noexcept {
                    auto& self=*static_cast<Output*>(context);
                    try {self.value=detail::decode_topic_value(value);return 1;}
                    catch(...){self.error=std::current_exception();return -1;}
                }
            } output;
            const auto status = call_topic_io("topic_receive", topic, nullptr, timeout_ms, nullptr,
                                              Output::accept, &output, &output.error);
            if(status && !output.value)throw std::runtime_error("host omitted topic value");
            return std::move(output.value);
        }
        auto bytes=maybe_request("topic_receive",{{"topic",topic},{"timeout_ms",timeout_ms}});
        if(!bytes)return std::nullopt;
        return Json::parse(bytes->begin(),bytes->end());
    }

    std::optional<Bytes> receive_raw(const std::string& topic, int timeout_ms=1000) const {
        return maybe_request("topic_receive_raw", {{"topic",topic},{"timeout_ms",timeout_ms}});
    }
    void unsubscribe(const std::string& topic) const {
        for(auto& subscription:subscriptions_)if(subscription->topic()==topic)subscription->close();
        request("topic_unsubscribe", {{"topic",topic}}); }
    Json topic_stats() const {
        auto bytes = request("topic_stats");
        return Json::parse(bytes.begin(),bytes.end());
    }
    Bytes input_blob(size_t index) const { return request("input_blob", {{"index",index}}); }
    Bytes input_blob(const std::string& port) const { return request("input_blob", {{"port",port}}); }
    void output_blob(const std::string& port, const Bytes& bytes, const std::string& mime="application/octet-stream") const {
        request("output_blob", {{"port",port},{"mime",mime}},bytes);
    }
    void emit(const std::string& signal, const Json& data=Json::object()) const {
        request("emit", {{"signal",signal},{"data",data}});
    }
    std::optional<Json> wait_signal(const std::string& signal, int timeout_ms=1000) const {
        auto bytes=maybe_request("wait_signal", {{"signal",signal},{"timeout_ms",timeout_ms}});
        if (!bytes) return std::nullopt;
        return Json::parse(bytes->begin(),bytes->end());
    }
protected:
    void close_subscriptions() const noexcept { for(auto& subscription:subscriptions_)subscription->close();subscriptions_.clear(); }
    std::optional<Bytes> maybe_request(const char* operation, const Json& args=Json::object(), const Bytes& data={}) const {
        r2r_buffer_v1 result{};
        auto text=args.dump();
        int status=host_->call(host_->context,operation,text.c_str(),data.data(),data.size(),&result);
        Bytes copy;
        try { if(result.size) copy.assign(result.data,result.data+result.size); }
        catch (...) { host_->release(result); throw; }
        host_->release(result);
        if (status<0) throw std::runtime_error(std::string(copy.begin(),copy.end()));
        if (status==0) return std::nullopt;
        return copy;
    }
    Bytes request(const char* operation, const Json& args=Json::object(), const Bytes& data={}) const {
        auto result=maybe_request(operation,args,data);
        if (!result) throw std::runtime_error(std::string(operation)+" timed out");
        return std::move(*result);
    }
    const r2r_host_v1* host_;
private:
    static std::optional<Json> stream_json(const Json& value) {
#if NLOHMANN_JSON_VERSION_MAJOR > 3 || (NLOHMANN_JSON_VERSION_MAJOR == 3 && NLOHMANN_JSON_VERSION_MINOR >= 8)
        if (value.is_binary()) {
            Json bytes = Json::array();
            auto& items = bytes.get_ref<Json::array_t&>();
            items.reserve(value.get_binary().size());
            for (const auto byte : value.get_binary()) items.emplace_back(byte);
            return bytes;
        }
#endif
        std::optional<Json> result;
        if (value.is_object() || value.is_array()) {
            for (const auto& item : value.items()) {
                auto child = stream_json(item.value());
                if (!child) continue;
                if (!result) result = value;
                if (value.is_object()) (*result)[item.key()] = std::move(*child);
                else (*result)[static_cast<size_t>(std::stoull(item.key()))] = std::move(*child);
            }
        }
        return result;
    }
    std::optional<Json> stream_value(const char* operation, const Json& args=Json::object(), bool packed_bytes=false) const {
        struct Output {
            bool packed_bytes = false;
            std::optional<Json> value;
            std::exception_ptr error;
            static int accept(void* opaque, const r2r_value_v1* value) noexcept {
                auto& self = *static_cast<Output*>(opaque);
                try { self.value = detail::decode_topic_value(value, self.packed_bytes); return 1; }
                catch (...) { self.error = std::current_exception(); return -1; }
            }
        } output;
        output.packed_bytes = packed_bytes;
        if (!call_topic_value(operation, args, nullptr, Output::accept, &output, &output.error))
            return std::nullopt;
        return std::move(output.value);
    }
    bool value_capability(uint64_t capability) const noexcept {
        return host_->struct_size >= offsetof(r2r_host_v1,call_value)+sizeof(host_->call_value) &&
               (host_->capabilities & capability) && host_->call_value;
    }
    bool value_topics() const noexcept {return value_capability(R2R_HOST_CAP_TOPIC_VALUE);}
    int call_topic_value(const char* operation,const Json& args,const r2r_value_v1* input,
                         r2r_value_receiver_v1 receiver,void* receiver_context,std::exception_ptr* exception=nullptr) const {
        if (value_capability(R2R_HOST_CAP_VALUE_ARGS)) {
            detail::TopicValueView arguments(args);
            return call_value_envelope(operation, *arguments.get(), input, receiver, receiver_context, exception);
        }
        const auto text = args.dump();
        return call_value_checked(operation, text.c_str(), input, receiver, receiver_context, exception);
    }
    int call_topic_io(const char* operation, const std::string& topic, const std::string* type,
                      int timeout_ms, const r2r_value_v1* input, r2r_value_receiver_v1 receiver,
                      void* receiver_context, std::exception_ptr* exception = nullptr) const {
        if (!value_capability(R2R_HOST_CAP_VALUE_ARGS)) {
            Json args = {{"topic", topic}};
            if (type) args["type"] = *type;
            else args["timeout_ms"] = timeout_ms;
            return call_topic_value(operation, args, input, receiver, receiver_context, exception);
        }
        const auto budget = detail::topic_value_limit - (type ? 12 : 18);
        if (topic.size() > budget || (type && type->size() > budget - topic.size()))
            throw std::runtime_error("topic arguments exceed 64 MiB");
        detail::validate_topic_utf8(topic.data(), topic.size());
        r2r_value_v1 fields[2]{};
        if (type) {
            detail::validate_topic_utf8(type->data(), type->size());
            fields[0] = {R2R_VALUE_STRING, "topic", 5, topic.data(), topic.size(), 0};
            fields[1] = {R2R_VALUE_STRING, "type", 4, type->data(), type->size(), 0};
        } else {
            fields[0] = {R2R_VALUE_INT, "timeout_ms", 10, nullptr, 0, 0};
            const int64_t timeout = timeout_ms;
            std::memcpy(&fields[0].scalar, &timeout, sizeof(timeout));
            fields[1] = {R2R_VALUE_STRING, "topic", 5, topic.data(), topic.size(), 0};
        }
        const r2r_value_v1 args{R2R_VALUE_OBJECT, nullptr, 0, fields, 2, 0};
        return call_value_envelope(operation, args, input, receiver, receiver_context, exception);
    }
    int call_value_envelope(const char* operation, const r2r_value_v1& args, const r2r_value_v1* input,
                            r2r_value_receiver_v1 receiver, void* receiver_context, std::exception_ptr* exception) const {
        r2r_value_v1 fields[2] = {args, input ? *input : r2r_value_v1{}};
        fields[0].name = "args";
        fields[0].name_size = 4;
        fields[1].name = "value";
        fields[1].name_size = 5;
        const r2r_value_v1 envelope{R2R_VALUE_OBJECT, nullptr, 0, fields, 2, 0};
        return call_value_checked(operation, nullptr, &envelope, receiver, receiver_context, exception);
    }
    int call_value_checked(const char* operation, const char* text, const r2r_value_v1* input,
                           r2r_value_receiver_v1 receiver, void* receiver_context, std::exception_ptr* exception) const {
        r2r_buffer_v1 error{};
        const int status = host_->call_value(host_->context, operation, text, input, receiver, receiver_context, &error);
        struct Release {const r2r_host_v1* host;r2r_buffer_v1 value;~Release(){host->release(value);}} release{host_,error};
        if(exception && *exception)std::rethrow_exception(*exception);
        if(status<0)throw std::runtime_error(error.size?std::string(reinterpret_cast<const char*>(error.data),error.size):"topic value call failed");
        return status;
    }
    mutable std::vector<std::shared_ptr<TopicSubscription>> subscriptions_;
};
class Result {
public:
    Result(Json data=Json::object()) : value_(Json::object()) {
        if (!data.is_object()) throw std::invalid_argument("serve() must return an object or context.result()");
        value_["success"]=true;value_["message"]="OK";value_["data"]=std::move(data);
    }
    Result(Json::initializer_list_t data) : Result(Json(data)) {}
    static Result outcome(Json data, bool success=true, std::string message="OK", Json checkpoint=nullptr) {
        if (!checkpoint.is_null() && !checkpoint.is_object()) throw std::invalid_argument("checkpoint must be an object");
        Result result;
        result.value_["success"]=success;result.value_["message"]=std::move(message);result.value_["data"]=std::move(data);
        if (!checkpoint.is_null()) result.value_["checkpoint"]=std::move(checkpoint);
        return result;
    }
    const Json& to_json() const { return value_; }
    Json take_json() && { return std::move(value_); }
private:
    Json value_;
};

class InvocationContext : public Context {
public:
    const std::string request_id, operation_id, service_id, instance_id, replica_id;
    const Json activation, device_grants, invocation, replica_context;
    const std::string affinity_key;
    const std::string invocation_id, parent_id, batch_id;
    InvocationContext(const r2r_host_v1* host, const Json& context)
        : Context(host,context),
          request_id(context.value("request_id",step_id)),
          operation_id(context.value("operation_id",request_id)),
          service_id(context.value("service_id",step_id)), instance_id(context.value("instance_id","")), replica_id(service_id),
          activation(context.value("activation",Json::object())),
          device_grants(context.value("device_grants",Json::array())),
          invocation(context.contains("invocation")?context.at("invocation"):default_invocation(session_id,request_id,activation)),
          replica_context(context.value("replica_context",Json::object())),
          affinity_key(replica_context.value("affinity_key",std::string())),
          invocation_id(invocation.at("invocation_id")), parent_id(invocation.at("parent_id")), batch_id(invocation.at("batch_id")) {}
    ~InvocationContext() { close_subscriptions(); }
    Result result(Json data=Json::object(), bool success=true, std::string message="OK", Json checkpoint=nullptr) const {
        return Result::outcome(std::move(data),success,std::move(message),std::move(checkpoint));
    }
    Json stopped(Json evidence=nullptr) const {
        const auto id=activation.value("activation_id",std::string());
        if (session_id.empty() || id.rfind(session_id+"/",0)!=0 || id.size()<=session_id.size()+1 ||
            id.find('/',session_id.size()+1)!=std::string::npos || (!evidence.is_null() && !evidence.is_object()))
            throw std::invalid_argument("a scheduler activation and object stop evidence are required");
        Json receipt={{"schema_version","r2r.stop.v1"},{"activation_id",id},{"stopped",true}};
        if (!device_grants.empty()) receipt["grants"]=device_grants;
        if (!evidence.is_null()) receipt["evidence"]=std::move(evidence);
        return {{"stop_receipt",std::move(receipt)}};
    }
    void report_status(bool healthy=true, const Json& details=Json::object()) const {
        if(!details.is_object())throw std::invalid_argument("health details must be an object");
        request("report_status",{{"healthy",healthy},{"details",details}});
    }
private:
    static Json default_invocation(const std::string& session,const std::string& request,const Json& activation) {
        const auto scope=activation.value("scope_id",std::string("task"));
        return {{"invocation_id",session+"/"+request},{"parent_id",""},
            {"batch_id",session+"/"+(scope=="task"?scope:scope+"/"+std::to_string(activation.value("round",1)))}};
    }
};

class StreamContext : public InvocationContext {
public:
    const std::string input_id, partition_key;
    const uint64_t sequence, generation;
    StreamContext(const r2r_host_v1* host, const Json& value)
        : InvocationContext(host,value), input_id(value.at("input_id").get<std::string>()),
          partition_key(value.at("partition_key").get<std::string>()),
          sequence(value.at("sequence").get<uint64_t>()), generation(value.at("generation").get<uint64_t>()) {}
};

struct StateContext {
    const std::string affinity_key, state_format, request_id, replica_id, update_id;
    const uint64_t version, epoch;
    explicit StateContext(const Json& value)
        : affinity_key(value.value("affinity_key",std::string())),
          state_format(value.value("state_format",std::string())),
          request_id(value.value("request_id",std::string())),
          replica_id(value.value("replica_id",std::string())),
          update_id(value.value("update_id",std::string())),
          version(value.value("version",uint64_t(0))), epoch(value.value("epoch",uint64_t(1))) {}
};
class Primitive {
public:
    Json config=Json::object();
    virtual ~Primitive() = default;
    virtual void init(const Json&) {}
    virtual Json execute(Context&) { throw std::runtime_error("implement execute() or serve()"); }
    virtual Result serve(const Json&, InvocationContext&) { throw std::runtime_error("primitive does not support serve()"); }
    virtual Json arbitrate(const Json&, const Json&) { throw std::runtime_error("primitive does not support arbitrate()"); }
    virtual Json arbitrate(const Json& event, const Json& state, InvocationContext&) { return arbitrate(event, state); }
    virtual void configure(const Json&) {}
    virtual void setup() {}
    virtual void teardown() {}
    virtual void cleanup() {}
    // Compatibility for existing Stream handlers; new handlers use execute()/serve().
    virtual Json process_stream(const std::string&, const Json&, StreamContext&) {
        throw std::runtime_error("implement execute()/serve() with stream.processing, or process_stream()");
    }
    virtual Json aggregate_stream_results(const Json&, StreamContext&) {
        throw std::runtime_error("broadcast streams require aggregate_stream_results()");
    }
    virtual Json export_state(const StateContext&) { throw std::runtime_error("implement export_state()"); }
    virtual void import_state(const Json&, const StateContext&) { throw std::runtime_error("implement import_state()"); }
    virtual Json export_delta(const StateContext&) { throw std::runtime_error("implement export_delta()"); }
    virtual void merge_state(const Json&, const StateContext&) { throw std::runtime_error("implement merge_state()"); }
    DeviceLease& acquire_exclusive_device(const std::string& device_id) {
        auto lease=std::make_unique<DeviceLease>(device_id);
        auto& result=*lease;device_leases_.push_back(std::move(lease));return result;
    }
    void release_exclusive_devices() noexcept { device_leases_.clear(); }
private:
    std::vector<std::unique_ptr<DeviceLease>> device_leases_;
};
namespace detail {
inline void release(r2r_buffer_v1 value) { delete[] value.data; }
inline void buffer(const std::string& text, r2r_buffer_v1* out) {
    auto bytes=new uint8_t[text.size()];
    std::memcpy(bytes,text.data(),text.size()); *out={bytes,text.size()};
}
template<class F> int guard(F&& fn, r2r_buffer_v1* out) noexcept {
    try { fn(); return 1; }
    catch (const std::exception& e) { try { buffer(e.what(),out); } catch (...) {} }
    catch (...) { try { buffer("unknown C++ primitive exception",out); } catch (...) {} }
    return -1;
}
template<class T, class=void> struct has_serve : std::bool_constant<false> {};
template<class T> struct has_serve<T,std::void_t<decltype(&T::serve)>>
    : std::bool_constant<!std::is_same_v<decltype(&T::serve),decltype(&Primitive::serve)>> {};
template<class Owner> std::bool_constant<!std::is_same_v<Owner,Primitive>>
    arbitrate_owner(Json (Owner::*)(const Json&,const Json&));
template<class Owner> std::bool_constant<!std::is_same_v<Owner,Primitive>>
    arbitrate_context_owner(Json (Owner::*)(const Json&,const Json&,InvocationContext&));
template<class T, class=void> struct has_legacy_arbitrate : std::false_type {};
template<class T> struct has_legacy_arbitrate<T,std::void_t<decltype(arbitrate_owner(&T::arbitrate))>>
    : decltype(arbitrate_owner(&T::arbitrate)) {};
template<class T, class=void> struct has_context_arbitrate : std::false_type {};
template<class T> struct has_context_arbitrate<T,std::void_t<decltype(arbitrate_context_owner(&T::arbitrate))>>
    : decltype(arbitrate_context_owner(&T::arbitrate)) {};
template<class T> struct has_arbitrate
    : std::bool_constant<has_legacy_arbitrate<T>::value || has_context_arbitrate<T>::value> {};
template<class T, class=void> struct has_execute : std::bool_constant<true> {};
template<class T> struct has_execute<T,std::void_t<decltype(&T::execute)>>
    : std::bool_constant<!std::is_same_v<decltype(&T::execute),decltype(&Primitive::execute)>> {};
template<class T> constexpr bool has_state =
    !std::is_same_v<decltype(&T::export_state),decltype(&Primitive::export_state)> &&
    !std::is_same_v<decltype(&T::import_state),decltype(&Primitive::import_state)>;
template<class T> constexpr bool has_merge_state = has_state<T> &&
    !std::is_same_v<decltype(&T::export_delta),decltype(&Primitive::export_delta)> &&
    !std::is_same_v<decltype(&T::merge_state),decltype(&Primitive::merge_state)>;
template<class T> constexpr bool has_stream =
    !std::is_same_v<decltype(&T::process_stream),decltype(&Primitive::process_stream)>;
template<class T> constexpr bool has_stream_aggregate =
    !std::is_same_v<decltype(&T::aggregate_stream_results),decltype(&Primitive::aggregate_stream_results)>;
template<class T> struct Export {
    static void* create(r2r_buffer_v1* error) noexcept {
        T* value=nullptr; guard([&]{value=new T;},error); return value;
    }
    static int init(void* value,const char* json,r2r_buffer_v1* error) noexcept {
        return guard([&]{static_cast<Primitive*>(static_cast<T*>(value))->init(Json::parse(json));},error);
    }
    static int execute(void* value,const r2r_host_v1* host,const char* json,r2r_buffer_v1* out) noexcept {
        return guard([&]{Context context(host,Json::parse(json)); buffer(static_cast<Primitive*>(static_cast<T*>(value))->execute(context).dump(),out);},out);
    }
    static int cleanup(void* value,r2r_buffer_v1* error) noexcept {
        return guard([&]{static_cast<Primitive*>(static_cast<T*>(value))->cleanup();},error);
    }
    static int invoke(void* value,const r2r_host_v1* host,const char* json,r2r_buffer_v1* out) noexcept {
        return guard([&]{
            auto input=Json::parse(json);
            InvocationContext context(host,input);
            auto* primitive=static_cast<Primitive*>(static_cast<T*>(value));
            Result result;
            if (input.value("interface",std::string("serve"))=="arbitrate") {
                const auto& payload=input.at("payload");
                auto frozen=payload.at("context");
                auto draft=primitive->arbitrate(payload.at("event"),payload.at("context"),context);
                if(frozen.value("schema_version",std::string())=="r2r.arbitration.context.v2")draft=arbitration::response(draft,frozen);
                result=context.result(draft);
            } else result=primitive->serve(input.at("payload"),context);
            buffer(result.to_json().dump(),out);
        },out);
    }
    static int configure(void* value,const char* json,r2r_buffer_v1* out) noexcept {
        return guard([&]{ auto* p=static_cast<Primitive*>(static_cast<T*>(value)); p->config=Json::parse(json); p->configure(p->config); },out);
    }
    static int setup(void* value,r2r_buffer_v1* out) noexcept {
        return guard([&]{static_cast<Primitive*>(static_cast<T*>(value))->setup();},out);
    }
    static int teardown(void* value,r2r_buffer_v1* out) noexcept {
        return guard([&]{auto* p=static_cast<Primitive*>(static_cast<T*>(value));p->teardown();p->release_exclusive_devices();},out);
    }
    static void destroy(void* value) noexcept { delete static_cast<T*>(value); }
    static int state(void* value,const char* operation,const char* json,r2r_buffer_v1* out) noexcept {
        return guard([&]{
            auto input=Json::parse(json); StateContext context(input);
            auto* primitive=static_cast<Primitive*>(static_cast<T*>(value));
            Json result=Json::object();
            if(std::strcmp(operation,"export")==0)result=primitive->export_state(context);
            else if(std::strcmp(operation,"import")==0)primitive->import_state(input.at("state"),context);
            else if(std::strcmp(operation,"delta")==0)result=primitive->export_delta(context);
            else if(std::strcmp(operation,"merge")==0)primitive->merge_state(input.at("delta"),context);
            else throw std::invalid_argument("unsupported state operation");
            if(!result.is_object())throw std::invalid_argument("state hook must return an object");
            buffer(result.dump(),out);
        },out);
    }
    static int stream(void* value,const r2r_host_v1* host,const char* json,r2r_buffer_v1* out) noexcept {
        return guard([&]{
            const auto input=Json::parse(json);
            StreamContext context(host,input);
            auto* primitive=static_cast<Primitive*>(static_cast<T*>(value));
            auto result=input.at("interface")=="aggregate_stream_results"
                ?primitive->aggregate_stream_results(input.at("results"),context)
                :primitive->process_stream(input.at("port"),input.at("message"),context);
            if(!result.is_object())throw std::invalid_argument("Stream handler must return an output-port mapping");
            buffer(result.dump(),out);
        },out);
    }
    static const r2r_plugin_v1* descriptor(const char* id) noexcept {
        static const r2r_plugin_v1 api={R2R_PRIMITIVE_ABI_VERSION,sizeof(r2r_plugin_v1),id,
            create,init,execute,cleanup,destroy,release,
            (has_serve<T>::value?R2R_NATIVE_CAP_SERVE:0u) |
            (has_arbitrate<T>::value?(R2R_NATIVE_CAP_ARBITRATE|R2R_NATIVE_CAP_ARBITRATION_V2):0u) |
            (has_execute<T>::value?R2R_NATIVE_CAP_EXECUTE:0u) |
            (has_state<T>?R2R_NATIVE_CAP_STATE:0u) |
            (has_merge_state<T>?R2R_NATIVE_CAP_MERGE_STATE:0u) |
            (has_stream<T>?R2R_NATIVE_CAP_STREAM:0u) |
            (has_stream_aggregate<T>?R2R_NATIVE_CAP_STREAM_AGGREGATE:0u),
            invoke,configure,setup,teardown,state,stream}; return &api;
    }
};
template<auto Function> class FunctionPrimitive final : public Primitive {
public:
    Json execute(Context& context) override { return Function(context); }
};
}
}
#ifndef R2R_PRIMITIVE_ID
#error "Build with r2r_add_primitive(... MANIFEST r2r_package.yaml)"
#endif
#define R2R_EXPORT_PRIMITIVE(Type) \
extern "C" __attribute__((visibility("default"))) const r2r_plugin_v1* r2r_get_plugin_v1() noexcept { \
    return r2r::detail::Export<Type>::descriptor(R2R_PRIMITIVE_ID); \
}
#define R2R_PRIMITIVE(Function) R2R_EXPORT_PRIMITIVE(r2r::detail::FunctionPrimitive<Function>)
