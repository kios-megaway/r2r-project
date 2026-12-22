#pragma once
#include <r2r/primitive.hpp>
#include <r2r/detail/json_size.hpp>
#include <chrono>
#include <cmath>
#include <limits>
#include <ctime>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <iomanip>
#include <map>
#include <random>
#include <sstream>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/file.h>
#ifdef __linux__
#include <sys/random.h>
#include <cerrno>
#endif

namespace r2r {
inline std::string ros_request_id() {
    std::array<unsigned char,16> bytes{};
    size_t filled=0;
#ifdef __linux__
    while(filled<bytes.size()) {
        const auto count=::getrandom(bytes.data()+filled,bytes.size()-filled,0);
        if(count>0){filled+=size_t(count);continue;}
        if(count<0 && errno==EINTR)continue;
        break;
    }
#endif
    if(filled<bytes.size()) {
        std::random_device random;
        while(filled<bytes.size()) {
            const uint32_t word=random();
            for(size_t n=0;n<4 && filled<bytes.size();++n)bytes[filled++]=static_cast<unsigned char>(word>>(8*n));
        }
    }
    std::string result(32,'0');
    for(size_t n=0;n<bytes.size();++n) {
        result[n*2]="0123456789abcdef"[bytes[n]>>4];result[n*2+1]="0123456789abcdef"[bytes[n]&15];
    }
    return result;
}
inline std::string ros_endpoint_key(const std::string& name) {
    if(name.empty() || name.size()>128 || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos)
        throw std::invalid_argument("invalid ROS endpoint");
    return "r2r/ros2/"+name+"/rpc";
}
inline bool ros_terminal(const std::string& state) {
    return state=="SUCCEEDED" || state=="ABORTED" || state=="CANCELED" || state=="UNKNOWN" || state=="REJECTED";
}
class RosError : public std::runtime_error {
public:
    const std::string code, request_id;
    RosError(std::string code,std::string message,std::string id="") : std::runtime_error(message),code(std::move(code)),request_id(std::move(id)) {}
};
struct RosQoS {
    std::string history="keep_last",reliability="reliable",durability="volatile",liveliness="automatic";
    int depth=10;
    int64_t deadline_ns=0,lifespan_ns=0,liveliness_lease_duration_ns=0;
    Json to_json() const { return {{"history",history},{"depth",depth},{"reliability",reliability},{"durability",durability},
        {"deadline_ns",deadline_ns},{"lifespan_ns",lifespan_ns},{"liveliness",liveliness},{"liveliness_lease_duration_ns",liveliness_lease_duration_ns}}; }
};
struct RosStamp {
    int64_t nanoseconds=0;
    std::string clock_id;
    uint64_t epoch=0;
    int64_t uncertainty_ns=0;
};
class RosTimeAligner {
public:
    RosTimeAligner(std::vector<std::string> channels,int64_t tolerance_ns,size_t max_samples=256)
        : tolerance_(tolerance_ns),limit_(max_samples) {
        if(channels.empty() || tolerance_ns<0 || !limit_ || limit_>65536)throw std::invalid_argument("invalid alignment limits");
        for(const auto& channel:channels)if(!samples_.emplace(channel,std::deque<Sample>{}).second)throw std::invalid_argument("duplicate channel");
    }
    void add(const std::string& channel,const RosStamp& stamp,Json value) {
        if(stamp.clock_id.empty() || stamp.uncertainty_ns<0)throw std::invalid_argument("invalid timestamp");
        const auto domain=std::make_pair(stamp.clock_id,stamp.epoch);
        if(domain_ && *domain_!=domain)throw std::invalid_argument("incomparable clock domains or epochs; reset explicitly");
        auto& samples=samples_.at(channel);domain_=domain;samples.push_back({stamp,std::move(value)});
        std::stable_sort(samples.begin(),samples.end(),[](const auto& a,const auto& b){return a.stamp.nanoseconds<b.stamp.nanoseconds;});
        while(samples.size()>limit_){samples.pop_front();++dropped;}
    }
    std::optional<Json> match(const std::string& reference) {
        auto& samples=samples_.at(reference);if(samples.empty())return std::nullopt;
        auto first=std::move(samples.front());samples.pop_front();Json result=Json::object();
        result[reference]=entry(first,0);
        for(auto& [name,records]:samples_) {
            if(name==reference)continue;
            while(!records.empty() && static_cast<long double>(records.front().stamp.nanoseconds)+tolerance_<first.stamp.nanoseconds){records.pop_front();++dropped;}
            auto best=records.end();long double distance=std::numeric_limits<long double>::infinity();
            for(auto it=records.begin();it!=records.end();++it) {
                const auto delta=std::abs(static_cast<long double>(it->stamp.nanoseconds)-first.stamp.nanoseconds);
                if(delta+it->stamp.uncertainty_ns+first.stamp.uncertainty_ns<=tolerance_ && delta<distance){best=it;distance=delta;}
            }
            result[name]=nullptr;
            if(best!=records.end()){result[name]=entry(*best,best->stamp.nanoseconds-first.stamp.nanoseconds);records.erase(best);}
        }
        return result;
    }
    void reset(){for(auto& [name,records]:samples_)records.clear();domain_.reset();}
    size_t dropped=0;
private:
    struct Sample{RosStamp stamp;Json value;};
    std::map<std::string,std::deque<Sample>> samples_;
    std::optional<std::pair<std::string,uint64_t>> domain_;
    int64_t tolerance_;size_t limit_;
    static Json entry(const Sample& sample,int64_t delta) {
        return {{"stamp",{{"nanoseconds",sample.stamp.nanoseconds},{"clock_id",sample.stamp.clock_id},{"epoch",sample.stamp.epoch},{"uncertainty_ns",sample.stamp.uncertainty_ns}}},
                {"value",sample.value},{"delta_ns",delta}};
    }
};
inline Json ros_transform_point(const Json& point,const Json& transform) {
    const auto& value=transform.at("transform");const auto& q=value.at("rotation");
    double x=q.at("x"),y=q.at("y"),z=q.at("z"),w=q.at("w");
    const double norm=std::sqrt(x*x+y*y+z*z+w*w);
    if(!std::isfinite(norm) || norm<1e-12 || std::abs(norm-1)>1e-3)throw std::invalid_argument("invalid transform quaternion");
    x/=norm;y/=norm;z/=norm;w/=norm;
    const double px=point.at("x"),py=point.at("y"),pz=point.at("z");
    const double dx=value.at("translation").at("x"),dy=value.at("translation").at("y"),dz=value.at("translation").at("z");
    for(double v:{px,py,pz,dx,dy,dz})if(!std::isfinite(v))throw std::invalid_argument("invalid point or transform translation");
    const double tx=2*(y*pz-z*py),ty=2*(z*px-x*pz),tz=2*(x*py-y*px);
    return {{"x",px+w*tx+y*tz-z*ty+dx},{"y",py+w*ty+z*tx-x*tz+dy},{"z",pz+w*tz+x*ty-y*tx+dz}};
}
inline Json ros_transform_stamped_point(const Json& message,const Json& transform) {
    const auto& header=message.at("header");const auto& stamp=header.at("stamp");
    const int64_t ns=stamp.at("sec").get<int64_t>()*1000000000+stamp.at("nanosec").get<int64_t>();
    if(header.at("frame_id")!=transform.at("child_frame_id"))throw std::invalid_argument("point frame does not match transform source");
    if(!ns || transform.at("requested_stamp_ns")!=ns)throw std::invalid_argument("lookup must use the point acquisition timestamp");
    for(const auto* key:{"clock_id","clock_epoch"})if(message.contains(key) && !message.at(key).is_null() && message.at(key)!=transform.at(key))throw std::invalid_argument("point and transform clocks differ");
    return {{"header",{{"stamp",stamp},{"frame_id",transform.at("header").at("frame_id")}}},{"point",ros_transform_point(message.at("point"),transform)},
            {"clock_id",transform.at("clock_id")},{"clock_epoch",transform.at("clock_epoch")}};
}
class RosRequest;
class RosPublisher;
class RosSubscription;
class RosBridgeClient {
public:
    RosBridgeClient(const Context& context,const std::string& endpoint="default",int timeout_ms=3000,std::string secret_file="")
        : state_(std::make_shared<State>(context,ros_endpoint_key(endpoint),timeout_ms,std::move(secret_file))) {}
    Json call(const std::string& operation,Json fields=Json::object()) const {
        if(operation!="describe") {bool bound;{std::lock_guard<std::mutex> lock(state_->mutex);bound=!state_->description.is_null();}if(!bound)describe();}
        fields["protocol"]="r2r.ros.v1";fields["operation"]=operation;
        {std::lock_guard<std::mutex> lock(state_->mutex);fields["epoch"]=state_->epoch;}
        fields["session_id"]=state_->context.session_id;fields["step_id"]=state_->context.step_id;
        std::string key,encoding;{std::lock_guard<std::mutex> lock(state_->mutex);key=operation=="describe"?state_->key:state_->rpc_key;encoding=operation=="describe"?"json":state_->encoding;}
        Json response,args={{"key",key},{"timeout_ms",state_->timeout},{"secret_file",state_->secret},{"encoding",encoding}};
        if(operation!="describe"){std::lock_guard<std::mutex> lock(state_->mutex);if(state_->local_endpoint.is_object())args["local_endpoint"]=state_->local_endpoint;}
        try { response=state_->context.ros_rpc("query",args,fields); }
        catch(const std::runtime_error& error) {throw RosError("UNAVAILABLE",error.what(),fields.value("request_id",std::string()));}
        if(response.value("protocol",std::string())!="r2r.ros.v1")throw RosError("PROTOCOL_MISMATCH","unexpected ROS bridge protocol");
        if(!response.value("ok",false))throw RosError(response.value("code","ERROR"),response.value("message","bridge rejected request"),fields.value("request_id",std::string()));
        return std::move(response.at("data"));
    }
    Json describe() const {
        auto info=call("describe");
        std::lock_guard<std::mutex> lock(state_->mutex);state_->epoch=info.at("epoch");state_->rpc_key=info.at("rpc_key");state_->description=info;
        state_->local_endpoint=state_->context.ros_rpc_local_supported()?info.value("local_rpc",Json()):Json();
        state_->encoding="json";
        if(state_->context.ros_rpc_value_supported() && info.contains("rpc_encodings") && info.at("rpc_encodings").is_array())
            for(const auto& encoding:info.at("rpc_encodings"))if(encoding=="msgpack")state_->encoding="msgpack";
        return info;
    }
    RosRequest call_service(const std::string& name,const Json& request,const std::string& type="",const std::string& id="",int result_wait_ms=1) const;
    RosRequest send_goal(const std::string& name,const Json& goal,const std::string& type="",const std::string& id="",int result_wait_ms=0) const;
    RosRequest request(const std::string& id) const;
    Json clock() const { return call("clock"); }
    Json lookup_transform(const std::string& target,const std::string& source,int64_t stamp_ns=0,int timeout_ms=100,
                          const Json& clock_id=nullptr,const Json& epoch=nullptr) const {
        return call("lookup_transform",{{"target_frame",target},{"source_frame",source},{"stamp_ns",stamp_ns},{"timeout_ms",timeout_ms},
                                        {"clock_id",clock_id},{"clock_epoch",epoch}});
    }
    Json transform_point(const std::string& target,const Json& message,int timeout_ms=100) const {
        const auto& header=message.at("header");const auto& stamp=header.at("stamp");
        const int64_t ns=stamp.at("sec").get<int64_t>()*1000000000+stamp.at("nanosec").get<int64_t>();
        return ros_transform_stamped_point(message,lookup_transform(target,header.at("frame_id"),ns,timeout_ms,message.value("clock_id",Json()),message.value("clock_epoch",Json())));
    }
    RosPublisher publisher(const std::string& topic,const RosQoS& qos={}) const;
    RosSubscription subscriber(const std::string& topic,const RosQoS& qos={}) const;
private:
    struct State {
        Context context;std::string key,rpc_key;int timeout;std::string secret,epoch,encoding="json";Json description,local_endpoint;std::map<std::string,std::string> hashes;std::mutex mutex;
        State(const Context& context,std::string key,int timeout,std::string secret) : context(context),key(std::move(key)),timeout(timeout),secret(std::move(secret)) {
            if(this->secret.empty()) {const char* file=std::getenv("R2R_ROS_SECRET_FILE");if(file)this->secret=file;}
        }
    };
    std::shared_ptr<State> state_;
    RosRequest start(const std::string& kind,const std::string& name,const Json& payload,const std::string& type,const std::string& id,int result_wait_ms) const;
};
class RosRequest {
public:
    const std::string request_id;
    RosRequest(RosBridgeClient client,std::string id,Json initial=nullptr) : request_id(std::move(id)),client_(std::move(client)),initial_(std::move(initial)) {}
    Json status() const { return client_.call("status",{{"request_id",request_id}}); }
    Json cancel() const { return client_.call("cancel",{{"request_id",request_id}}); }
    Json feedback(uint64_t after=0) const { return client_.call("feedback",{{"request_id",request_id},{"after",after}}); }
    Json wait(double timeout_s=30) const {
        if(initial_.is_object() && initial_.value("state",std::string())!="UNKNOWN" && ros_terminal(initial_.value("state",std::string())))return initial_;
        auto end=std::chrono::steady_clock::now()+std::chrono::duration<double>(timeout_s);
        while(true) {const auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(end-std::chrono::steady_clock::now()).count();
            auto current=client_.call("wait",{{"request_id",request_id},{"timeout_ms",std::max<int64_t>(0,std::min<int64_t>(1000,remaining))}});if(ros_terminal(current.at("state")))return current;
            if(std::chrono::steady_clock::now()>=end)throw RosError("WAIT_TIMEOUT","request is still active",request_id);
            std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
    }
    Json result(double timeout_s=30) const & {
        if(initial_.is_object() && initial_.value("state",std::string())=="SUCCEEDED")return initial_.at("result");
        auto current=wait(timeout_s);
        if(current["state"]!="SUCCEEDED")throw RosError(current.at("state"),current.value("message",std::string()),request_id);
        return std::move(current.at("result"));
    }
    Json result(double timeout_s=30) && {
        if(initial_.is_object() && initial_.value("state",std::string())=="SUCCEEDED")return std::move(initial_.at("result"));
        return static_cast<const RosRequest&>(*this).result(timeout_s);
    }
private:RosBridgeClient client_;Json initial_;
};
inline RosRequest RosBridgeClient::start(const std::string& kind,const std::string& name,const Json& payload,const std::string& type,const std::string& id,int result_wait_ms) const {
    if(result_wait_ms<0 || result_wait_ms>10)throw std::invalid_argument("result_wait_ms must be 0..10");
    bool bound;{std::lock_guard<std::mutex> lock(state_->mutex);bound=!state_->description.is_null();}
    if(!bound)describe();
    std::string actual,hash;
    {std::lock_guard<std::mutex> lock(state_->mutex);
     const auto& targets=state_->description.at(kind+"s");
     if(!targets.contains(name))throw RosError("UNKNOWN_TARGET",name);
     const auto& target=targets.at(name);actual=target.at("type");
     if(!type.empty() && actual!=type)throw RosError("TYPE_MISMATCH","interface type differs");
     auto& value=state_->hashes[actual];
     if(value.empty())value=state_->context.ros_interface_hash(actual);
     hash=value;
     if(hash!=target.at("interface_hash"))throw RosError("TYPE_MISMATCH","interface structure differs");}
    const auto identity=id.empty()?ros_request_id():id;
    Json fields={{"kind",kind},{"target",name},{"request_id",identity},{"interface_hash",hash},{"result_wait_ms",result_wait_ms}};
    fields["payload"]=payload;
    auto initial=call("submit",std::move(fields));
    return RosRequest(*this,identity,std::move(initial));
}
inline RosRequest RosBridgeClient::call_service(const std::string& name,const Json& request,const std::string& type,const std::string& id,int result_wait_ms) const {return start("service",name,request,type,id,result_wait_ms);}
inline RosRequest RosBridgeClient::send_goal(const std::string& name,const Json& goal,const std::string& type,const std::string& id,int result_wait_ms) const {return start("action",name,goal,type,id,result_wait_ms);}
inline RosRequest RosBridgeClient::request(const std::string& id) const {return RosRequest(*this,id);}
inline RosBridgeClient Context::ros_bridge(const std::string& endpoint,int timeout_ms,const std::string& secret) const {return RosBridgeClient(*this,endpoint,timeout_ms,secret);}
class RosPublisher {
public:
    RosPublisher(RosBridgeClient client,std::string topic,const RosQoS& qos) : client_(std::move(client)),topic_(std::move(topic)),id_(ros_request_id()) {
        client_.describe();client_.call("topic_open_writer",{{"topic",topic_},{"writer_id",id_},{"qos",qos.to_json()}});
        const bool automatic=qos.liveliness=="automatic" && qos.liveliness_lease_duration_ns>0;
        const auto interval=automatic?std::min<int64_t>(20000000000LL,std::max<int64_t>(1000000,qos.liveliness_lease_duration_ns/3)):20000000000LL;
        thread_=std::thread([this,interval,automatic] {
            std::unique_lock<std::mutex> lock(heartbeat_mutex_);
            while(!changed_.wait_for(lock,std::chrono::nanoseconds(interval),[&]{return closed_.load();})) {
                lock.unlock();try {if(automatic)assert_liveliness();else client_.call("topic_keepalive",{{"topic",topic_},{"writer_id",id_}});}catch(...){closed_=true;}lock.lock();
            }
        });
    }
    ~RosPublisher(){try{close();}catch(...) {}}
    RosPublisher(const RosPublisher&)=delete;RosPublisher& operator=(const RosPublisher&)=delete;
    Json publish(const Json& message) {std::lock_guard<std::mutex> lock(write_mutex_);if(closed_)throw std::runtime_error("publisher closed");
        auto response=client_.call("topic_write",{{"topic",topic_},{"writer_id",id_},{"sequence",sequence_},{"message",message}});++sequence_;return response;}
    Json assert_liveliness() const {return client_.call("topic_assert_liveliness",{{"topic",topic_},{"writer_id",id_}});}
    void close() {bool was_closed=closed_.exchange(true);changed_.notify_all();if(thread_.joinable())thread_.join();
        if(!was_closed)client_.call("topic_close_writer",{{"topic",topic_},{"writer_id",id_}});}
private:
    RosBridgeClient client_;std::string topic_,id_;uint64_t sequence_=0;std::atomic<bool> closed_{false};
    std::thread thread_;std::mutex heartbeat_mutex_,write_mutex_;std::condition_variable changed_;
};
class RosSubscription {
public:
    RosSubscription(RosBridgeClient client,std::string topic,const RosQoS& qos) : client_(std::move(client)),topic_(std::move(topic)),id_(ros_request_id()) {
        client_.describe();cursor_=client_.call("topic_open_reader",{{"topic",topic_},{"reader_id",id_},{"qos",qos.to_json()}}).at("cursor");
        thread_=std::thread([this]{
            std::unique_lock<std::mutex> lock(heartbeat_mutex_);
            while(!changed_.wait_for(lock,std::chrono::seconds(20),[&]{return closed_.load();})) {
                lock.unlock();try{client_.call("topic_keepalive",{{"topic",topic_},{"reader_id",id_}});}catch(...){closed_=true;}lock.lock();
            }
        });
    }
    ~RosSubscription(){try{close();}catch(...) {}}
    RosSubscription(const RosSubscription&)=delete;RosSubscription& operator=(const RosSubscription&)=delete;
    std::optional<Json> read(double timeout_s=1) {
        const auto end=std::chrono::steady_clock::now()+std::chrono::duration<double>(timeout_s);
        while(true) {
            const auto started=std::chrono::steady_clock::now();
            const auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(end-started).count();
            auto value=client_.call("topic_read",{{"topic",topic_},{"reader_id",id_},{"after",cursor_},{"wait_ms",std::max<int64_t>(0,std::min<int64_t>(500,remaining))}});
            if(value.at("gap").get<bool>())throw RosError("HISTORY_GAP","reader fell behind retained history");
            if(!value.at("samples").empty()) {
                auto sample=value.at("samples").at(0);cursor_=sample.at("sequence");
                const auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-started).count();
                if(sample.contains("remaining_lifespan_ns") && !sample.at("remaining_lifespan_ns").is_null() && sample.at("remaining_lifespan_ns").get<int64_t>()<=elapsed)continue;
                return sample;
            }
            if(std::chrono::steady_clock::now()>=end)return std::nullopt;
            std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    }
    Json stats() const {return client_.call("topic_status",{{"topic",topic_}});}
    void close() {const bool previous=closed_.exchange(true);changed_.notify_all();if(thread_.joinable())thread_.join();
        if(!previous)client_.call("topic_close_reader",{{"topic",topic_},{"reader_id",id_}});}
private:
    RosBridgeClient client_;std::string topic_,id_;uint64_t cursor_=0;std::atomic<bool> closed_{false};
    std::thread thread_;std::mutex heartbeat_mutex_;std::condition_variable changed_;
};
inline RosPublisher RosBridgeClient::publisher(const std::string& topic,const RosQoS& qos) const {return RosPublisher(*this,topic,qos);}
inline RosSubscription RosBridgeClient::subscriber(const std::string& topic,const RosQoS& qos) const {return RosSubscription(*this,topic,qos);}

struct RosOutcome {
    std::string state;Json result;std::string message;
    RosOutcome(Json result=Json::object()) : state("SUCCEEDED"),result(std::move(result)) {}
    RosOutcome(Result result) {
        auto value=std::move(result).take_json();state=value.value("success",true)?"SUCCEEDED":"ABORTED";
        this->result=std::move(value.at("data"));message=value.value("message",std::string());
    }
    RosOutcome(std::string state,Json result,std::string message="") : state(std::move(state)),result(std::move(result)),message(std::move(message)) {}
};
class RosInvocation : public Context {
public:
    const std::string request_id,operation_id,invocation_id,parent_id,batch_id;
    RosInvocation(const Context& context,std::string id,std::function<bool()> cancelled,std::function<void(const Json&)> feedback)
        : Context(context),request_id(std::move(id)),operation_id(request_id),invocation_id(session_id+"/"+request_id),parent_id(""),batch_id(session_id+"/task"),
          cancelled_(std::move(cancelled)),feedback_(std::move(feedback)) {}
    bool cancelled() const {return Context::cancelled() || cancelled_();}
    void feedback(const Json& value) const {feedback_(value);}
    Result result(Json value=Json::object(),bool success=true,std::string message="OK") const {return Result::outcome(std::move(value),success,std::move(message));}
    RosOutcome canceled(Json value,std::string message="") const {return {"CANCELED",std::move(value),std::move(message)};}
    RosOutcome abort(Json value,std::string message="") const {return {"ABORTED",std::move(value),std::move(message)};}
private:std::function<bool()> cancelled_;std::function<void(const Json&)> feedback_;
};
class RosProvider {
public:
    using Handler=std::function<RosOutcome(const Json&,RosInvocation&)>;
    RosProvider(const Context& context,const std::string& endpoint="provider",std::string secret="",std::string ledger="",size_t max_pending=16,int retention_s=3600)
        : context_(context),key_(ros_endpoint_key(endpoint)),epoch_(ros_request_id()),rpc_key_(key_.substr(0,key_.size()-3)+"instances/"+epoch_+"/rpc"),secret_(std::move(secret)),ledger_(std::move(ledger)),limit_(max_pending),retention_(retention_s) {
        if(secret_.empty()) {const char* file=std::getenv("R2R_ROS_SECRET_FILE");if(file)secret_=file;}
        if(limit_<1 || limit_>1024 || retention_s<0)throw std::invalid_argument("invalid provider queue capacity");
        if(!ledger_.empty()) {
            const auto parent=std::filesystem::path(ledger_).parent_path();
            if(!parent.empty())std::filesystem::create_directories(parent);
            ledger_lock_.fd=::open((ledger_+".lock").c_str(),O_RDWR|O_CREAT|O_NOFOLLOW,0600);
            if(ledger_lock_.fd<0 || ::flock(ledger_lock_.fd,LOCK_EX|LOCK_NB)) {if(ledger_lock_.fd>=0)::close(ledger_lock_.fd);ledger_lock_.fd=-1;throw std::runtime_error("provider ledger already in use");}
        }
        if(!ledger_.empty() && std::filesystem::exists(ledger_)) {
            if(std::filesystem::file_size(ledger_)>64*1024*1024)throw std::runtime_error("provider ledger exceeds limit");
            std::ifstream file(ledger_);file>>records_;
            if(!records_.is_object() || records_.size()>4096)throw std::runtime_error("invalid provider ledger");
            for(auto& item:records_.items()) {
                auto& record=item.value();
                if(record.at("fingerprint").is_string())record["fingerprint"]=Json::parse(record.at("fingerprint").get_ref<const std::string&>());
                if(!ros_terminal(record.at("state"))) {record["state"]="UNKNOWN";record["message"]="provider restarted; outcome unknown";}
            }
            persist();
        }
    }
    ~RosProvider(){try{close();}catch(...) {}}
    RosProvider& service(std::string name,std::string type,Handler handler) {return add("service",std::move(name),std::move(type),std::move(handler));}
    RosProvider& action(std::string name,std::string type,Handler handler) {return add("action",std::move(name),std::move(type),std::move(handler));}
    void start() {
        if(started_)return;
        context_.ros_rpc("declare",{{"key",key_},{"secret_file",secret_},{"max_pending",std::min<size_t>(1024,limit_+16)}});started_=true;
        context_.ros_rpc("declare",{{"key",rpc_key_},{"secret_file",secret_},{"max_pending",std::min<size_t>(1024,limit_+16)},{"local",context_.ros_rpc_local_supported()}});
        if(context_.ros_rpc_local_supported())local_endpoint_=context_.ros_rpc("local_endpoint",{{"key",rpc_key_}});
        receiver_.emplace_back([this] {receive(key_);});receiver_.emplace_back([this] {receive(rpc_key_);});
    }
    void serve() {start();try{while(!stopped_ && !context_.cancelled())process_one(100);}catch(...){close();throw;}close();}
    bool process_one(int timeout_ms=100) {
        Work work;
        {std::unique_lock<std::mutex> lock(mutex_);changed_.wait_for(lock,std::chrono::milliseconds(timeout_ms),[&]{return stopped_ || !queue_.empty();});
         if(queue_.empty())return false;work=std::move(queue_.front());queue_.pop_front();
         auto record=records_.find(work.id);
         if(record==records_.end() || ros_terminal(record->at("state")))return true;
         if(!record->at("cancel_requested").get<bool>())(*record)["state"]="EXECUTING";persist(work.id);}
        RosInvocation invocation(context_,work.id,[this,id=work.id] {std::lock_guard<std::mutex> lock(mutex_);return stopped_ || records_.at(id).at("cancel_requested").get<bool>();},
            [this,id=work.id](const Json& value){std::lock_guard<std::mutex> lock(mutex_);auto& record=records_.at(id);if(ros_terminal(record.at("state")))return;
                auto& feedback=record["feedback"];uint64_t seq=record.at("feedback_sequence").get<uint64_t>()+1;record["feedback_sequence"]=seq;
                feedback.push_back({{"sequence",seq},{"data",value}});if(feedback.size()>64)feedback.erase(feedback.begin());persist(id);});
        try {auto result=work.handler(*work.payload,invocation);std::lock_guard<std::mutex> lock(mutex_);auto& record=records_.at(work.id);
             record["state"]=std::move(result.state);record["result"]=std::move(result.result);record["message"]=std::move(result.message);persist(work.id,true);changed_.notify_all();}
        catch(const std::exception& error) {std::lock_guard<std::mutex> lock(mutex_);if(!ros_terminal(records_[work.id].at("state"))) {records_[work.id]["state"]="ABORTED";records_[work.id]["message"]=error.what();persist(work.id);changed_.notify_all();}}
        flush_waiters();return true;
    }
    void close() {stopped_=true;changed_.notify_all();flush_waiters();for(auto& thread:receiver_)if(thread.joinable())thread.join();
        if(started_){context_.ros_rpc("undeclare",{{"key",key_}});context_.ros_rpc("undeclare",{{"key",rpc_key_}});started_=false;}}
private:
    struct Waiter {std::string key,id,encoding;uint64_t query_id;std::chrono::steady_clock::time_point deadline;};
    std::vector<Waiter> waiters_;
    std::atomic<size_t> waiting_{0};
    struct Entry{std::string type,hash;Handler handler;};
    // Nonterminal ledger entries retain their immutable payload until the handler returns.
    struct Work{std::string id;const Json* payload=nullptr;Handler handler;};
    Context context_;std::string key_,epoch_,rpc_key_,secret_,ledger_;size_t limit_;struct FileLock {int fd=-1;~FileLock(){if(fd>=0)::close(fd);}} ledger_lock_;int retention_;size_t total_bytes_=0;std::map<std::string,size_t> record_sizes_;std::map<std::string,std::pair<size_t,size_t>> payload_sizes_;std::time_t last_gc_=0;std::map<std::pair<std::string,std::string>,Entry> handlers_;
    Json local_endpoint_;Json records_=Json::object();std::deque<Work> queue_;std::mutex mutex_;std::condition_variable changed_;std::atomic<bool> stopped_{false};bool started_=false;std::vector<std::thread> receiver_;
    RosProvider& add(std::string kind,std::string name,std::string type,Handler handler) {
        if(started_ || handlers_.count({kind,name}))throw std::invalid_argument("register unique handlers before starting provider");
        auto hash=context_.ros_interface_hash(type);handlers_[{std::move(kind),std::move(name)}]={std::move(type),std::move(hash),std::move(handler)};return *this;
    }
    size_t record_size(const std::string& id,bool result_changed=false) {
        const auto& record=records_.at(id);auto found=payload_sizes_.find(id);
        if(found==payload_sizes_.end())found=payload_sizes_.emplace(id,std::make_pair(detail::json_serialized_size(record.at("fingerprint")),detail::json_serialized_size(record.at("result")))).first;
        else if(result_changed)found->second.second=detail::json_serialized_size(record.at("result"));
        size_t size=2;
        for(auto it=record.begin();it!=record.end();++it) {
            if(it!=record.begin())++size;size+=detail::json_string_size(it.key())+1;
            size+=it.key()=="fingerprint"?found->second.first:it.key()=="result"?found->second.second:detail::json_serialized_size(it.value());
        }
        return size;
    }
    void persist(const std::string& id="",bool result_changed=false) {
        try {
            if(!id.empty()) {
                auto& record=records_.at(id);record["updated_at"]=std::time(nullptr);
                const auto size=record_size(id,result_changed);
                total_bytes_+=size-record_sizes_[id];record_sizes_[id]=size;
            } else {total_bytes_=0;record_sizes_.clear();payload_sizes_.clear();for(const auto& item:records_.items()) {auto size=record_size(item.key());record_sizes_[item.key()]=size;total_bytes_+=size;}}
            if(total_bytes_>64*1024*1024)throw std::runtime_error("provider ledger exceeds limit");
            if(ledger_.empty())return;
            auto stored=records_;
            for(auto& item:stored.items())item.value()["fingerprint"]=item.value().at("fingerprint").dump();
            const auto text=stored.dump();
            if(text.size()>64*1024*1024)throw std::runtime_error("provider ledger exceeds limit");
            const auto parent=std::filesystem::path(ledger_).parent_path();if(!parent.empty())std::filesystem::create_directories(parent);
            const auto temporary=ledger_+"."+epoch_+".tmp";
            const int fd=::open(temporary.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0600);
            if(fd<0)throw std::runtime_error("cannot create provider ledger");
            bool ok=true;size_t offset=0;
            while(offset<text.size()){auto written=::write(fd,text.data()+offset,text.size()-offset);if(written<=0){ok=false;break;}offset+=size_t(written);}
            if(::fsync(fd))ok=false;::close(fd);
            if(!ok || ::rename(temporary.c_str(),ledger_.c_str())){::unlink(temporary.c_str());throw std::runtime_error("cannot persist provider outcome");}
            const int directory=::open((parent.empty()?std::filesystem::path("."):parent).c_str(),O_RDONLY|O_DIRECTORY);
            if(directory<0)throw std::runtime_error("cannot open provider ledger directory");
            const int synchronized=::fsync(directory);::close(directory);
            if(synchronized)throw std::runtime_error("cannot synchronize provider ledger directory");
        } catch(const std::exception& error) {
            if(!id.empty() && records_.contains(id)) {
                auto& record=records_.at(id);record["state"]="UNKNOWN";record["result"]=nullptr;record["feedback"]=Json::array();
                record["message"]=std::string("outcome persistence failed: ")+std::string(error.what()).substr(0,256);
                const auto size=record_size(id,true);total_bytes_=total_bytes_-record_sizes_[id]+size;record_sizes_[id]=size;
            }
            throw;
        }
    }

    static Json public_record(const Json& record) {
        Json result=Json::object();
        for(auto it=record.begin();it!=record.end();++it)if(it.key()!="fingerprint")result[it.key()]=it.value();
        return result;
    }
    Json dispatch(Json& request) {
        const std::string operation=request.at("operation");std::lock_guard<std::mutex> lock(mutex_);
        if(operation=="describe") {Json info={{"epoch",epoch_},{"rpc_key",rpc_key_},{"services",Json::object()},{"actions",Json::object()}};
            for(const auto& [key,entry]:handlers_)info[key.first+"s"][key.second]={{"type",entry.type},{"interface_hash",entry.hash}};
            if(context_.ros_rpc_value_supported())info["rpc_encodings"]={"msgpack","json"};
            if(local_endpoint_.is_object())info["local_rpc"]=local_endpoint_;return info;}
        if(request.value("epoch",std::string())!=epoch_ && operation!="status" && operation!="feedback" && operation!="wait")throw RosError("STALE_EPOCH","provider restarted");
        const std::string id=request.at("request_id");
        if(id.size()!=32 || id.find_first_not_of("0123456789abcdef")!=std::string::npos)throw RosError("INVALID_REQUEST","invalid request_id");
        if(operation=="submit") {
            const auto wait=request.value("result_wait_ms",Json(0));
            if(!wait.is_number_integer() || wait.is_boolean() || wait<0 || wait>10)throw RosError("INVALID_REQUEST","result_wait_ms must be 0..10");
            const auto now=std::time(nullptr);
            if(now-last_gc_>=1) {
                for(auto it=records_.begin();it!=records_.end();) {
                    if(ros_terminal(it.value().at("state")) && now-it.value().value("updated_at",now)>retention_) {
                        total_bytes_-=record_sizes_[it.key()];record_sizes_.erase(it.key());payload_sizes_.erase(it.key());it=records_.erase(it);
                    } else ++it;
                }
                last_gc_=now;
            }
            const std::string kind=request.at("kind"),target=request.at("target");auto entry=handlers_.find({kind,target});
            if(entry==handlers_.end())throw RosError("UNKNOWN_TARGET",target);
            if(request.at("interface_hash")!=entry->second.hash)throw RosError("TYPE_MISMATCH","interface structure differs");
            Json identity={{"kind",kind},{"target",target}};identity["payload"]=std::move(request.at("payload"));
            if(records_.contains(id)) {if(!detail::same_json_identity(records_[id].at("fingerprint"),identity))throw RosError("REQUEST_CONFLICT","request_id belongs to another payload");return public_record(records_[id]);}
            if(queue_.size()>=limit_ || records_.size()>=4096)throw RosError("OVERLOADED","provider capacity reached");
            records_[id]={{"request_id",id},{"target",target},{"kind",kind},{"state","PENDING"},{"result",nullptr},{"message",""},
                          {"cancel_requested",false},{"cancel_accepted",false},{"feedback",Json::array()},{"feedback_sequence",0},{"created_at",now}};
            records_[id]["fingerprint"]=std::move(identity);
            try {persist(id);}catch(...) {total_bytes_-=record_sizes_[id];record_sizes_.erase(id);payload_sizes_.erase(id);records_.erase(id);throw;}
            queue_.push_back({id,&records_[id].at("fingerprint").at("payload"),entry->second.handler});changed_.notify_all();return public_record(records_[id]);
        }
        if(!records_.contains(id))throw RosError("UNKNOWN_REQUEST","request is unknown or retention expired");
        auto& record=records_[id];
        if(operation=="status" || operation=="wait")return public_record(record);
        if(operation=="cancel") {
            if(record.at("kind")=="service" || ros_terminal(record.at("state")))return {{"accepted",false},{"state",record.at("state")}};
            record["cancel_requested"]=true;record["cancel_accepted"]=true;record["state"]="CANCELING";persist(id);return {{"accepted",true},{"state","CANCELING"}};
        }
        if(operation=="feedback") {
            uint64_t after=request.value("after",uint64_t(0));Json feedback=Json::array();
            for(const auto& item:record.at("feedback"))if(item.at("sequence").get<uint64_t>()>after)feedback.push_back(item);
            bool gap=!feedback.empty() && feedback.front().at("sequence").get<uint64_t>()>after+1;
            return {{"feedback",feedback},{"gap",gap},{"sequence",record.at("feedback_sequence")}};
        }
        throw RosError("UNKNOWN_OPERATION",operation);
    }
    int receive_timeout() {
        if(!waiting_)return 100;
        std::lock_guard<std::mutex> lock(mutex_);int timeout=100;
        const auto now=std::chrono::steady_clock::now();
        for(const auto& waiter:waiters_)timeout=std::min(timeout,std::max(1,int(std::chrono::duration_cast<std::chrono::milliseconds>(waiter.deadline-now).count()+1)));
        return timeout;
    }
    void flush_waiters() noexcept {
        if(!waiting_)return;
        try {
            std::vector<std::pair<Waiter,Json>> replies;
            {std::lock_guard<std::mutex> lock(mutex_);const auto now=std::chrono::steady_clock::now();
             for(auto it=waiters_.begin();it!=waiters_.end();) {
                const auto record=records_.find(it->id);
                if(record!=records_.end() && !stopped_ && now<it->deadline && !ros_terminal(record->at("state"))) {++it;continue;}
                Json response={{"protocol","r2r.ros.v1"},{"ok",record!=records_.end()}};
                if(record!=records_.end())response["data"]=public_record(*record);
                else {response["code"]="UNKNOWN_REQUEST";response["message"]="request retention expired";}
                replies.emplace_back(std::move(*it),std::move(response));it=waiters_.erase(it);
             }
             waiting_=waiters_.size();}
            for(auto& [waiter,response]:replies)context_.ros_rpc("reply",{{"key",waiter.key},{"id",waiter.query_id},{"encoding",waiter.encoding}},response);
        } catch(...) {stopped_=true;changed_.notify_all();}
    }
    void receive(const std::string& key) {
        while(!stopped_) {
            try {flush_waiters();auto input=context_.ros_rpc("receive",{{"key",key},{"timeout_ms",receive_timeout()}});if(input.is_null())continue;Json response={{"protocol","r2r.ros.v1"}};
                try {if(input.at("request").value("protocol",std::string())!="r2r.ros.v1")throw RosError("PROTOCOL_MISMATCH","expected r2r.ros.v1");
                     if(key==key_ && input.at("request").at("operation")!="describe")throw RosError("ENDPOINT_BINDING_REQUIRED","bind an instance before sending requests");
                     response["data"]=dispatch(input.at("request"));response["ok"]=true;
                     const auto& request=input.at("request");
                     if(request.at("operation")=="wait" || request.at("operation")=="submit") {
                         const bool submit=request.at("operation")=="submit";
                         const auto timeout=request.value(submit?"result_wait_ms":"timeout_ms",Json(0));
                         if(!timeout.is_number_integer() || timeout.is_boolean() || timeout<0 || timeout>(submit?10:1000))
                             throw RosError("INVALID_REQUEST","invalid result wait timeout");
                         if(timeout>0) {
                             const std::string id=request.at("request_id");std::lock_guard<std::mutex> lock(mutex_);
                             if(!stopped_ && !ros_terminal(records_.at(id).at("state")) && waiters_.size()<limit_) {
                                 waiters_.push_back({key,id,input.value("encoding",std::string("json")),input.at("id").get<uint64_t>(),
                                     std::chrono::steady_clock::now()+std::chrono::milliseconds(timeout.get<int>())});
                                 waiting_=waiters_.size();continue;
                             }
                             response["data"]=public_record(records_.at(id));
                         }
                     }
                     }
                catch(const RosError& error) {response["ok"]=false;response["code"]=error.code;response["message"]=error.what();}
                catch(const std::exception& error) {response["ok"]=false;response["code"]="INVALID_REQUEST";response["message"]=error.what();}
                context_.ros_rpc("reply",{{"key",key},{"id",input.at("id")},{"encoding",input.value("encoding",std::string("json"))}},response);
            } catch(...) {stopped_=true;changed_.notify_all();}
        }
    }
};
}
