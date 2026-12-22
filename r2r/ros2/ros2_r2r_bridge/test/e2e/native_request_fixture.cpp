#include <r2r/ros.hpp>
#include <fstream>
class Requests : public r2r::Primitive {
public:
    r2r::Json execute(r2r::Context& context) override {
        if(context.param<std::string>("mode","client")=="provider") {
            r2r::RosProvider provider(context,"native_provider","",context.param<std::string>("ledger",""));
            provider.service("native_add","example_interfaces/srv/AddTwoInts",[](const r2r::Json& request,r2r::RosInvocation& ctx)->r2r::RosOutcome {
                return ctx.result({{"sum",request.at("a").get<int64_t>()+request.at("b").get<int64_t>()}});
            });
            provider.action("native_fibonacci","example_interfaces/action/Fibonacci",[](const r2r::Json& request,r2r::RosInvocation& ctx)->r2r::RosOutcome {
                std::vector<int> sequence{0,1};const int order=request.at("order");
                while(int(sequence.size())<order) {
                    if(ctx.cancelled())return ctx.canceled({{"sequence",sequence}});
                    sequence.push_back(sequence[sequence.size()-1]+sequence[sequence.size()-2]);
                    ctx.feedback({{"sequence",sequence}});std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                return ctx.result({{"sequence",sequence}});
            });
            provider.serve();return {{"provider",true}};
        }
        auto client=context.ros_bridge("native_compat");
        if(client.call_service("add",{{"a",20},{"b",22}}).result().at("sum")!=42)throw std::runtime_error("Native ROS Service mismatch");
        auto goal=client.send_goal("fibonacci",{{"order",12}});
        if(goal.result().at("sequence").back()!=89 || goal.feedback().at("feedback").empty())throw std::runtime_error("Native ROS Action mismatch");
        auto canceled=client.send_goal("fibonacci",{{"order",100}});std::this_thread::sleep_for(std::chrono::milliseconds(30));canceled.cancel();
        if(canceled.wait().at("state")!="CANCELED")throw std::runtime_error("Native cancellation mismatch");
        r2r::RosQoS qos;qos.durability="transient_local";qos.depth=3;
        auto reader=client.subscriber("history",qos);if(!reader.read(3))throw std::runtime_error("Native history absent");
        auto writer=client.publisher("out");std::this_thread::sleep_for(std::chrono::milliseconds(200));writer.publish({{"data","native"}});
        if(client.clock().at("nanoseconds").get<int64_t>()<=0)throw std::runtime_error("Native ROS clock absent");
        return {{"service",true},{"action",true},{"cancel",true},{"history",true},{"publisher",true},{"clock",true}};
    }
};
R2R_EXPORT_PRIMITIVE(Requests)
