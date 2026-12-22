#include <catch.hpp>
#include "r2r/collab/foreach_plan.hpp"
#include <openssl/sha.h>
#include <iomanip>
#include <sstream>
using namespace r2r::collab;using nlohmann::json;
namespace {
std::string digest(json j) {
 auto s=j.dump();unsigned char b[32];SHA256((const unsigned char*)s.data(),s.size(),b);
 std::ostringstream o;o<<std::hex<<std::setfill('0');for(auto c:b)o<<std::setw(2)<<int(c);return o.str();
}
json plan(){return json::parse(R"({"steps":[
 {"step_id":"goals","action":"R2R.FC.Goal.WebSocket","background":true,"outputs":{"goal":"batch"}},
 {"step_id":"collect","foreach":{"from":"batch","steps":[
  {"step_id":"pick","action":"Pick","inputs":{"goal":"batch"}},
  {"step_id":"put","action":"Put","waits":{"start":"pick"},"inputs":{"goal":"batch"}}
 ]}},
 {"step_id":"finish","action":"Finish","waits":{"start":"collect"}}
 ]})");}
json batch(){
 json item={{"instruction","pick"},{"target","water"},{"navigation_target","shelf"},{"arm","right"},{"pack_target","box"},{"placement","left"}};
 json b={{"schema_version","fc.goal_batch.v1"},{"session_id","s1"},{"request_id","b1"},{"revision",1},{"accepted_at_unix_ms",1000},{"items",json::array({item,item,item})}};
 b["goal_sha256"]=digest(b);return b;
}
}
TEST_CASE("bounded foreach rewrites local IDs, serial iterations, and stable group dependency", "[foreach]") {
 auto p=plan();auto b=batch();auto result=expand_foreach(p,b,"s1");
 REQUIRE(result["steps"].size()==8);
 REQUIRE(result["steps"][3]["waits"]["start"]=="fe_collect_0_put");
 REQUIRE(result["steps"].back()["waits"]["start"]=="fe_collect_2_put");
 auto first=result["steps"][1]["params"]["__foreach_goal"];
 auto second=result["steps"][3]["params"]["__foreach_goal"];
 REQUIRE(first["target"]==second["target"]);
 REQUIRE(first["goal_sha256"]!=second["goal_sha256"]);
 REQUIRE(first["item_index"]==0);REQUIRE(second["item_index"]==1);
 REQUIRE(first["schema_version"]=="fc.item_goal.v1");
 REQUIRE_THROWS(reject_foreach_internal(result));
}
TEST_CASE("foreach shape validation uses one iteration without injecting a target", "[foreach]") {
 auto result=expand_foreach(plan());REQUIRE(result["steps"].size()==4);
 REQUIRE_FALSE(result["steps"][1].contains("params"));
}
TEST_CASE("foreach rejects unsupported graphs before dispatch", "[foreach]") {
 for(auto key:{"role","loop","retry","background","outputs","foreach"}) {
  auto p=plan();p["steps"][1]["foreach"]["steps"][0][key]=true;
  REQUIRE_THROWS(parse_foreach(p));
 }
 auto p=plan();p["steps"][1]["foreach"]["steps"]=json::array();REQUIRE_THROWS(parse_foreach(p));
 p=plan();p["steps"][1]["foreach"]["steps"][1]["waits"]["start"]="finish";REQUIRE_THROWS(parse_foreach(p));
 p=plan();p["steps"][1]["foreach"]["from"]="missing";REQUIRE_THROWS(parse_foreach(p));
 p=plan();p["steps"].push_back(p["steps"][1]);REQUIRE_THROWS(parse_foreach(p));
 p=plan();p["steps"][0]["params"]["__goal_kind"]="batch";REQUIRE_THROWS(reject_foreach_internal(p));
}
TEST_CASE("foreach batch requires frozen bounded identity and digest", "[foreach]") {
 REQUIRE_NOTHROW(validate_foreach_batch(batch(),"s1"));
 REQUIRE_THROWS(validate_foreach_batch(batch(),"old"));
 auto b=batch();b["items"]=json::array();REQUIRE_THROWS(validate_foreach_batch(b,"s1"));
 b=batch();b["items"][0]["arm"]="other";REQUIRE_THROWS(validate_foreach_batch(b,"s1"));
 b=batch();b["items"][0]["target"]="box";REQUIRE_THROWS(validate_foreach_batch(b,"s1"));
 b=batch();b["revision"]=true;REQUIRE_THROWS(validate_foreach_batch(b,"s1"));
 b=batch();b["goal_sha256"]="forged";REQUIRE_THROWS(validate_foreach_batch(b,"s1"));
}
