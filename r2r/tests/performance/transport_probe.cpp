// Same-machine, sequential ping/echo transport probe. Each sample is RTT / 2,
// not a synchronized one-way measurement. See README for path differences.
#include <r2r/core/shm_ring_buffer.hpp>
#include <r2r/core/worker_zenoh_bridge.hpp>
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>
#include <rclcpp/rclcpp.hpp>
#include <std_msgs/msg/u_int8_multi_array.hpp>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <mutex>
#include <numeric>
#include <string>
#include <string_view>
#include <thread>
#include <sys/resource.h>
#include <unistd.h>
using Clock = std::chrono::steady_clock;
using Message = std_msgs::msg::UInt8MultiArray;
using Ring = r2r::core::ShmRingBuffer;

void report(std::vector<double> samples, const std::string& mode, size_t bytes,
            double cpu_start, Clock::time_point begin) {
    std::sort(samples.begin(), samples.end());
    rusage usage{}; getrusage(RUSAGE_SELF, &usage);
    auto cpu = [](const timeval& t) { return t.tv_sec + t.tv_usec/1e6; };
    auto quantile = [&](double q) { return samples[static_cast<size_t>((samples.size()-1)*q)]; };
    const double elapsed = std::chrono::duration<double>(Clock::now()-begin).count();
    const double avg = std::accumulate(samples.begin(), samples.end(), 0.0)/samples.size();
    std::cout << "{\"mode\":\"" << mode << "\",\"bytes\":" << bytes
              << ",\"samples\":" << samples.size() << ",\"half_rtt_us_mean\":" << avg
              << ",\"half_rtt_us_p50\":" << quantile(.5) << ",\"half_rtt_us_p95\":" << quantile(.95)
              << ",\"half_rtt_us_p99\":" << quantile(.99)
              << ",\"sequential_payload_mib_s\":" << bytes*2.0*samples.size()/elapsed/(1024*1024)
              << ",\"initiator_cpu_s\":" << cpu(usage.ru_utime)+cpu(usage.ru_stime)-cpu_start
              << ",\"elapsed_s\":" << elapsed << "}\n";
}
void stamp(void* data, uint64_t sequence) {
    std::memcpy(data, &sequence, sizeof(sequence));
}
void validate_echo(const void* data, size_t size, size_t expected_size, uint64_t expected_sequence) {
    if(size!=expected_size || size<sizeof(uint64_t))throw std::runtime_error("Echo size mismatch");
    uint64_t sequence;std::memcpy(&sequence,data,sizeof(sequence));
    if(sequence!=expected_sequence || std::string_view(static_cast<const char*>(data),size).find_first_not_of('x',sizeof(sequence))!=std::string_view::npos)
        throw std::runtime_error("Echo sequence or full payload mismatch");
}
double cpu_seconds() {
    rusage u{};getrusage(RUSAGE_SELF,&u);
    return u.ru_utime.tv_sec+u.ru_utime.tv_usec/1e6+u.ru_stime.tv_sec+u.ru_stime.tv_usec/1e6;
}
int main(int argc, char** argv) {
    if (argc < 6) return 2;
    const std::string mode=argv[1], role=argv[2], prefix=argv[3];
    const size_t bytes=std::stoull(argv[4]);const int count=std::stoi(argv[5]), warmup=100;
    const int interval_us=argc>7?std::stoi(argv[7]):0;
    auto interval = [&] { if(interval_us>0)std::this_thread::sleep_for(std::chrono::microseconds(interval_us)); };
    std::vector<double> samples;
    spdlog::set_level(spdlog::level::warn);
    try {
        if(bytes<sizeof(uint64_t) || count<1)throw std::runtime_error("Require bytes >=8 and positive samples");
        if (mode=="shm") {
            const bool ping=role=="ping";
            Ring output,input;std::string error;
            auto a=Ring::make_name(prefix+"/a"),b=Ring::make_name(prefix+"/b");
            size_t capacity=std::max<size_t>(1<<20,bytes*4);
            if(!output.open(ping?a:b,capacity,Ring::Role::PRODUCER,&error) ||
               !input.open(ping?b:a,capacity,Ring::Role::CONSUMER,&error)) throw std::runtime_error(error);
            std::vector<char> payload(bytes,'x'), reply;
            // Both mappings exist before timing. Consumer can attach before data arrives.
            double cpu=0;Clock::time_point begin;
            for(int i=0;i<count+warmup;++i) {
                if(ping) {
                    if(i==warmup){cpu=cpu_seconds();begin=Clock::now();}
                    interval();
                    stamp(payload.data(),i);
                    auto sent=Clock::now();
                    if(!output.write(payload.data(),payload.size(),5000,&error)||!input.read(reply,5000)) throw std::runtime_error("SHM timeout "+error);
                    validate_echo(reply.data(),reply.size(),bytes,i);
                    if(i>=warmup)samples.push_back(std::chrono::duration<double,std::micro>(Clock::now()-sent).count()/2);
                } else {
                    if(!input.read(reply,10000)||!output.write(reply.data(),reply.size(),5000,&error)) throw std::runtime_error("SHM echo timeout "+error);
                }
            }
            if(ping)report(samples,mode,bytes,cpu,begin);
            input.close(true);output.close(true);return 0;
        }
        if(mode=="zenoh") {
            const bool ping=role=="ping";
            using Bridge=r2r::core::WorkerZenohBridge;
            Bridge bridge;std::string error;
            if(argc<7)throw std::runtime_error("pass local TCP port for Zenoh");
            auto endpoint="tcp/127.0.0.1:"+std::string(argv[6]);
            auto config=nlohmann::json{{"mode","peer"},{"scouting",{{"multicast",{{"enabled",false}}}}}};
            config[ping?"connect":"listen"]={{"endpoints",{endpoint}}};
            if(ping)config["listen"]={{"endpoints",nlohmann::json::array()}};
            if(!bridge.open(config.dump(),&error) || !bridge.declare_publisher("out",prefix+(ping?"/a":"/b"),&error) ||
               !bridge.declare_subscriber("in",prefix+(ping?"/b":"/a"),&error))throw std::runtime_error(error);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::vector<char> payload(bytes,'x'),reply;
            double cpu=0;Clock::time_point begin;
            for(int i=0;i<count+warmup;++i) {
                if(ping){
                    if(i==warmup){cpu=cpu_seconds();begin=Clock::now();}
                    interval();
                    stamp(payload.data(),i);
                    auto sent=Clock::now();
                    if(!bridge.publish("out",payload.data(),payload.size(),&error)||!bridge.read("in",5000,reply))throw std::runtime_error("Zenoh timeout "+error);
                    validate_echo(reply.data(),reply.size(),bytes,i);
                    if(i>=warmup)samples.push_back(std::chrono::duration<double,std::micro>(Clock::now()-sent).count()/2);
                }else if(!bridge.read("in",10000,reply)||!bridge.publish("out",reply.data(),reply.size(),&error))throw std::runtime_error("Zenoh echo timeout "+error);
            }
            if(ping)report(samples,mode,bytes,cpu,begin);
            return 0;
        }
        const bool intra=mode=="ros_intra",ping=role=="ping";
        rclcpp::init(argc,argv);
        rclcpp::NodeOptions options;options.use_intra_process_comms(intra);
        auto node=std::make_shared<rclcpp::Node>(ping?"probe_ping":"probe_echo",options);
        auto qos=rclcpp::QoS(10).reliable().durability_volatile();
        auto pub=node->create_publisher<Message>(prefix+(ping?"/a":"/b"),qos);
        std::mutex mutex;std::condition_variable cv;Message::UniquePtr returned;
        auto sub=node->create_subscription<Message>(prefix+(ping?"/b":"/a"),qos,[&](Message::UniquePtr msg){
            if(!ping){pub->publish(std::move(msg));return;}
            {std::lock_guard<std::mutex> lock(mutex);returned=std::move(msg);}cv.notify_one();
        });
        rclcpp::executors::SingleThreadedExecutor executor;executor.add_node(node);
        rclcpp::Node::SharedPtr echo; rclcpp::Publisher<Message>::SharedPtr echo_pub; rclcpp::Subscription<Message>::SharedPtr echo_sub;
        if(intra){
            echo=std::make_shared<rclcpp::Node>("probe_local_echo",options);
            echo_pub=echo->create_publisher<Message>(prefix+"/b",qos);
            echo_sub=echo->create_subscription<Message>(prefix+"/a",qos,[&](Message::UniquePtr msg){echo_pub->publish(std::move(msg));});
            executor.add_node(echo);
        }
        std::thread spin([&]{executor.spin();});
        auto stop=[&]{executor.cancel();if(spin.joinable())spin.join();rclcpp::shutdown();};
        if(!ping){
            const auto deadline=Clock::now()+std::chrono::seconds(60);
            while(rclcpp::ok()&&Clock::now()<deadline)std::this_thread::sleep_for(std::chrono::milliseconds(50));
            stop();return 0;
        }
        try {
            auto deadline=Clock::now()+std::chrono::seconds(10);
            while(pub->get_subscription_count()==0 && Clock::now()<deadline)std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if(pub->get_subscription_count()==0)throw std::runtime_error("ROS discovery timeout");
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            auto message=std::make_unique<Message>();message->data.resize(bytes,'x');
            double cpu=0;Clock::time_point begin;
            for(int i=0;i<count+warmup;++i){
                if(i==warmup){cpu=cpu_seconds();begin=Clock::now();}
                interval();
                stamp(message->data.data(),i);
                auto sent=Clock::now();pub->publish(std::move(message));
                std::unique_lock<std::mutex> lock(mutex);
                if(!cv.wait_for(lock,std::chrono::seconds(5),[&]{return bool(returned);}))throw std::runtime_error("ROS reply timeout");
                message=std::move(returned);lock.unlock();
                validate_echo(message->data.data(),message->data.size(),bytes,i);
                if(i>=warmup)samples.push_back(std::chrono::duration<double,std::micro>(Clock::now()-sent).count()/2);
            }
            report(samples,mode,bytes,cpu,begin);stop();
        }catch(...){stop();throw;}
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<"\n";return 1;}
}
