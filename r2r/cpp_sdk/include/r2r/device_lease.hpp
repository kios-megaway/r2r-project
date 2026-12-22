#pragma once
#include <r2r/resources.hpp>
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace r2r {
class DeviceLease {
public:
    explicit DeviceLease(const std::string& device_id) {
        if(device_id.empty() || device_id.size()>512 || device_id.find_first_not_of(" \t\r\n")==std::string::npos)
            throw std::invalid_argument("device_id must be a nonempty stable device identifier");
        const auto root=std::filesystem::temp_directory_path()/("r2r-device-leases-"+std::to_string(::getuid()));
        if(::mkdir(root.c_str(),0700)<0 && errno!=EEXIST)throw std::runtime_error("cannot create device lease directory");
        const auto path=root/(resources::detail::sha256(device_id)+".lock");
        fd_=::open(path.c_str(),O_CREAT|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600);
        if(fd_<0)throw std::runtime_error("cannot open device lease: "+device_id);
        if(::flock(fd_,LOCK_EX|LOCK_NB)<0) { close();throw std::runtime_error("device already owned: "+device_id); }
    }
    DeviceLease(const DeviceLease&)=delete;
    DeviceLease& operator=(const DeviceLease&)=delete;
    ~DeviceLease() { close(); }
    void close() noexcept { if(fd_>=0) { ::close(fd_);fd_=-1; } }
private:
    int fd_=-1;
};
}
