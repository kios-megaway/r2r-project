#include <r2r/core/memory_client.hpp>
#include <r2r/core/memory_store.hpp>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <cerrno>

namespace r2r::core {
nlohmann::json local_memory_request(const nlohmann::json& params) {
    auto body=params;
    if(const char* path=std::getenv("R2R_LOCAL_TOKEN_FILE")) {
        std::ifstream stream(path);std::string token;
        if(!stream || !std::getline(stream,token) || token.size()>4096)throw MemoryError("UNAUTHORIZED","cannot read local daemon token");
        body["__token"]=token;
    }
    auto request=nlohmann::json({{"command","memory"},{"params",body}}).dump();
    if(request.size()>3*1048576)throw MemoryError("INVALID_ARGUMENT","memory request too large");
    int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);
    if(fd<0)throw MemoryError("MEMORY_UNAVAILABLE","cannot open memory connection");
    auto close_fd=[](int* value){::close(*value);delete value;};
    std::unique_ptr<int,decltype(close_fd)> owned(new int(fd),close_fd);
    timeval timeout{10,0};setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    sockaddr_un address{};address.sun_family=AF_UNIX;
    const char* path=std::getenv("R2R_DAEMON_SOCKET");if(!path || !*path)path="/tmp/r2r_daemon.sock";
    if(std::strlen(path)>=sizeof(address.sun_path))throw MemoryError("INVALID_ARGUMENT","daemon socket path too long");
    std::strcpy(address.sun_path,path);
    if(connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address)))throw MemoryError("MEMORY_UNAVAILABLE","memory daemon unavailable");
    auto write=[&](const char* data,size_t length){while(length){auto count=send(fd,data,length,MSG_NOSIGNAL);if(count<0 && errno==EINTR)continue;if(count<=0)throw MemoryError("MEMORY_UNAVAILABLE","memory outcome unknown; retry only the same idempotent request");data+=count;length-=count;}};
    auto read=[&](char* data,size_t length){while(length){auto count=recv(fd,data,length,0);if(count<0 && errno==EINTR)continue;if(count<=0)throw MemoryError("MEMORY_UNAVAILABLE","memory outcome unknown; retry only the same idempotent request");data+=count;length-=count;}};
    uint32_t size=htonl(request.size());write(reinterpret_cast<const char*>(&size),4);write(request.data(),request.size());
    read(reinterpret_cast<char*>(&size),4);size=ntohl(size);
    if(!size || size>4*1048576)throw MemoryError("MEMORY_UNAVAILABLE","invalid memory response size");
    std::string reply(size,'\0');read(reply.data(),reply.size());auto response=nlohmann::json::parse(reply);
    if(!response.value("success",false)) {
        auto error=response.value("error",nlohmann::json::object());
        throw MemoryError(error.value("code",std::string("MEMORY_UNAVAILABLE")),error.value("message",response.value("message",std::string("memory request failed"))));
    }
    return response.at("data");
}
}
