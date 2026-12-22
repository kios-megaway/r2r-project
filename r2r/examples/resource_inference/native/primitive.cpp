#include <r2r/primitive.hpp>
#include <r2r/resources.hpp>
#include <atomic>
#include <cmath>

namespace {
namespace resources = r2r::resources;
struct Policy {double gain,limit;uint64_t load_id;};
struct MockPolicyLoader final : resources::ResourceLoader {
    uint64_t loads=0,unloads=0;
    std::any load(const resources::ResolvedResource& resource,const resources::ResourceContext& context) override {
        context.check_cancelled();
        std::ifstream weights_stream(resource.path/"weights.json"),config_stream(resource.path/"config.json");
        auto weights=r2r::Json::parse(weights_stream),config=r2r::Json::parse(config_stream);
        double gain=weights.at("gain"),limit=config.at("limit");
        if(!std::isfinite(gain)||!std::isfinite(limit)||gain<=0||gain>10||limit<=0||limit>1)
            throw resources::ResourceConfigError("invalid mock policy bundle");
        static std::atomic<uint64_t> next_id{0};
        auto policy=std::make_shared<Policy>(Policy{gain,limit,++next_id});++loads;
        return policy;
    }
    void unload(std::any& value) override {value.reset();++unloads;}
};
resources::ResourceSpec descriptor(const std::string& model) {
    return resources::ResourceSpec({{"schema_version","r2r.resource.v1"},{"id","mock-grasp-"+model},
        {"kind","policy"},{"version","1"},{"uri","package://assets/"+model},{"loader","mock-policy"},
        {"options",{{"device","cpu"}}},{"cost",2}});
}
class Inference final : public r2r::Primitive {
    std::unique_ptr<resources::ResourceManager> resources_;
    std::shared_ptr<MockPolicyLoader> loader_;
public:
    void init(const r2r::Json& config) override {
        // Resolve assets relative to this plugin's installed package, never cwd.
        resources_=std::make_unique<resources::ResourceManager>(resources::package_directory(),
            config.value("max_entries",size_t(3)),config.value("budget",uint64_t(5)));
        loader_=std::make_shared<MockPolicyLoader>();resources_->register_loader("mock-policy",loader_);
    }
    r2r::Json execute(r2r::Context& ctx) override {
        auto model=ctx.param<std::string>("model","");
        auto episode=ctx.param<std::string>("episode_id","");
        auto feature=ctx.param<double>("feature",0.25);
        if((model!="general"&&model!="precision")||episode.empty()||!std::isfinite(feature))
            throw resources::ResourceConfigError("invalid model, episode_id or feature");
        if(ctx.cancelled()) throw resources::ResourceCancelled("cancelled before model use");
        auto policy=resources_->acquire(descriptor(model),[&ctx]{return ctx.cancelled();});
        auto calibration=resources_->acquire(r2r::Json{{"schema_version","r2r.resource.v1"},
            {"id","mock-calibration"},{"kind","calibration"},{"version","1"},
            {"uri","package://assets/calibration.json"},{"loader","json"},{"cost",1}},[&ctx]{return ctx.cancelled();});
        const auto& value=*policy.value<std::shared_ptr<Policy>>();
        auto action=std::clamp(feature*value.gain+calibration.value<r2r::Json>().at("offset").get<double>(),-value.limit,value.limit);
        return {{"inference",{{"simulated",true},{"episode_id",episode},{"model",model},{"action",action},
            {"resource_key",policy.key()},{"fingerprint",policy.fingerprint()},{"load_id",value.load_id},
            {"loads",loader_->loads},{"unloads",loader_->unloads}}}};
    }
    void cleanup() override {if(resources_) resources_->close();}
};
}
R2R_EXPORT_PRIMITIVE(Inference)
