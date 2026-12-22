#include <catch.hpp>
#include "test_temp_directory.hpp"
#include <r2r/core/worker_zenoh_bridge.hpp>
#include <future>
#include <thread>
#include <fstream>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>
using namespace r2r::core;
using Json=nlohmann::json;
namespace {
struct Answer {bool success=false,sent=false;std::string payload,error;};
Answer exchange(LocalRpcClient& client,const nlohmann::json& address,const std::string& body,int timeout=1000) {
    Answer result;result.success=client.exchange(address,std::string(32,'a'),body,timeout,result.payload,result.sent,result.error);return result;
}
struct Bridge {
    WorkerZenohBridge transport;
    Bridge(){std::string error;REQUIRE(transport.open(R"({"mode":"peer","scouting":{"multicast":{"enabled":false},"gossip":{"enabled":false},"delay":0}})",&error));}
};
}
TEST_CASE("Local RPC reuses connections and bounds fragmented large frames", "[rpc][local]") {
    LocalRpcServer server;REQUIRE(server.available());LocalRpcClient client;
    for(size_t size:{size_t(1),size_t(256),size_t(1048576)}) {
        const auto payload=std::string(size,'x')+std::string("\0中文",7);
        auto call=std::async(std::launch::async,[&]{return exchange(client,server.address(),payload);});
        LocalRpcMessage message;REQUIRE(server.receive(1000,message));
        CHECK(message.payload==payload);CHECK(message.nonce==std::string(32,'a'));CHECK(message.connection->reply(message.payload));
        const auto result=call.get();CHECK(result.success);CHECK(result.sent);CHECK(result.payload==payload);
    }
    auto wrong=server.address();wrong["boot_id"]="different boot";CHECK_FALSE(exchange(client,wrong,"x").sent);
    wrong=server.address();wrong["pid"]=0;LocalRpcClient unbound;CHECK_FALSE(exchange(unbound,wrong,"x").sent);
}
TEST_CASE("Local RPC never retries a request after send with an uncertain outcome", "[rpc][local]") {
    LocalRpcServer server;LocalRpcClient client;
    auto call=std::async(std::launch::async,[&]{return exchange(client,server.address(),"once",60);});
    LocalRpcMessage request;REQUIRE(server.receive(1000,request));CHECK(request.payload=="once");
    const auto result=call.get();CHECK_FALSE(result.success);CHECK(result.sent);CHECK_FALSE(result.error.empty());
    LocalRpcMessage extra;CHECK_FALSE(server.receive(10,extra));
}
TEST_CASE("Local RPC bounded concurrent connections preserve all request contents", "[rpc][local]") {
    LocalRpcServer server;LocalRpcClient client;std::vector<std::future<Answer>> queries;
    for(int n=0;n<4;++n)queries.push_back(std::async(std::launch::async,[&,n]{return exchange(client,server.address(),std::to_string(n)+std::string(65536,'x'));}));
    for(int n=0;n<4;++n){LocalRpcMessage request;REQUIRE(server.receive(1000,request));REQUIRE(request.connection->reply(request.payload));}
    for(int n=0;n<4;++n){auto result=queries[n].get();CHECK(result.success);CHECK(result.payload==std::to_string(n)+std::string(65536,'x'));}
}
TEST_CASE("Worker RPC selects local delivery and falls back only before send", "[rpc][local][zenoh]") {
    Bridge bridge;const std::string key="r2r/ros2/local_test/rpc";std::string error;
    REQUIRE(bridge.transport.declare_rpc(key,"",2,&error,true));const auto address=bridge.transport.local_rpc_address(key);REQUIRE(address.is_object());
    for(bool fallback:{false,true}) {
        auto target=address;if(fallback)target["socket"]="r2r.nonexistent.test";
        auto call=std::async(std::launch::async,[&]{Answer answer;answer.success=bridge.transport.query_rpc_local(key,"payload",1000,answer.payload,target,"",&answer.error);return answer;});
        WorkerZenohBridge::RpcMessage message;REQUIRE(bridge.transport.receive_rpc(key,1000,message));CHECK(message.payload=="payload");
        REQUIRE(bridge.transport.reply_rpc(key,message.id,"result"));auto result=call.get();CHECK(result.success);CHECK(result.payload=="result");
    }
    auto waiting=std::async(std::launch::async,[&]{WorkerZenohBridge::RpcMessage message;return bridge.transport.receive_rpc(key,5000,message);});
    bridge.transport.undeclare_rpc(key);REQUIRE(waiting.wait_for(std::chrono::seconds(1))==std::future_status::ready);CHECK_FALSE(waiting.get());
}
TEST_CASE("Local Worker RPC keeps authentication and pending capacity after ownership transfer", "[rpc][local][zenoh]") {
    Bridge bridge;TestTempDirectory temporary;
    const auto path=(temporary.path / "local-rpc-secret").string();
    {std::ofstream file(path);file<<std::string(48,'a');}::chmod(path.c_str(),0600);
    const std::string key="r2r/ros2/local_auth/rpc";std::string error;
    REQUIRE(bridge.transport.declare_rpc(key,path,1,&error,true));const auto address=bridge.transport.local_rpc_address(key);
    auto query=[&](const std::string& secret,const std::string& body,int timeout){Answer result;result.success=bridge.transport.query_rpc_local(key,body,timeout,result.payload,address,secret,&result.error);return result;};
    auto first=std::async(std::launch::async,[&]{return query(path,std::string(1048576,'x'),1000);});
    WorkerZenohBridge::RpcMessage request;REQUIRE(bridge.transport.receive_rpc(key,1000,request));CHECK(request.payload==std::string(1048576,'x'));
    auto overloaded=std::async(std::launch::async,[&]{return query(path,"overflow",80);});
    WorkerZenohBridge::RpcMessage extra;CHECK_FALSE(bridge.transport.receive_rpc(key,100,extra));CHECK_FALSE(overloaded.get().success);
    REQUIRE(bridge.transport.reply_rpc(key,request.id,"done"));CHECK(first.get().success);
    LocalRpcClient unsigned_client;
    auto invalid=std::async(std::launch::async,[&]{return exchange(unsigned_client,address,"unsigned",60);});
    CHECK_FALSE(bridge.transport.receive_rpc(key,100,extra));CHECK_FALSE(invalid.get().success);
    auto next=std::async(std::launch::async,[&]{return query(path,"next",1000);});
    REQUIRE(bridge.transport.receive_rpc(key,1000,extra));CHECK(extra.payload=="next");REQUIRE(bridge.transport.reply_rpc(key,extra.id,"ok"));CHECK(next.get().success);
    std::filesystem::remove(path);
}
TEST_CASE("Local RPC validates a changed PID even for a cached connection", "[rpc][local]") {
    LocalRpcServer server;LocalRpcClient client;
    auto call=std::async(std::launch::async,[&]{return exchange(client,server.address(),"first");});
    LocalRpcMessage message;REQUIRE(server.receive(1000,message));REQUIRE(message.connection->reply("ok"));REQUIRE(call.get().success);
    auto wrong=server.address();wrong["pid"]=::getpid()+1;
    const auto rejected=exchange(client,wrong,"must not arrive");CHECK_FALSE(rejected.success);CHECK_FALSE(rejected.sent);
    CHECK_FALSE(server.receive(10,message));
}
#ifdef __linux__
#include <sys/socket.h>
#include <sys/un.h>
TEST_CASE("Partial and malformed local frames leave other clients responsive", "[rpc][local][fault]") {
    LocalRpcServer server;LocalRpcClient client;
    struct Raw {
        int fd=-1;
        explicit Raw(const Json& address) {
            fd=::socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);
            if(fd<0)throw std::runtime_error("test socket failed");
            sockaddr_un target{};target.sun_family=AF_UNIX;
            const auto name=address.at("socket").get<std::string>();
            std::memcpy(target.sun_path+1,name.data(),name.size());
            if(::connect(fd,reinterpret_cast<sockaddr*>(&target),offsetof(sockaddr_un,sun_path)+1+name.size())) {
                ::close(fd);fd=-1;throw std::runtime_error("test socket connect failed");
            }
        }
        ~Raw(){if(fd>=0)::close(fd);}
    } partial(server.address()),invalid(server.address());
    const char start=1;REQUIRE(::send(partial.fd,&start,1,MSG_NOSIGNAL)==1);
    std::string oversized(36,'a');for(int n=0;n<4;++n)oversized[n]=char(0xff);
    REQUIRE(::send(invalid.fd,oversized.data(),oversized.size(),MSG_NOSIGNAL)==ssize_t(oversized.size()));
    auto call=std::async(std::launch::async,[&]{return exchange(client,server.address(),"complete");});
    LocalRpcMessage message;REQUIRE(server.receive(1000,message));CHECK(message.payload=="complete");
    REQUIRE(message.connection->reply("response"));CHECK(call.get().payload=="response");
    server.wake();CHECK_FALSE(server.receive(1000,message));
}
#endif
TEST_CASE("Local RPC keeps payload encryption with authenticated requests", "[rpc][local][crypto]") {
    TestTempDirectory temporary;
    const auto file=(temporary.path / "local-rpc-key").string();
    {std::ofstream output(file);output<<"current=1\n1 "<<std::string(64,'a')<<'\n';}::chmod(file.c_str(),0600);
    const char* previous=std::getenv("R2R_KEY_FILE");const std::string old=previous?previous:"";const bool had_previous=previous;
    struct Restore {
        std::string path,old;bool had;
        ~Restore(){if(had)::setenv("R2R_KEY_FILE",old.c_str(),1);else ::unsetenv("R2R_KEY_FILE");std::filesystem::remove(path);}
    } restore{file,old,had_previous};
    ::setenv("R2R_KEY_FILE",file.c_str(),1);
    Bridge bridge;const std::string key="r2r/ros2/local_encrypted/rpc";std::string error;
    REQUIRE(bridge.transport.declare_rpc(key,file,2,&error,true));const auto address=bridge.transport.local_rpc_address(key);
    auto call=std::async(std::launch::async,[&]{Answer result;result.success=bridge.transport.query_rpc_local(key,"encrypted request",1000,result.payload,address,file,&result.error);return result;});
    WorkerZenohBridge::RpcMessage message;REQUIRE(bridge.transport.receive_rpc(key,1000,message));CHECK(message.payload=="encrypted request");
    REQUIRE(bridge.transport.reply_rpc(key,message.id,"encrypted reply"));const auto result=call.get();CHECK(result.success);CHECK(result.payload=="encrypted reply");
}
