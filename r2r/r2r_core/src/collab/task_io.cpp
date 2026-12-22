#include <r2r/collab/task_scheduler.hpp>
#include <r2r/collab/task_data.hpp>
#include <r2r/transport/transport_manager.hpp>
#include <r2r/core/msg_types.hpp>
#include <r2r/core/native_message_codec.hpp>
#include <r2r/transport/stream_sha256.hpp>
#include <regex>

namespace r2r::collab {
using Json=nlohmann::json;
namespace {
constexpr size_t sample_limit=1048576,buffer_limit=4194304;
int64_t frame_stamp(std::string_view raw) {
    if(raw.size()<42 || raw.substr(0,4)!="R2RM" || !(uint8_t(raw[6])&1))return 0;
    size_t offset=(42+size_t(uint8_t(raw[40]))+(size_t(uint8_t(raw[41]))<<8)+7)&~size_t(7);
    if(offset+16>raw.size())return 0;
    uint64_t stamp=0;for(size_t i=0;i<8;++i)stamp|=uint64_t(uint8_t(raw[offset+8+i]))<<(8*i);
    return int64_t(stamp)/1000000;
}
int64_t io_now(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();}
struct IOSample {uint64_t sequence;int64_t timestamp;std::string raw;Json data;size_t size;};
}
struct TaskIOState {
    std::mutex mutex;
    Json ports;
    Json archive;
    bool closed=false;
    size_t bytes=0;
    std::map<std::string,std::deque<IOSample>> samples;
    std::map<std::string,uint64_t> sequences,discarded;
    std::map<std::string,std::string> admitted;
    std::vector<std::shared_ptr<void>> taps;
    void append(const std::string& port,std::string raw,Json data,int64_t stamp,size_t capacity,bool latest=false) {
        const size_t size=raw.empty()?data.dump().size():raw.size();
        std::lock_guard<std::mutex> lock(mutex);if(closed)return;
        auto sequence=++sequences[port];auto& queue=samples[port];
        if(latest && !queue.empty() && queue.back().timestamp>stamp){discarded[port]=sequence;return;}
        while(!queue.empty() && (queue.size()>=capacity || bytes+size>buffer_limit)){bytes-=queue.front().size;discarded[port]=queue.front().sequence;queue.pop_front();}
        if(size>sample_limit || bytes+size>buffer_limit){discarded[port]=sequence;return;}
        queue.push_back({sequence,stamp,std::move(raw),std::move(data),size});bytes+=size;
    }
};
void TaskScheduler::prepare_task_io(const std::string& sid,const Json& plan) {
    if(!plan.contains("data_sources"))return;
    auto normalized=normalize_task_data(plan);if(!normalized.contains("__io"))return;
    auto state=std::make_shared<TaskIOState>();state->ports=normalized["__io"];
    for(const auto* direction:{"inputs","outputs"})for(auto& item:state->ports[direction].items()) {
        const auto name=r2r::core::normalize_type_name(item.value().at("type").get<std::string>()).full;
        item.value()["type"]=name;item.value()["type_hash"]=r2r::core::MsgTypeRegistry::global().type_hash(name);
    }
    std::set<std::string> tapped;
    for(const auto* direction:{"inputs","outputs"})for(const auto& item:state->ports[direction].items())if(item.value().value("kind",std::string("event"))=="stream" && tapped.insert(item.key()).second) {
        auto port=item.key();const bool latest=item.value().value("delivery",std::string("event"))=="latest";auto capacity=item.value().value("delivery",std::string("event"))=="latest"?1u:item.value().value("capacity",32u);
        std::weak_ptr<TaskIOState> weak=state;
        state->taps.push_back(transport_->tap_stream(sid+"/"+item.value().value("binding",port),[weak,port,capacity,latest](std::string_view raw) {
            if(auto state=weak.lock()) {
                if(raw.size()>sample_limit){std::lock_guard<std::mutex> lock(state->mutex);state->discarded[port]=++state->sequences[port];return;}
                auto stamp=frame_stamp(raw);
                state->append(port,std::string(raw),Json(),stamp?stamp:io_now(),capacity,latest);
            }
        }));
    }
    std::lock_guard<std::mutex> lock(task_io_mutex_);
    if(task_io_.size()>=128)for(auto it=task_io_.begin();it!=task_io_.end() && task_io_.size()>=128;) {
        bool closed;{std::lock_guard<std::mutex> guard(it->second->mutex);closed=it->second->closed;}
        if(closed)it=task_io_.erase(it);else ++it;
    }
    if(task_io_.size()>=128)throw std::invalid_argument("public task IO capacity reached");
    task_io_[sid]=state;task_io_count_.store(task_io_.size(),std::memory_order_relaxed);
}
Json TaskScheduler::task_io_snapshot(const std::string& sid,const Json& event) {
    Json result=Json::object();
    if(!task_io_count_.load(std::memory_order_relaxed))return result;
    std::shared_ptr<TaskIOState> state;
    {std::lock_guard<std::mutex> lock(task_io_mutex_);auto it=task_io_.find(sid);if(it==task_io_.end())return result;state=it->second;}
    const auto stamp=event.value("timestamp_ms",io_now());
    std::map<std::string,std::pair<Json,IOSample>> selected;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        for(const auto* direction:{"inputs","outputs"})for(const auto& item:state->ports[direction].items()) {
            const auto& def=item.value();const auto delivery=def.value("delivery",std::string("event"));
            if(def.contains("target") || delivery=="event")continue;
            auto found=state->samples.find(item.key());if(found==state->samples.end() || found->second.empty())continue;
            const IOSample* sample=nullptr;int64_t distance=INT64_MAX;
            for(const auto& candidate:found->second) {
                const auto delta=std::abs(candidate.timestamp-stamp);
                if(delivery=="snapshot" ? delta<distance : !sample || candidate.timestamp>sample->timestamp){sample=&candidate;distance=delta;}
            }
            if(!sample || io_now()-sample->timestamp>def.value("max_age_ms",60000) || (delivery=="snapshot" && distance>def.value("max_skew_ms",300)))continue;
            selected.insert_or_assign(item.key(),std::make_pair(def,*sample));
        }
    }
    for(const auto& item:selected)try {
        const auto& def=item.second.first;const auto& sample=item.second.second;
        auto data=sample.raw.empty()?sample.data:r2r::core::decode_native_topic_message(def["type"],std::vector<char>(sample.raw.begin(),sample.raw.end()),[&](const std::string& key,std::string& raw){return transport_->capture_blob(key,100,raw);});
        if(data.dump().size()>sample_limit)continue;
        result[item.first]={{"source",item.first},{"type",def["type"]},{"sequence",sample.sequence},{"timestamp_ms",sample.timestamp},{"data",std::move(data)}};
    }catch(const std::exception&) {}
    return result;
}
void TaskScheduler::record_task_io(const std::string& sid,const std::string& source,const Json& event) {
    if(!task_io_count_.load(std::memory_order_relaxed))return;
    std::shared_ptr<TaskIOState> state;
    {std::lock_guard<std::mutex> lock(task_io_mutex_);auto it=task_io_.find(sid);if(it==task_io_.end())return;state=it->second;}
    if(!state->ports["outputs"].contains(source))return;
    const auto& def=state->ports["outputs"][source];if(def.contains("target") || def.value("kind",std::string("event"))=="stream")return;
    state->append(source,{},event.at("data"),event.value("timestamp_ms",io_now()),def.value("delivery",std::string("event"))=="latest"?1u:def.value("capacity",32u),def.value("delivery",std::string("event"))=="latest");
}
void TaskScheduler::archive_task_io(const std::string& sid) {
    if(!task_io_count_.load(std::memory_order_relaxed))return;
    std::shared_ptr<TaskIOState> state;
    {std::lock_guard<std::mutex> lock(task_io_mutex_);auto it=task_io_.find(sid);if(it==task_io_.end())return;state=it->second;}
    bool projection=false;for(const auto& def:state->ports["outputs"])projection=projection || def.contains("target");
    if(!projection)return;
    try {
        auto page=conversation_query("conversation_events",{{"session_id",sid},{"after",0},{"limit",256}});
        std::lock_guard<std::mutex> lock(state->mutex);state->archive=std::move(page);
    }catch(const std::exception&) {}
}
void TaskScheduler::close_task_io(const std::string& sid) {
    if(!task_io_count_.load(std::memory_order_relaxed))return;
    std::shared_ptr<TaskIOState> state;
    {std::lock_guard<std::mutex> lock(task_io_mutex_);auto it=task_io_.find(sid);if(it==task_io_.end())return;state=it->second;}
    std::vector<std::shared_ptr<void>> taps;
    {std::lock_guard<std::mutex> lock(state->mutex);state->closed=true;taps.swap(state->taps);}
}
Json TaskScheduler::task_io(const Json& params) {
    const auto sid=params.at("session_id").get<std::string>(),action=params.value("action",std::string("describe"));
    std::shared_ptr<TaskIOState> state;
    {std::lock_guard<std::mutex> lock(task_io_mutex_);auto it=task_io_.find(sid);if(it==task_io_.end())throw std::invalid_argument("session has no public data sources");state=it->second;}
    if(action=="describe")return state->ports;
    const auto port=params.at("port").get<std::string>();
    if(action=="write") {
        {std::lock_guard<std::mutex> lock(state->mutex);if(state->closed)return {{"accepted",false},{"reason","closed"}};}
        if(!state->ports["inputs"].contains(port))throw std::invalid_argument("unknown public input data source");
        const auto def=state->ports["inputs"][port];const auto message=params.at("message");
        for(const auto& field:message.items())if(!std::set<std::string>{"message_id","type","data","timestamp_ms","correlation"}.count(field.key()))throw std::invalid_argument("unknown input envelope field");
        const auto id=message.at("message_id").get<std::string>();
        if(!std::regex_match(id,std::regex("[A-Za-z0-9_-]{1,80}")) || message.at("type")!=def["type"])throw std::invalid_argument("invalid public input identity or type");
        if(message.dump().size()>sample_limit)throw std::invalid_argument("public input exceeds 1 MiB");
        auto frame=r2r::core::encode_native_topic_message(def["type"],message.at("data"));
        auto data=r2r::core::decode_native_message(def["type"],std::vector<char>(frame.begin(),frame.end()));
        if(def.contains("schema"))validate_data_value(data,def["schema"]);
        if(message.contains("timestamp_ms") && !message["timestamp_ms"].is_number_integer())throw std::invalid_argument("timestamp_ms must be integer");
        const auto stamp=message.value("timestamp_ms",io_now());
        const auto age=io_now()-stamp;if(age>def.value("max_age_ms",60000) || age< -5000)return {{"accepted",false},{"reason","stale_message"}};
        if(def.value("kind",std::string("event"))!="stream") {
            Json event={{"event_id",id},{"type",def["type"]},{"data",data}};
            if(message.contains("timestamp_ms"))event["timestamp_ms"]=stamp;
            if(message.contains("correlation"))event["correlation"]=message["correlation"];
            return submit_task_event(sid,def.value("source",port),event);
        }
        r2r::transport::StreamSha256 hash;auto text=message.dump();hash.update(text.data(),text.size());auto fingerprint=hash.finalize();
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if(state->closed)return {{"accepted",false},{"reason","closed"}};
            auto previous=state->admitted.find(port+":"+id);
            if(previous!=state->admitted.end())return {{"accepted",previous->second==fingerprint},{"duplicate",previous->second==fingerprint},{"reason",previous->second==fingerprint?"duplicate":"message_identity_conflict"}};
            if(state->admitted.size()>=4096)return {{"accepted",false},{"reason","input_identity_limit"}};
            state->admitted[port+":"+id]=fingerprint;
        }
        const size_t offset=(42+size_t(frame[40])+(size_t(frame[41])<<8)+7)&~size_t(7);
        frame[6]|=1;frame.insert(frame.begin()+offset,16,0);
        const uint64_t stamp_ns=uint64_t(stamp)*1000000;
        for(size_t i=0;i<8;++i)frame[offset+8+i]=uint8_t(stamp_ns>>(8*i));
        transport_->publish_stream(sid+"/"+def.value("binding",port),frame);
        return {{"accepted",true},{"duplicate",false},{"delivery","published"}};
    }
    if(action=="read") {
        if(!state->ports["outputs"].contains(port))throw std::invalid_argument("unknown public output data source");
        const auto after=params.value("after",int64_t(0)),limit=params.value("limit",int64_t(32));
        if(after<0 || limit<1 || limit>64)throw std::invalid_argument("invalid public output cursor or limit");
        const auto def=state->ports["outputs"][port];
        if(def.contains("target")) {
            bool closed;Json page;
            {std::lock_guard<std::mutex> lock(state->mutex);closed=state->closed;page=state->archive;}
            if(page.is_null()) {
                try {page=conversation_query("conversation_events",{{"session_id",sid},{"after",after},{"limit",limit}});}
                catch(const std::exception&) {
                    std::lock_guard<std::mutex> lock(state->mutex);page=state->archive;
                    if(page.is_null())throw;
                }
            }
            Json filtered=Json::array();uint64_t next=after;
            for(const auto& event:page["events"])if(event["cursor"].get<uint64_t>()>uint64_t(after) && filtered.size()<size_t(limit)){filtered.push_back(event);next=event["cursor"].get<uint64_t>();}
            page["events"]=std::move(filtered);page["next_cursor"]=next;
            page["truncated"]=uint64_t(after)+1<page.value("first_cursor",uint64_t(1));
            Json values=Json::array();
            for(const auto& event:page["events"]) {
                auto kind=event.value("kind",std::string());if(kind!="text.delta" && kind!="text.commit" && kind!="text.revoke" && kind!="output" && kind!="output_receipt")continue;
                Json data=event;
                if(kind=="output") {data["output"]=Json::object();for(const auto* key:{"output_id","decision_id","text","kind","status","slot_targets"})if(event["output"].contains(key))data["output"][key]=event["output"][key];}
                values.push_back({{"sequence",event["cursor"]},{"timestamp_ms",event["timestamp_ms"]},{"type",def["type"]},{"data",{{"json",data.dump()}}}});
            }
            return {{"messages",values},{"next_cursor",page["next_cursor"]},{"truncated",page.value("truncated",false)},{"closed",closed}};
        }
        std::vector<IOSample> samples;uint64_t cursor=after;bool truncated,closed;
        {
            std::lock_guard<std::mutex> lock(state->mutex);const auto& queue=state->samples[port];truncated=uint64_t(after)<state->discarded[port];closed=state->closed;
            size_t bytes=0;for(const auto& sample:queue)if(sample.sequence>uint64_t(after)) {
                if(samples.size()>=size_t(limit) || (!samples.empty() && bytes+sample.size>sample_limit))break;
                samples.push_back(sample);cursor=sample.sequence;bytes+=sample.size;
            }
            if(samples.empty())cursor=std::max(cursor,state->sequences[port]);
        }
        Json values=Json::array();
        for(const auto& sample:samples) {
            Json value={{"sequence",sample.sequence},{"timestamp_ms",sample.timestamp},{"type",def["type"]}};
            try {
                auto data=sample.raw.empty()?sample.data:r2r::core::decode_native_topic_message(def["type"],std::vector<char>(sample.raw.begin(),sample.raw.end()),[&](const std::string& key,std::string& raw){return transport_->capture_blob(key,100,raw);});
                if(data.dump().size()>sample_limit)throw std::invalid_argument("decoded public output exceeds 1 MiB");
                value["data"]=std::move(data);
            }catch(const std::exception& e){value["error"]={{"code","INVALID_OUTPUT_MESSAGE"},{"detail",e.what()}};}
            values.push_back(std::move(value));
        }
        return {{"messages",values},{"next_cursor",cursor},{"truncated",truncated},{"closed",closed}};
    }
    throw std::invalid_argument("unknown public IO action");
}
}
