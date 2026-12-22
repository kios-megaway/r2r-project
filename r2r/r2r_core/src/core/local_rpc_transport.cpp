#include <r2r/core/local_rpc_transport.hpp>
#include <chrono>
#include <cstring>
#include <mutex>
#include <map>
#include <vector>
#include <fstream>
#include <algorithm>
#include <stdexcept>
#include <openssl/rand.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/eventfd.h>
#include <sys/uio.h>
#include <poll.h>
#include <cerrno>
#endif
namespace r2r::core {
#ifdef __linux__
namespace {
using Clock=std::chrono::steady_clock;
constexpr size_t max_frame=4*1024*1024+2048;
struct Fd {
    int value=-1;
    explicit Fd(int value=-1):value(value){}
    ~Fd(){if(value>=0)::close(value);}
    Fd(const Fd&)=delete;Fd& operator=(const Fd&)=delete;
};
std::string boot_id() {
    static const auto value=[] {std::ifstream file("/proc/sys/kernel/random/boot_id");std::string id;file>>id;return id;}();
    return value;
}
size_t frame_size(const char* p){size_t n=0;for(int i=0;i<4;++i)n|=size_t(uint8_t(p[i]))<<(8*i);return n;}
void frame_header(char* p,size_t n){for(int i=0;i<4;++i)p[i]=char(n>>(8*i));}
bool wait_fd(int fd,short events,Clock::time_point deadline) {
    while(true) {
        const auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-Clock::now()).count();
        if(remaining<0)return false;
        pollfd item{fd,events,0};const int status=::poll(&item,1,int(std::min<int64_t>(remaining+1,60000)));
        if(status<0 && errno==EINTR)continue;
        return status>0 && (item.revents&events);
    }
}
bool read_all(int fd,char* data,size_t size,Clock::time_point deadline) {
    while(size) {
        auto n=::recv(fd,data,size,0);
        if(n>0){data+=n;size-=size_t(n);continue;}
        if(n<0 && errno==EINTR)continue;
        if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK) && wait_fd(fd,POLLIN,deadline))continue;
        return false;
    }
    return true;
}
bool send_parts(int fd,const char* header,size_t header_size,std::string_view body,Clock::time_point deadline,bool& sent) {
    iovec pieces[2]={{const_cast<char*>(header),header_size},{const_cast<char*>(body.data()),body.size()}};
    size_t current=0;
    while(current<2) {
        if(pieces[current].iov_len==0){++current;continue;}
        msghdr message{};message.msg_iov=pieces+current;message.msg_iovlen=2-current;
        auto n=::sendmsg(fd,&message,MSG_NOSIGNAL);
        if(n>0) {
            sent=true;auto used=size_t(n);
            while(current<2 && used>=pieces[current].iov_len){used-=pieces[current].iov_len;++current;}
            if(current<2){pieces[current].iov_base=static_cast<char*>(pieces[current].iov_base)+used;pieces[current].iov_len-=used;}
            continue;
        }
        if(n<0 && errno==EINTR)continue;
        if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK) && wait_fd(fd,POLLOUT,deadline))continue;
        return false;
    }
    return true;
}
sockaddr_un socket_address(const std::string& name,socklen_t& size) {
    if(name.empty() || name.size()>sizeof(sockaddr_un::sun_path)-2)throw std::runtime_error("invalid local RPC address");
    sockaddr_un value{};value.sun_family=AF_UNIX;std::memcpy(value.sun_path+1,name.data(),name.size());
    size=offsetof(sockaddr_un,sun_path)+1+name.size();return value;
}
}
struct LocalRpcConnection::State {
    Fd fd;std::mutex writer;
    char header[36]{};size_t header_read=0,body_read=0,body_size=0;
    std::string body;Clock::time_point last_activity=Clock::now();
    explicit State(int fd):fd(fd){}
    int receive(LocalRpcMessage& message,size_t budget) {
        while(header_read<sizeof(header)) {
            auto n=::recv(fd.value,header+header_read,sizeof(header)-header_read,0);
            if(n>0){last_activity=Clock::now();header_read+=size_t(n);continue;}
            if(n<0 && errno==EINTR)continue;
            return n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)?0:-1;
        }
        if(!body_size) {
            body_size=frame_size(header);
            if(!body_size || body_size>max_frame || body_size>budget || std::string_view(header+4,32).find_first_not_of("0123456789abcdef")!=std::string_view::npos)return -1;
            body.resize(body_size);
        }
        while(body_read<body_size) {
            auto n=::recv(fd.value,body.data()+body_read,body_size-body_read,0);
            if(n>0){last_activity=Clock::now();body_read+=size_t(n);continue;}
            if(n<0 && errno==EINTR)continue;
            return n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)?0:-1;
        }
        message.nonce.assign(header+4,32);message.payload=std::move(body);
        header_read=body_read=body_size=0;return 1;
    }
};
LocalRpcConnection::LocalRpcConnection(int fd):state_(std::make_unique<State>(fd)){}
LocalRpcConnection::~LocalRpcConnection()=default;
bool LocalRpcConnection::reply(std::string_view payload) {
    if(payload.size()>max_frame)return false;
    std::lock_guard<std::mutex> lock(state_->writer);char header[4];frame_header(header,payload.size());bool sent=false;
    const bool ok=send_parts(state_->fd.value,header,4,payload,Clock::now()+std::chrono::milliseconds(100),sent);
    if(!ok)::shutdown(state_->fd.value,SHUT_RDWR);
    return ok;
}
struct LocalRpcServer::State {
    Fd listener,wakeup;std::string name;
    std::vector<std::shared_ptr<LocalRpcConnection>> clients;
    size_t next_client=0;
    State() {
        if(boot_id().empty())return;
        unsigned char random[16];if(RAND_bytes(random,sizeof(random))!=1)return;
        name="r2r.rpc.";for(auto byte:random){name+="0123456789abcdef"[byte>>4];name+="0123456789abcdef"[byte&15];}
        listener.value=::socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
        wakeup.value=::eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK);
        if(listener.value<0 || wakeup.value<0)return;
        socklen_t size;const auto address=socket_address(name,size);
        if(::bind(listener.value,reinterpret_cast<const sockaddr*>(&address),size) || ::listen(listener.value,64)) {::close(listener.value);listener.value=-1;}
    }
};
LocalRpcServer::LocalRpcServer():state_(std::make_unique<State>()){}
LocalRpcServer::~LocalRpcServer()=default;
bool LocalRpcServer::available() const{return state_->listener.value>=0 && state_->wakeup.value>=0;}
nlohmann::json LocalRpcServer::address() const {
    if(!available())return nullptr;
    return {{"boot_id",boot_id()},{"socket",state_->name},{"pid",::getpid()},{"uid",::geteuid()}};
}
void LocalRpcServer::wake() noexcept {
    if(state_->wakeup.value>=0){uint64_t one=1;const auto ignored=::write(state_->wakeup.value,&one,sizeof(one));(void)ignored;}
}
bool LocalRpcServer::receive(int timeout_ms,LocalRpcMessage& message) {
    if(!available())return false;
    const auto deadline=Clock::now()+std::chrono::milliseconds(std::max(0,timeout_ms));
    do {
        const auto now=Clock::now();
        state_->clients.erase(std::remove_if(state_->clients.begin(),state_->clients.end(),[&](const auto& client){
            const auto& state=*client->state_;const auto lease=(state.header_read || state.body_size)?std::chrono::seconds(10):std::chrono::seconds(60);
            return now-state.last_activity>lease;
        }),state_->clients.end());
        std::vector<pollfd> items={{state_->listener.value,POLLIN,0},{state_->wakeup.value,POLLIN,0}};
        for(const auto& client:state_->clients)items.push_back({client->state_->fd.value,POLLIN,0});
        const auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-Clock::now()).count();
        const int status=::poll(items.data(),items.size(),int(std::max<int64_t>(0,remaining+1)));
        if(status<0 && errno==EINTR)continue;
        if(status<=0)return false;
        if(items[1].revents&POLLIN){uint64_t n;const auto ignored=::read(state_->wakeup.value,&n,sizeof(n));(void)ignored;return false;}
        if(items[0].revents&POLLIN) {
            while(true) {
                int fd=::accept4(state_->listener.value,nullptr,nullptr,SOCK_CLOEXEC|SOCK_NONBLOCK);
                if(fd<0)break;
                ucred credentials{};socklen_t size=sizeof(credentials);
                if(state_->clients.size()>=64 || ::getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&credentials,&size) || credentials.uid!=::geteuid()) {::close(fd);continue;}
                state_->clients.emplace_back(new LocalRpcConnection(fd));
            }
        }
        const size_t count=items.size()-2;
        const size_t start=count?state_->next_client%count:0;
        for(size_t offset=0;offset<count;++offset) {
            const size_t index=(start+offset)%count;
            if(!items[index+2].revents)continue;
            size_t allocated=0;for(const auto& peer:state_->clients)allocated+=peer->state_->body_size;
            auto& client=state_->clients[index];
            const int result=client->state_->receive(message,64*1024*1024-std::min(allocated,size_t(64*1024*1024)));
            if(result>0){state_->next_client=index+1;message.connection=client;return true;}
            if(result<0 || (items[index+2].revents&(POLLERR|POLLNVAL|POLLHUP))) {
                state_->clients.erase(state_->clients.begin()+index);state_->next_client=index;break;
            }
        }
    }while(Clock::now()<deadline);
    return false;
}
struct LocalRpcClient::State {
    std::mutex mutex;std::map<std::string,std::vector<std::shared_ptr<LocalRpcConnection>>> idle;
    size_t connections=0;
};
LocalRpcClient::LocalRpcClient():state_(std::make_unique<State>()){}
LocalRpcClient::~LocalRpcClient()=default;
bool LocalRpcClient::exchange(const nlohmann::json& info,const std::string& nonce,std::string_view payload,
                              int timeout_ms,std::string& reply,bool& transmitted,std::string& error) {
    transmitted=false;
    try {
        if(!info.is_object() || boot_id().empty() || info.value("boot_id",std::string())!=boot_id() || info.value("uid",uint64_t(-1))!=::geteuid())return false;
        const auto name=info.at("socket").get<std::string>();
        const int pid=info.at("pid").get<int>();
        if(pid<=0 || timeout_ms<1 || timeout_ms>60000)return false;
        const auto pool_key=name+":"+std::to_string(pid);
        const auto deadline=Clock::now()+std::chrono::milliseconds(timeout_ms);
        if(payload.size()>max_frame || nonce.size()!=32 || nonce.find_first_not_of("0123456789abcdef")!=std::string::npos)
            throw std::runtime_error("invalid local RPC frame");
        std::shared_ptr<LocalRpcConnection> connection;
        {std::lock_guard<std::mutex> lock(state_->mutex);
         if(state_->connections>=64) {
             for(auto& item:state_->idle)if(item.first!=pool_key && !item.second.empty()) {
                 item.second.pop_back();--state_->connections;break;
             }
         }
         if(state_->idle.size()>=64) {
             for(auto it=state_->idle.begin();it!=state_->idle.end();) {
                 if(it->second.empty())it=state_->idle.erase(it);else ++it;
             }
         }
         auto& idle=state_->idle[pool_key];
         if(!idle.empty()){connection=std::move(idle.back());idle.pop_back();}
         else {if(state_->connections>=64)return false;++state_->connections;}}
        struct Return {
            State& state;std::string name;std::shared_ptr<LocalRpcConnection>& connection;bool keep=false;
            ~Return(){std::lock_guard<std::mutex> lock(state.mutex);if(keep && connection)state.idle[name].push_back(std::move(connection));else --state.connections;}
        } release{*state_,pool_key,connection};
        if(!connection) {
            int fd=::socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);if(fd<0)return false;
            connection=std::shared_ptr<LocalRpcConnection>(new LocalRpcConnection(fd));
            socklen_t size;const auto address=socket_address(name,size);
            if(::connect(fd,reinterpret_cast<const sockaddr*>(&address),size) && errno!=EINPROGRESS)return false;
            if(!wait_fd(fd,POLLOUT,deadline))return false;
            int failure=0;size=sizeof(failure);if(::getsockopt(fd,SOL_SOCKET,SO_ERROR,&failure,&size) || failure)return false;
            ucred credentials{};size=sizeof(credentials);
            if(::getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&credentials,&size) || credentials.uid!=::geteuid() || credentials.pid!=pid)return false;
        }
        char header[36];frame_header(header,payload.size());std::memcpy(header+4,nonce.data(),32);
        if(!send_parts(connection->state_->fd.value,header,sizeof(header),payload,deadline,transmitted))throw std::runtime_error("local RPC send failed; outcome may be unknown");
        char response[4];
        if(!read_all(connection->state_->fd.value,response,4,deadline))throw std::runtime_error("local RPC reply timed out or disconnected; outcome may be unknown");
        const auto size=frame_size(response);if(size>max_frame)throw std::runtime_error("local RPC reply exceeds limit");
        reply.resize(size);
        if(!read_all(connection->state_->fd.value,reply.data(),reply.size(),deadline))throw std::runtime_error("truncated local RPC reply; outcome may be unknown");
        release.keep=true;return true;
    }catch(const std::exception& failure){error=failure.what();return false;}
}
#else
struct LocalRpcConnection::State{};
LocalRpcConnection::LocalRpcConnection(int){}LocalRpcConnection::~LocalRpcConnection()=default;
bool LocalRpcConnection::reply(std::string_view){return false;}
struct LocalRpcServer::State{};
LocalRpcServer::LocalRpcServer():state_(std::make_unique<State>()){}LocalRpcServer::~LocalRpcServer()=default;
bool LocalRpcServer::available() const{return false;}nlohmann::json LocalRpcServer::address() const{return nullptr;}
bool LocalRpcServer::receive(int,LocalRpcMessage&){return false;}void LocalRpcServer::wake() noexcept{}
struct LocalRpcClient::State{};
LocalRpcClient::LocalRpcClient():state_(std::make_unique<State>()){}LocalRpcClient::~LocalRpcClient()=default;
bool LocalRpcClient::exchange(const nlohmann::json&,const std::string&,std::string_view,int,std::string&,bool& transmitted,std::string&){transmitted=false;return false;}
#endif
} // namespace r2r::core
