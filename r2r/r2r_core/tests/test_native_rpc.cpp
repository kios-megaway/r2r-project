#include <catch.hpp>
#include "test_temp_directory.hpp"
#include <r2r/core/native_rpc.hpp>
#include <r2r/ros.hpp>
#include <cstdlib>
#include <future>
#include <thread>
#include <unistd.h>

using Json=r2r::Json;
TEST_CASE("RPC frames negotiate binary while retaining JSON and strict framing", "[rpc][codec]") {
    const Json value={{"text",std::string(1048576,'x')+"中文😀"},{"data",Json::array({true,nullptr,-8,uint64_t(-1),1.25})}};
    for(const auto& encoding:{"json","msgpack"}) {
        auto wire=r2r::core::encode_native_rpc(value,encoding);
        CHECK(r2r::core::decode_native_rpc(wire)==value);
        CHECK(r2r::core::native_rpc_packed(wire)==(std::string(encoding)=="msgpack"));
    }
    CHECK_THROWS(r2r::core::encode_native_rpc(value,"unknown"));
    CHECK_THROWS(r2r::core::decode_native_rpc("R2RP"));
    CHECK_THROWS(r2r::core::decode_native_rpc(std::string("R2RP\2\x80",6)));
    CHECK_THROWS(r2r::core::decode_native_rpc(std::string("R2RP\1\x80\0",7)));
    CHECK_THROWS(r2r::core::decode_native_rpc(std::string(4*1024*1024+1,'x')));
    CHECK_THROWS(r2r::core::decode_native_rpc(std::string("R2RP\1\xa1\xff",7)));
}
TEST_CASE("Ledger sizing preserves JSON escaped byte counts without serializing payloads", "[rpc][ledger]") {
    std::string controls;
    for(int c=0;c<128;++c)controls+=char(c);
    for(const auto& value:std::vector<Json>{nullptr,true,false,0,-1,INT64_MIN,UINT64_MAX,1.25,
            "中文😀",controls,Json{{"k",controls},{"data",std::string(1048576,'x')}},Json::array({1,"x",nullptr})})
        CHECK(r2r::detail::json_serialized_size(value)==value.dump().size());
    for(int n=0;n<33;++n) {
        auto text=std::string(n,'x')+'"'+std::string(n,'x')+'\\'+char(1);
        CHECK(r2r::detail::json_serialized_size(Json(text))==Json(text).dump().size());
    }
    CHECK_FALSE(r2r::detail::same_json_identity(Json(1),Json(1.0)));
    CHECK(r2r::detail::same_json_identity(Json(1),Json(uint64_t(1))));
    CHECK_FALSE(r2r::detail::same_json_identity(Json(-1),Json(UINT64_MAX)));
    CHECK_FALSE(r2r::detail::same_json_identity(Json(UINT64_MAX),Json(-1)));
    CHECK_FALSE(r2r::detail::same_json_identity(Json(INT64_MIN),Json(uint64_t(INT64_MAX)+1)));
    CHECK(r2r::detail::same_json_identity(Json(INT64_MAX),Json(uint64_t(INT64_MAX))));
    CHECK_FALSE(r2r::detail::same_json_identity(Json{{"x",1}},Json{{"x",1.0}}));
    CHECK_THROWS(r2r::detail::json_serialized_size(Json(std::string(1,char(0xff)))));
}
namespace {
struct TestRpcHost {
    struct Pending {std::string key,encoding;Json body,response;bool done=false;};
    std::mutex mutex;std::condition_variable changed;
    std::map<uint64_t,std::shared_ptr<Pending>> pending;
    std::deque<uint64_t> ready;
    uint64_t next=0;
    r2r_host_v1 api{1,sizeof(r2r_host_v1),this,call,release,
        R2R_HOST_CAP_RPC_VALUE|R2R_HOST_CAP_VALUE_ARGS,value_call};
    static void release(r2r_buffer_v1 value){std::free(const_cast<uint8_t*>(value.data));}
    static void text(const std::string& value,r2r_buffer_v1* out){
        auto* p=static_cast<uint8_t*>(std::malloc(value.size()));
        std::memcpy(p,value.data(),value.size());*out={p,value.size()};
    }
    static int call(void* self,const char* op,const char* args,const uint8_t* data,size_t size,r2r_buffer_v1* out) noexcept {
        try {
            if(std::string(op)=="ros_interface_hash"){text("test_hash",out);return 1;}
            if(std::string(op)=="cancelled"){text("0",out);return 1;}
            auto value=static_cast<TestRpcHost*>(self)->dispatch(op,Json::parse(args),size?Json::parse(data,data+size):Json());
            if(!value)return 0;text(value->dump(),out);return 1;
        }catch(const std::exception& e){text(e.what(),out);return -1;}
    }
    static int value_call(void* self,const char* op,const char* args,const r2r_value_v1* input,
                          r2r_value_receiver_v1 receive,void* context,r2r_buffer_v1* out) noexcept {
        try {
            auto call=r2r::detail::decode_value_call(args,input);
            auto value=static_cast<TestRpcHost*>(self)->dispatch(op,call.args,call.payload?r2r::detail::decode_topic_value(call.payload):Json());
            if(!value)return 0;
            r2r::detail::TopicValueView view(*value);return receive?receive(context,view.get()):1;
        }catch(const std::exception& e){text(e.what(),out);return -1;}
    }
    std::optional<Json> dispatch(const std::string& op,const Json& args,const Json& body) {
        const std::string key=args.at("key");
        std::unique_lock<std::mutex> lock(mutex);
        if(op=="ros_rpc_declare" || op=="ros_rpc_undeclare")return Json::object();
        if(op=="ros_rpc_query") {
            auto p=std::make_shared<Pending>();p->key=key;p->encoding=args.value("encoding",std::string("json"));
            p->body=r2r::core::decode_native_rpc(r2r::core::encode_native_rpc(body,p->encoding));
            const auto id=++next;pending.emplace(id,p);ready.push_back(id);changed.notify_all();
            if(!changed.wait_for(lock,std::chrono::seconds(3),[&]{return p->done;}))throw std::runtime_error("test query timed out");
            return std::move(p->response);
        }
        if(op=="ros_rpc_receive") {
            auto find=[&]{return std::find_if(ready.begin(),ready.end(),[&](auto id){return pending.at(id)->key==key;});};
            changed.wait_for(lock,std::chrono::milliseconds(args.at("timeout_ms").get<int>()),[&]{return find()!=ready.end();});
            auto it=find();if(it==ready.end())return std::nullopt;
            const auto id=*it;ready.erase(it);const auto& p=*pending.at(id);
            return Json{{"id",id},{"request",p.body},{"encoding",p.encoding}};
        }
        if(op=="ros_rpc_reply") {
            auto p=pending.at(args.at("id").get<uint64_t>());
            p->response=r2r::core::decode_native_rpc(r2r::core::encode_native_rpc(body,args.value("encoding",std::string("json"))));
            p->done=true;pending.erase(args.at("id").get<uint64_t>());changed.notify_all();return Json::object();
        }
        throw std::runtime_error("unknown test RPC");
    }
};
}
TEST_CASE("Provider keeps replay, exact conflict and restart semantics with packed RPC", "[rpc][provider]") {
    TestRpcHost host;
    r2r::Context context(&host.api,{{"session_id","test"},{"step_id","service"}});
    TestTempDirectory temporary;
    const auto ledger=(temporary.path / "provider.json").string();
    std::filesystem::remove(ledger);
    std::atomic<int> executions{0};
    const std::string id(32,'a');
    for(int round=0;round<2;++round) {
        r2r::RosProvider provider(context,"test", "",ledger);
        provider.service("echo","test/srv/Echo",[&](const Json& value,r2r::RosInvocation& ctx){++executions;return ctx.result(value);});
        provider.start();
        std::atomic<bool> stop{false};
        std::thread worker([&]{while(!stop)provider.process_one(10);});
        // Join even if a failed assertion or an exception unwinds this scope.
        struct Join {std::atomic<bool>& stop;std::thread& worker;~Join(){stop=true;worker.join();}} join{stop,worker};
        r2r::RosBridgeClient client(context,"test");
        CHECK(client.describe().at("rpc_encodings").at(0)=="msgpack");
        const Json request={{"data","中文"},{"number",1}};
        auto completed=client.call_service("echo",request,"",id);
        CHECK(completed.result()==request);
        CHECK(completed.wait().at("target")=="echo");
        CHECK(completed.wait().at("kind")=="service");
        CHECK(completed.wait().at("feedback")==Json::array());
        CHECK(completed.wait().at("cancel_accepted")==false);
        CHECK(completed.wait().at("created_at").is_number_integer());
        CHECK(completed.wait().at("updated_at").is_number_integer());
        CHECK(client.call_service("echo",request,"",id).result()==request);
        CHECK(executions==1);
        CHECK_FALSE(client.request(id).status().contains("fingerprint"));
        CHECK_THROWS_AS(client.call_service("echo",{{"data","中文"},{"number",1.0}},"",id),r2r::RosError);
    }
    Json stored;std::ifstream(ledger)>>stored;
    CHECK(stored.at(id).at("fingerprint").is_string());
    CHECK(stored.at(id).at("state")=="SUCCEEDED");
    std::filesystem::remove(ledger);std::filesystem::remove(ledger+".lock");
}

TEST_CASE("RPC bulk codec interoperates with MessagePack and rejects malformed input", "[rpc][codec]") {
    std::vector<Json> values={INT64_MIN,INT64_MAX,UINT64_MAX,-33,-32,-1,0,127,128,255,256,65535,65536,
        uint64_t(UINT32_MAX),uint64_t(UINT32_MAX)+1,1.25,-0.0,std::string("a\0b",3)};
    for(size_t size:{0,15,16,31,32,255,256,65535,65536}) {
        values.emplace_back(std::string(size,'x'));
        Json array=Json::array(),object=Json::object();
        for(size_t n=0;n<std::min(size,size_t(300));++n){array.push_back(n);object[std::to_string(n)]=int64_t(n)-20;}
        values.push_back(std::move(array));values.push_back(std::move(object));
    }
    for(const auto& value:values) {
        const auto bytes=Json::to_msgpack(value);
        std::string reference("R2RP\1",5);reference.append(reinterpret_cast<const char*>(bytes.data()),bytes.size());
        CHECK(r2r::core::decode_native_rpc(reference)==value);
        const auto wire=r2r::core::encode_native_rpc(value,"msgpack");
        CHECK(Json::from_msgpack(wire.begin()+5,wire.end())==value);
        for(size_t cut=0;cut<std::min(wire.size(),size_t(16));++cut)
            CHECK_THROWS(r2r::core::decode_native_rpc(std::string_view(wire.data(),cut)));
    }
    CHECK_THROWS(r2r::core::decode_native_rpc(std::string("R2RP\1\x82\xa1x\0\xa1x\0",12)));
    CHECK_THROWS(r2r::core::decode_native_rpc(std::string("R2RP\1\xdd\xff\xff\xff\xff",10)));
    Json deep=nullptr;
    for(int i=0;i<66;++i)deep=Json::array({deep});
    CHECK_THROWS(r2r::core::encode_native_rpc(deep,"msgpack"));
    auto packed=Json::to_msgpack(deep);std::string wire("R2RP\1",5);wire.append(reinterpret_cast<const char*>(packed.data()),packed.size());
    CHECK_THROWS(r2r::core::decode_native_rpc(wire));
}

TEST_CASE("Deferred result waits leave status and cancellation responsive", "[rpc][provider]") {
    TestRpcHost host;r2r::Context context(&host.api,{{"session_id","test"},{"step_id","service"}});
    r2r::RosProvider provider(context,"wait_test");
    std::atomic<bool> stop{false};std::promise<void> started;
    provider.action("long","test/action/Run",[&](const Json&,r2r::RosInvocation& ctx)->r2r::RosOutcome {
        started.set_value();while(!stop && !ctx.cancelled())std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return ctx.canceled({{"finished",true}});
    });
    provider.start();std::thread worker([&]{while(!stop)provider.process_one(10);});
    struct Join {std::atomic<bool>& stop;std::thread& worker;~Join(){stop=true;worker.join();}} join{stop,worker};
    r2r::RosBridgeClient client(context,"wait_test");
    auto goal=client.send_goal("long",Json::object());
    REQUIRE(started.get_future().wait_for(std::chrono::seconds(1))==std::future_status::ready);
    auto completion=std::async(std::launch::async,[&]{return goal.wait(2);});
    {std::unique_lock<std::mutex> lock(host.mutex);
     REQUIRE(host.changed.wait_for(lock,std::chrono::seconds(1),[&]{for(const auto& [id,p]:host.pending)if(p->body.value("operation",std::string())=="wait")return true;return false;}));}
    CHECK(goal.status().at("state")=="EXECUTING");
    CHECK(goal.cancel().at("accepted")==true);
    REQUIRE(completion.wait_for(std::chrono::seconds(1))==std::future_status::ready);
    CHECK(completion.get().at("state")=="CANCELED");
}

TEST_CASE("Borrowed RPC codec preserves values without an intermediate owning tree", "[rpc][codec][value]") {
    std::vector<Json> values={nullptr,true,false,INT64_MIN,INT64_MAX,UINT64_MAX,-33,-32,-1,0,127,128,255,256,65536,
        1.25,-0.0,std::string("x\0中文😀",12),Json::object(),Json::array()};
#if NLOHMANN_JSON_VERSION_MAJOR > 3 || (NLOHMANN_JSON_VERSION_MAJOR == 3 && NLOHMANN_JSON_VERSION_MINOR >= 8)
    values.push_back(Json::binary({1,2,255}));
#endif
    for(size_t size:{16,32,256,65536,1048576}) {
        values.emplace_back(Json{{"data",std::string(size,'x')},{"nested",Json::array({nullptr,true,-42,"中文"})}});
        Json array=Json::array();for(size_t n=0;n<std::min(size,size_t(128));++n)array.push_back(Json{{"n",n}});
        values.push_back(std::move(array));
    }
    for(const auto& original:values) {
        r2r::detail::TopicValueView input(original);
        const auto normalized=Json::parse(original.dump());
        const auto wire=r2r::core::encode_native_rpc(input.get(),"msgpack");
        CHECK(r2r::core::decode_native_rpc(wire)==normalized);
        r2r::core::native_rpc_detail::ValueReader output(wire);
        CHECK(r2r::detail::decode_topic_value(output.get())==normalized);
        CHECK(Json::from_msgpack(wire.begin()+5,wire.end())==normalized);
        CHECK(r2r::core::decode_native_rpc(r2r::core::encode_native_rpc(input.get(),"json"))==normalized);
    }
    for(const auto& wire:std::vector<std::string>{"R2RP",std::string("R2RP\2\x80",6),
            std::string("R2RP\1\xa1\xff",7),std::string("R2RP\1\x82\xa1x\0\xa1x\0",12),
            std::string("R2RP\1\xdd\xff\xff\xff\xff",10),std::string("R2RP\1\x80\0",7)})
        CHECK_THROWS(r2r::core::native_rpc_detail::ValueReader(wire));
    r2r_value_v1 invalid{};invalid.kind=R2R_VALUE_BOOL;invalid.scalar=2;
    CHECK_THROWS(r2r::core::encode_native_rpc(&invalid,"msgpack"));
    invalid.kind=R2R_VALUE_STRING;invalid.data=nullptr;invalid.size=1;
    CHECK_THROWS(r2r::core::encode_native_rpc(&invalid,"msgpack"));
    r2r_value_v1 members[2]{};for(auto& member:members){member.kind=R2R_VALUE_NULL;member.name="x";member.name_size=1;}
    invalid.kind=R2R_VALUE_OBJECT;invalid.data=members;invalid.size=2;
    CHECK_THROWS(r2r::core::encode_native_rpc(&invalid,"msgpack"));
    members[0].name="z";
    CHECK(r2r::core::decode_native_rpc(r2r::core::encode_native_rpc(&invalid,"msgpack"))==Json{{"x",nullptr},{"z",nullptr}});
    invalid.data=&invalid;invalid.size=1;
    CHECK_THROWS(r2r::core::encode_native_rpc(&invalid,"msgpack"));
}

TEST_CASE("Request identities retain random 128-bit lowercase hexadecimal form", "[rpc][identity]") {
    std::set<std::string> ids;
    for(int n=0;n<1024;++n) {
        const auto id=r2r::ros_request_id();
        REQUIRE(id.size()==32);
        CHECK(id.find_first_not_of("0123456789abcdef")==std::string::npos);
        CHECK(ids.insert(id).second);
    }
}
