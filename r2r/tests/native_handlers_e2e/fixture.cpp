#include <r2r/primitive.hpp>
#include <fstream>
#include <chrono>
#include <thread>
#include <unistd.h>

class Handler final : public r2r::Primitive {
public:
    void configure(const r2r::Json& value) override { scale_=value.at("scale"); }
    void setup() override { ++setups_;if(!config.value("device",std::string()).empty())acquire_exclusive_device(config.at("device")); }
    void teardown() override { ++teardowns_;if(scale_==-1)throw std::runtime_error("mock cleanup failed"); }
    r2r::Result serve(const r2r::Json& request,r2r::InvocationContext& context) override {
        ++calls_;
        const auto mode=request.value("mode",std::string("echo"));
        if(mode=="block")while(!context.cancelled())std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if(mode=="signal") {
            context.emit("ready",{{"value",42}});
            auto message=context.wait_signal("trigger",1000);
            if(!message || message->at("value")!=42)throw std::runtime_error("mapped signal not delivered");
        }
        if(mode=="topic_callback") {
            std::atomic<bool> received{false};
            auto sub=context.subscribe("native/handler/callback",[&](const r2r::Json& value) { received=value.at("data")=="hello"; });
            const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
            while(!received && std::chrono::steady_clock::now()<end) {
                context.publish("native/handler/callback",{{"data","hello"}},"std_msgs/msg/String");
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            sub->rethrow_if_failed();context.unsubscribe("native/handler/callback");
            if(!received)throw std::runtime_error("callback subscription did not decode typed frame");
        }
        if(mode=="throw")throw std::runtime_error("native handler failure");
        if(mode=="bad_result")return {{"typo",true}};
        if(mode=="health")context.report_status(false,{{"device","absent"}});
        r2r::Json data={{"value",request.value("value",1)*scale_},{"pid",getpid()},{"calls",calls_},
            {"setups",setups_},{"teardowns",teardowns_},{"invocation_id",context.invocation_id},
            {"parent_id",context.parent_id},{"batch_id",context.batch_id},{"request_id",context.request_id},
            {"activation",context.activation},{"cancelled",context.cancelled()}};
        if(mode=="memory") {
            auto memory=context.memory("default","dialogue");
            auto before=memory.snapshot();
            memory.append(r2r::Json::array({{{"role","user"},{"content","native turn"}},{{"role","assistant"},{"content","native reply"}}}),
                          before,context.request_id);
            bool conflict=false;
            try {memory.clear(before,context.request_id+"-stale");}
            catch(const r2r::MemoryError& error){conflict=error.code=="MEMORY_CONFLICT";}
            if(!conflict)throw std::runtime_error("native memory must preserve structured conflict codes");
            data["value"]=memory.snapshot().at("turns").size();
        }
        if(context.cancelled())data.update(context.stopped({{"controller","mock-confirmed"}}));
        return context.result(data,mode!="fail",mode=="fail"?"business rejected":"OK",{{"progress",calls_}});
    }
    r2r::Json arbitrate(const r2r::Json& event,const r2r::Json& state,
                        r2r::InvocationContext& context) override {
        auto history=context.memory("default","arbiter");
        auto before=history.snapshot();
        if(before.at("turns").empty())
            history.append(r2r::Json::array({{{"role","assistant"},{"content","arbiter initialized"}}}),before,context.request_id);
        return arbitrate(event,state);
    }
    r2r::Json arbitrate(const r2r::Json& event,const r2r::Json& context) override {
        if(context.value("schema_version",std::string())=="r2r.arbitration.context.v2") {
            if(event.value("source",std::string())=="__lifecycle")return r2r::arbitration::wait();
            auto slots=event.value("data",r2r::Json::object()).value("slots",r2r::Json::object());
            if(!slots.contains("beverage"))return r2r::arbitration::clarify("answer",r2r::Json::object(),"water or coffee?",{"beverage"},{event["event_id"]});
            return r2r::arbitration::intent("answer",slots);
        }
        if(event.value("throw",false))throw std::runtime_error("model failed");
        const auto& body=event.contains("data")?event.at("data"):event;
        return {{"kind","intent"},{"intent",body.value("intent",std::string("answer"))},{"slots",body.value("slots",r2r::Json::object())}};
    }
private:
    int scale_=1,calls_=0,setups_=0,teardowns_=0;
};
R2R_EXPORT_PRIMITIVE(Handler)
