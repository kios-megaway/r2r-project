#include <r2r/primitive.hpp>
#include <sched.h>
#include <unistd.h>
#include <chrono>
#include <fstream>
#include <thread>
#include <atomic>

#ifndef FIXTURE_REVISION
#define FIXTURE_REVISION 1
#endif
r2r::Json mask() {
    cpu_set_t cpus; CPU_ZERO(&cpus); sched_getaffinity(0,sizeof(cpus),&cpus);
    auto out=r2r::Json::array();for(int i=0;i<CPU_SETSIZE;++i)if(CPU_ISSET(i,&cpus))out.push_back(i);return out;
}
class Fixture final : public r2r::Primitive {
public:
    void init(const r2r::Json& config) override {
        weights=config.value("weights","default"); init_mask=mask();
        if(config.value("fail",false))throw std::runtime_error("fixture init failure");
        stop=false;
        background=std::thread([this]{while(!stop)std::this_thread::sleep_for(std::chrono::milliseconds(2));});
    }
    r2r::Json execute(r2r::Context& ctx) override {
        ++count;
        auto mode=ctx.param<std::string>("mode","echo");
        if(mode=="crash")::_exit(17);
        if(mode=="throw")throw std::runtime_error("fixture execute failure");
        auto marker=ctx.param<std::string>("marker","");
        if(!marker.empty() && mode!="topic_block") {std::ofstream out(marker);out<<getpid();}
        if(mode=="block") while(!ctx.cancelled())std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if(mode=="topic_block") {
            ctx.subscribe("native/test/block", "std_msgs/msg/String");
            if(!marker.empty()) {std::ofstream out(marker);out<<getpid();}
            if(ctx.receive("native/test/block", -1))throw std::runtime_error("unexpected topic frame");
            if(!ctx.cancelled())throw std::runtime_error("topic wait stopped without cancellation");
        }
        if(mode=="stuck") while(true)std::this_thread::sleep_for(std::chrono::milliseconds(5));
        r2r::Json message={{"data","native-message"}};
        if(mode=="produce") {
            for(int i=0;i<30 && !ctx.cancelled();++i) {
                ctx.write("data",message);std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        }
        if(mode=="consume") {
            auto data=ctx.read("data",3000);if(!data)throw std::runtime_error("no stream data");message=*data;
        }
        if(mode=="signal") {
            ctx.emit("ready",{{"value",42}});
            auto data=ctx.wait_signal("ready",1000);
            if(!data || data->at("value")!=42)throw std::runtime_error("native signal not delivered");
        }
        if(mode=="topic_clean") {
            if(!ctx.topic_stats().empty())throw std::runtime_error("topic subscriptions leaked between steps");
            bool rejected=false;
            try {ctx.receive("native/test/topic",0);}catch(const std::exception&){rejected=true;}
            if(!rejected)throw std::runtime_error("receive accepted an undeclared topic");
        }
        if(mode=="topic" || mode=="topic_large" || mode=="topic_json") {
            if(mode=="topic_large")message={{"data",std::string(1024*1024,'x')}};
            const std::string type=mode=="topic_json"?"":"std_msgs/msg/String";
            const auto topic="native/test/topic";
            ctx.advertise(topic,"block");
            r2r::TopicOptions options; options.queue_max_messages=2; options.overflow_policy="latest";
            ctx.subscribe(topic,type,options);
            auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
            std::optional<r2r::Json> received;
            do {ctx.publish(topic,message,type);received=ctx.receive(topic,20);}
            while(!received && std::chrono::steady_clock::now()<end);
            if(!received || *received!=message)throw std::runtime_error("native topic CDR roundtrip failed");
            ctx.publish_raw(topic,r2r::Bytes{'r','a','w'});
            auto raw=ctx.receive_raw(topic,1000);
            if(!raw || *raw!=r2r::Bytes{'r','a','w'})throw std::runtime_error("native raw topic roundtrip failed");
            if(!ctx.topic_stats().contains(topic))throw std::runtime_error("missing native topic stats");
            ctx.unsubscribe(topic);
        }
        if(mode=="blob") {auto bytes=ctx.input_blob(0);ctx.output_blob("data",bytes);}
        r2r::Json report={{"pid",getpid()},{"count",count},{"weights",weights},{"init_mask",init_mask},
            {"mask",mask()},{"revision",FIXTURE_REVISION},{"message",message},{"cancelled",ctx.cancelled()}};
        cpu_set_t cpu;CPU_ZERO(&cpu);pthread_getaffinity_np(background.native_handle(),sizeof(cpu),&cpu);
        report["background"]=r2r::Json::array();for(int i=0;i<CPU_SETSIZE;++i)if(CPU_ISSET(i,&cpu))report["background"].push_back(i);
        return report;
    }
    void cleanup() override {stop=true;if(background.joinable())background.join();}
    ~Fixture() override {cleanup();}
private:
    int count=0;std::string weights;r2r::Json init_mask;std::atomic<bool> stop{true};std::thread background;
};
R2R_EXPORT_PRIMITIVE(Fixture)
