#include <r2r/primitive.hpp>
#include <chrono>
#include <thread>

class RosTopics final : public r2r::Primitive {
public:
    r2r::Json execute(r2r::Context& context) override {
        r2r::TopicOptions options;
        options.queue_max_messages=32;
        context.subscribe("native_ros/in","geometry_msgs/msg/Twist",options);
        context.subscribe("native_ros/tensor_in","r2r_msgs/msg/Tensor",options);
        context.subscribe("native_ros/loop","geometry_msgs/msg/Twist",options);
        int twists=0, tensors=0, looped=0, sent=0;
        const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(4);
        while (!context.cancelled() && std::chrono::steady_clock::now()<end) {
            if(auto message=context.receive("native_ros/in",10)) {
                if(message->at("linear").at("x")!=1.5)throw std::runtime_error("ROS Twist content mismatch");
                context.publish("native_ros/out",*message,"geometry_msgs/msg/Twist");
                ++twists;
            }
            if(auto tensor=context.receive("native_ros/tensor_in",0)) {
                if(tensor->at("data").size()!=65536 || tensor->at("data").at(65535)!=255)
                    throw std::runtime_error("ROS blob content mismatch");
                context.publish("native_ros/tensor_out",*tensor,"r2r_msgs/msg/Tensor");
                ++tensors;
            }
            if(sent<20) {
                context.publish("native_ros/loop",{{"linear",{{"x",0.75}}}},"geometry_msgs/msg/Twist");
                ++sent;
            }
            while(auto message=context.receive("native_ros/loop",0)) {
                if(message->at("linear").at("x")!=0.75)throw std::runtime_error("loop content mismatch");
                ++looped;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        context.unsubscribe("native_ros/in");
        if(twists<5 || tensors<2 || looped>sent || looped<5)throw std::runtime_error("missing ROS/Native traffic: " + r2r::Json{{"twists",twists},{"tensors",tensors},{"looped",looped},{"sent",sent}}.dump());
        return {{"twists",twists},{"tensors",tensors},{"looped",looped},{"sent",sent}};
    }
};
R2R_EXPORT_PRIMITIVE(RosTopics)
