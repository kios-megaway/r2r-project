#include "r2r/collab/foreach_plan.hpp"
#include <openssl/sha.h>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <set>
#include <regex>
namespace r2r::collab {
using json=nlohmann::json;
namespace {
void need(bool ok,const std::string& msg) { if(!ok) throw std::invalid_argument("foreach: "+msg); }
std::string hash(const json& j) {
    auto text=j.dump(); unsigned char bytes[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(text.data()),text.size(),bytes);
    std::ostringstream out;out<<std::hex<<std::setfill('0');for(auto b:bytes) out<<std::setw(2)<<int(b);return out.str();
}
void id(const json& s) {
    need(s.is_object() && s.contains("step_id") && s["step_id"].is_string(),"explicit step_id required");
    need(std::regex_match(s["step_id"].get<std::string>(),std::regex("[A-Za-z][A-Za-z0-9_]{0,63}")),"step IDs must be simple identifiers");
}
std::string prefix(const std::string& group,size_t i) {return "fe_"+group+"_"+std::to_string(i)+"_";}
void linear(const json& steps,const std::string& initial) {
    std::string prev=initial;
    for(const auto& s:steps) {
        id(s);need(s.contains("action") && s["action"].is_string(),"body/suffix requires action");
        for(const char* key:{"foreach","background","loop","race","role","retry","reinject","re_auction","outputs","emits","signals","depends_on","streams"})
            need(!s.contains(key),std::string("unsupported finite step field: ")+key);
        if(prev.empty()) need(!s.contains("waits"),"first body step has no waits; group entry is implicit");
        else need(s.contains("waits") && s["waits"]==json{{"start",prev}},"v1 body/suffix must be a linear waits.start chain");
        if(s.contains("timeout_ms"))need(s["timeout_ms"].is_number_integer() && s["timeout_ms"]>0 && s["timeout_ms"]<=120000,"finite timeout out of range");
        prev=s["step_id"].get<std::string>();
    }
}
}
bool has_foreach(const json& p) {
    if(!p.is_object()||!p.contains("steps")||!p["steps"].is_array())return false;
    for(const auto&s:p["steps"])if(s.is_object()&&s.contains("foreach"))return true;
    return false;
}
void reject_foreach_internal(const json& node) {
    if(node.is_object())for(auto it=node.begin();it!=node.end();++it) {
        need(it.key()!="__foreach_goal" && it.key()!="__goal_kind","reserved runtime field");
        reject_foreach_internal(it.value());
    }else if(node.is_array())for(const auto& child:node)reject_foreach_internal(child);
}
ForeachPlan parse_foreach(const json& p) {
    need(has_foreach(p),"missing foreach");
    need(!p.contains("roles")&&!p.value("reinject",false),"first version is single-node, no reinject");
    ForeachPlan f;f.backgrounds=json::array();f.suffix=json::array();bool found=false;
    std::set<std::string> names,tunnels;
    for(const auto&s:p["steps"]) {
        id(s);auto sid=s["step_id"].get<std::string>();need(names.insert(sid).second,"duplicate step ID");
        need(sid.rfind("fe_",0)!=0,"fe_ is reserved for iterations");
        if(s.contains("foreach")) {
            need(!found,"only one foreach group per task in v1");found=true;f.group_id=sid;
            for(auto it=s.begin();it!=s.end();++it)need(it.key()=="step_id"||it.key()=="foreach"||it.key()=="timeout_ms","group accepts step_id/foreach/timeout_ms only");
            auto spec=s["foreach"];
            need(spec.is_object()&&spec.size()==2&&spec.contains("from")&&spec["from"].is_string()&&spec.contains("steps")&&spec["steps"].is_array(),"foreach needs from stream tunnel and steps array");
            f.source_tunnel=spec["from"];f.body=spec["steps"];
            need(!f.body.empty()&&f.body.size()<=8,"body requires 1..8 finite steps");
            linear(f.body,"");
            std::set<std::string> local;for(const auto& child:f.body)need(local.insert(child["step_id"].get<std::string>()).second,"duplicate body ID");
            if(s.contains("timeout_ms")) {
                need(s["timeout_ms"].is_number_integer()&&s["timeout_ms"]>=1&&s["timeout_ms"]<=300000,"group timeout 1..300000ms");
                f.timeout_ms=s["timeout_ms"];
            }
        }else if(!found) {
            need(s.value("background",false),"only background producers may precede group");
            need(s.contains("action")&&s["action"].is_string()&&s.contains("outputs")&&s["outputs"].is_object(),"background producer requires action/outputs");
            for(const char* k:{"waits","inputs","loop","race","role","retry","milestone","re_auction","depends_on","signals","emits","streams"})need(!s.contains(k),"unsupported background producer field");
            for(auto it=s["outputs"].begin();it!=s["outputs"].end();++it) {
                need(it.value().is_string() && std::regex_match(it.value().get<std::string>(),std::regex("[A-Za-z][A-Za-z0-9_]{0,63}")),"simple stream tunnel names required");
                need(tunnels.insert(it.value().get<std::string>()).second,"duplicate output tunnel");
            }
            f.backgrounds.push_back(s);
        }else f.suffix.push_back(s);
    }
    need(found&&!f.backgrounds.empty(),"background producers and foreach required");linear(f.suffix,f.group_id);
    int sources=0;
    for(const auto&s:f.backgrounds)for(auto it=s["outputs"].begin();it!=s["outputs"].end();++it)if(it.value()==f.source_tunnel) {
        need(s["action"]=="R2R.FC.Goal.WebSocket"&&it.key()=="goal","batch source must be R2R.FC.Goal.WebSocket.goal");
        f.source_step=s["step_id"];++sources;
    }
    need(sources==1,"unique batch source required");
    for(const auto&s:f.body) {
        if(s.contains("inputs")&&s["inputs"].contains("goal"))need(s["inputs"]["goal"]==f.source_tunnel,"all body goals must reference foreach source");
        if(s.contains("milestone"))need(s["milestone"].contains("context_inputs")&&s["milestone"]["context_inputs"]==json{{"goal",f.source_tunnel}},"body milestone requires same item goal context");
    }
    for(const auto&s:f.suffix)need(!s.contains("inputs")||!s["inputs"].contains("goal"),"suffix cannot read current item; use static task parameters");
    return f;
}
json validate_foreach_batch(const json& b,const std::string& session_id) {
    need(b.is_object()&&b.value("schema_version","")=="fc.goal_batch.v1"&&b.value("session_id","")==session_id,"wrong batch schema/session");
    need(b.size()==7&&b.contains("items")&&b["items"].is_array()&&b["items"].size()>=1&&b["items"].size()<=16,"batch requires 1..16 items");
    need(b.contains("request_id")&&b["request_id"].is_string()&&std::regex_match(b["request_id"].get<std::string>(),std::regex("[A-Za-z0-9_-]{1,64}")),"invalid batch ID");
    need(b.contains("revision")&&b["revision"].is_number_integer()&&b["revision"]==1,"invalid revision");
    need(b.contains("accepted_at_unix_ms")&&b["accepted_at_unix_ms"].is_number_integer()&&b["accepted_at_unix_ms"]>0,"invalid batch timestamp");
    auto copy=b;copy.erase("goal_sha256");need(b.value("goal_sha256","")==hash(copy),"batch hash mismatch");
    for(const auto& item:b["items"]) {
        need(item.is_object()&&item.size()==6,"invalid item fields");
        for(const char* field:{"instruction","target","navigation_target","arm","pack_target","placement"})
            need(item.contains(field)&&item[field].is_string()&&!item[field].get<std::string>().empty()&&item[field].get<std::string>().size()<=8000,"invalid item value");
        need(item["arm"]=="left"||item["arm"]=="right"||item["arm"]=="both","invalid item arm");
    }
    return b;
}
std::string foreach_item_tail(const ForeachPlan& f,size_t index){return prefix(f.group_id,index)+f.body.back()["step_id"].get<std::string>();}
json expand_foreach(const json& p,const json& batch,const std::string& session_id) {
    auto f=parse_foreach(p);bool concrete=!batch.is_null();
    if(concrete)validate_foreach_batch(batch,session_id);
    size_t count=concrete?batch["items"].size():1;
    json out=p;out["steps"]=f.backgrounds;
    std::string previous;
    for(size_t i=0;i<count;++i) {
        json goal;
        if(concrete) {
            goal=batch["items"][i];
            goal["schema_version"]="fc.item_goal.v1";goal["session_id"]=session_id;
            goal["request_id"]=batch["request_id"].get<std::string>()+"-"+std::to_string(i);
            goal["revision"]=1;goal["accepted_at_unix_ms"]=batch["accepted_at_unix_ms"];
            goal["batch_id"]=batch["request_id"];goal["group_id"]=f.group_id;goal["item_index"]=i;
            goal["goal_sha256"]=hash(goal);
        }
        for(auto child:f.body) {
            std::string local=child["step_id"];
            child["step_id"]=prefix(f.group_id,i)+local;
            if(previous.empty()) {
                auto deps=json::array();for(const auto& source:f.backgrounds)deps.push_back(source["step_id"]);
                child["waits"]={{"start",{{"and",deps}}}};
            }else child["waits"]={{"start",previous}};
            child["timeout_ms"]=child.value("timeout_ms",30000);
            if(concrete)child["params"]["__foreach_goal"]=goal;
            previous=child["step_id"];out["steps"].push_back(child);
        }
    }
    for(auto s:f.suffix) {
        s["waits"]={{"start",previous}};previous=s["step_id"];
        s["timeout_ms"]=s.value("timeout_ms",30000);
        out["steps"].push_back(s);
    }
    return out;
}
}
