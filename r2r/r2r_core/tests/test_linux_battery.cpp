#include "catch.hpp"
#include "r2r/hardware/linux_battery.hpp"
#include "r2r/hardware/resource_monitor.hpp"
#include "r2r/collab/stsa_bidder.hpp"
#include "r2r/safety/guardian.hpp"
#include <fstream>
#include <limits>
#include <unistd.h>
using namespace r2r;
namespace fs = std::filesystem;
namespace {
struct Sysfs {
    fs::path root;
    Sysfs() { char dir[]="/tmp/r2r-battery-XXXXXX"; root=mkdtemp(dir); }
    ~Sysfs() { fs::remove_all(root); }
    void put(const std::string& device,const std::string& attr,const std::string& value) {
        fs::create_directories(root/device); std::ofstream(root/device/attr)<<value<<'\n';
    }
    void battery(const std::string& name="BAT0") {put(name,"type","Battery");put(name,"present","1");}
    std::optional<double> read() { return hardware::read_linux_battery_soc(root); }
};
}
TEST_CASE("Linux battery capacity is measured without simulated discharge", "[battery]") {
    Sysfs f;f.battery();f.put("BAT0","capacity","73");
    REQUIRE(f.read().value()==Approx(.73));
    for(int i=0;i<10002;++i) REQUIRE(f.read().value()==Approx(.73));
    f.put("BAT0","capacity","0");REQUIRE(f.read().value()==0.0);
    f.put("BAT0","capacity","100");REQUIRE(f.read().value()==1.0);
}
TEST_CASE("Linux battery energy and charge fallback", "[battery]") {
    Sysfs f;f.battery();
    SECTION("energy ratio") {f.put("BAT0","energy_now","25000000");f.put("BAT0","energy_full","50000000");REQUIRE(f.read().value()==Approx(.5));}
    SECTION("charge ratio, invalid capacity") {f.put("BAT0","capacity","101");f.put("BAT0","charge_now","1200000");f.put("BAT0","charge_full","4000000");REQUIRE(f.read().value()==Approx(.3));}
    SECTION("not design capacity") {f.put("BAT0","charge_now","100");f.put("BAT0","charge_full_design","200");REQUIRE_FALSE(f.read());}
    SECTION("zero full") {f.put("BAT0","energy_now","0");f.put("BAT0","energy_full","0");REQUIRE_FALSE(f.read());}
    SECTION("over full") {f.put("BAT0","energy_now","11");f.put("BAT0","energy_full","10");REQUIRE_FALSE(f.read());}
}
TEST_CASE("Linux no battery, absence, accessories and missing sysfs are unknown", "[battery]") {
    Sysfs f;
    SECTION("mains only") {f.put("AC","type","Mains");f.put("AC","online","1");REQUIRE_FALSE(f.read());}
    SECTION("missing root") {REQUIRE_FALSE(hardware::read_linux_battery_soc(f.root/"missing"));}
    SECTION("removed battery") {f.battery();f.put("BAT0","capacity","0");f.put("BAT0","present","0");REQUIRE_FALSE(f.read());}
    SECTION("peripheral battery") {f.battery();f.put("BAT0","capacity","0");f.put("BAT0","scope","Device");REQUIRE_FALSE(f.read());}
    SECTION("present optional") {f.put("BAT0","type","Battery");f.put("BAT0","capacity","48");REQUIRE(f.read().value()==Approx(.48));}
    SECTION("hotplug") {f.battery();f.put("BAT0","capacity","17");REQUIRE(f.read());fs::remove_all(f.root/"BAT0");REQUIRE_FALSE(f.read());}
}
TEST_CASE("Linux malformed battery attributes never become full or empty readings", "[battery]") {
    Sysfs f;f.battery();
    for(auto s: {"-1","nan","inf","12garbage","","200","1e9999"}) {f.put("BAT0","capacity",s);REQUIRE_FALSE(f.read());}
    f.put("BAT0","capacity","25");f.put("BAT0","present","nonsense");REQUIRE_FALSE(f.read());
}
TEST_CASE("Linux multiple batteries take minimum measured SOC and follow sysfs symlinks", "[battery]") {
    Sysfs f;f.battery();f.put("BAT0","capacity","80");f.battery("BAT1");f.put("BAT1","capacity","10");
    REQUIRE(f.read().value()==Approx(.1));f.put("BAT1","present","0");REQUIRE(f.read().value()==Approx(.8));
    fs::create_directory_symlink(f.root/"BAT0",f.root/"alias");REQUIRE(f.read().value()==Approx(.8));
}
TEST_CASE("Battery contract preserves real low-SOC protection without rejecting unknown telemetry", "[battery]") {
    Sysfs f;
    auto manifest=f.root/"manifest.yaml";
    std::ofstream(manifest)<<"uuid: battery_test\ncapabilities:\n  - id: Test.Sleep\n    implementations:\n      - name: python\n        driver: python\n        profiles:\n          - name: Default\n            quality: 1.0\n            costs: {latency: 0.1, energy: 0.1, compute: 0.1}\n";
    core::ContextConfig cfg;cfg.manifest_path=manifest.string();core::R2RContext context(cfg);REQUIRE(context.init());
    collab::StsaWeights weights;collab::StsaBidder bidder(context,weights);
    collab::TaskRequest task;task.model_selector="Test.Sleep";ResourceStatus res;LinkState link;
    for(double value:{-1.,.8,std::numeric_limits<double>::quiet_NaN(),2.}) {
        res.battery_soc=value;REQUIRE(bidder.calculate_bid(task,res,link).score>0);
    }
    for(double value:{0.,.1,.15}) {res.battery_soc=value;REQUIRE(bidder.calculate_bid(task,res,link).score==0);}
    core::GuardianConfig gc;core::Guardian guardian(gc);res.battery_soc=-1;
    REQUIRE(guardian.check_vital_signs(res)==core::SafetyLevel::SAFE);
    res.battery_soc=.8;REQUIRE(guardian.check_vital_signs(res)==core::SafetyLevel::SAFE);
    res.battery_soc=.05;REQUIRE(guardian.check_vital_signs(res)==core::SafetyLevel::WARNING);
}
