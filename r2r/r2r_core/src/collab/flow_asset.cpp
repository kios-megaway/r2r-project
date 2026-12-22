#include "r2r/collab/flow_asset.hpp"
#include "r2r/collab/task_goal.hpp"
#include "r2r/transport/stream_sha256.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <regex>
#include <set>
#include <stdexcept>

namespace r2r::collab {
namespace {
using json = nlohmann::json;
constexpr size_t kBytes = 1024 * 1024, kDepth = 48, kNodes = 20000;
constexpr int64_t kInteger = 9007199254740991LL;
void require(bool ok, const char* message) { if (!ok) throw std::invalid_argument(message); }
bool id(const json& j) {
    return j.is_string() && std::regex_match(j.get<std::string>(), std::regex("[A-Za-z0-9_-]{1,128}"));
}
struct Encoder {
    std::string out; size_t nodes = 0;
    void put(const std::string& raw) { require(raw.size() <= kBytes && out.size() <= kBytes-raw.size(), "Flow canonical payload exceeds 1 MiB"); out += raw; }
    void visit(const json& j, size_t depth = 0) {
        require(++nodes <= kNodes && depth <= kDepth, "Flow structure exceeds limits");
        if (j.is_null()) put("n;");
        else if (j.is_boolean()) put(j.get<bool>() ? "b1;" : "b0;");
        else if (j.is_number_unsigned()) {
            const auto v = j.get<uint64_t>(); require(v <= static_cast<uint64_t>(kInteger), "Flow integer outside safe range");
            put("i"+std::to_string(v)+";");
        } else if (j.is_number_integer()) {
            const auto v = j.get<int64_t>(); require(v >= -kInteger && v <= kInteger, "Flow integer outside safe range");
            put("i"+std::to_string(v)+";");
        } else if (j.is_number_float()) {
            static_assert(sizeof(double)==8 && std::numeric_limits<double>::is_iec559, "Flow requires IEEE754 binary64");
            double d=j.get<double>(); require(std::isfinite(d), "Flow nonfinite number");
            uint64_t bits; std::memcpy(&bits,&d,8); std::string hex(16,'0');
            for (int i=15;i>=0;--i) { hex[i]="0123456789abcdef"[bits & 15];bits >>= 4; }
            put("f"+hex+";");
        } else if (j.is_string()) {
            const auto& s=j.get_ref<const std::string&>();
            (void)j.dump(); // Reject malformed UTF-8 rather than hashing ambiguous bytes.
            put("s"+std::to_string(s.size())+":");put(s);
        } else if (j.is_array()) {
            put("a"+std::to_string(j.size())+":");for(const auto& v:j)visit(v,depth+1);
        } else if (j.is_object()) {
            put("o"+std::to_string(j.size())+":");
            // nlohmann's ordered map uses UTF-8 byte lexicographic key order.
            for(auto it=j.begin();it!=j.end();++it) {visit(it.key(),depth+1);visit(it.value(),depth+1);}
        } else throw std::invalid_argument("Flow contains non-JSON type");
    }
};
void no_secrets(const json& j) {
    static const std::set<std::string> banned={"api_key","apikey","password","passwd","token","access_token","refresh_token","authorization","secret","cluster_secret","__token"};
    if(j.is_object())for(auto it=j.begin();it!=j.end();++it) {
        auto key=it.key();std::transform(key.begin(),key.end(),key.begin(),[](unsigned char c){return c=='-'?'_':std::tolower(c);});
        require(!banned.count(key) && it.key().rfind("__",0)!=0,"credentials/internal fields forbidden in Flow assets");no_secrets(it.value());
    }
    else if(j.is_array())for(const auto& v:j)no_secrets(v);
    else if(j.is_string()) {
        const auto s=j.get<std::string>();
        require(!std::regex_search(s,std::regex("https?://[^/\\s]*@",std::regex::icase)) &&
                !std::regex_search(s,std::regex("[?&](api_key|token|access_token|password)=",std::regex::icase)),"credential URL forbidden");
    }
}
json clean(json p) {
    require(p.is_object(),"Flow plan must be an object");
    if(p.contains("metadata")) {
        auto& m=p["metadata"];require(m.is_object(),"Flow metadata must be object");
        m.erase("flow_ref");m.erase("flow_lock");m.erase("context_id");
        if(m.empty())p.erase("metadata");
    }
    return p;
}
std::set<std::string> actions(const json& p) {
    if(p.contains("operations")) (void)expand_task_operations(p);
    require(p.is_object() && p.contains("steps") && p["steps"].is_array() && !p["steps"].empty() && p["steps"].size()<=128,"Flow v1 requires 1..128 steps");
    require((!p.contains("roles") || p["roles"].empty()) && p.value("reinject",json(false))==false,"Flow v1 does not lock roles/reinject");
    std::set<std::string> ids, names;
    for(const auto& s:p["steps"]) {
        require(s.is_object() && id(s.value("step_id",json())) && ids.insert(s["step_id"].get<std::string>()).second,"invalid/duplicate Flow step ID");
        for(const auto* k:{"foreach","loop","race","task","role"})require(!s.contains(k),"unsupported Flow control structure");
        require(s.contains("action") && s["action"].is_string() && !s["action"].get<std::string>().empty(),"Flow needs explicit primitive action");
        names.insert(s["action"].get<std::string>());
        if(s.contains("milestone")) {
            require(s["milestone"].is_object(),"invalid Flow milestone");
            if(s["milestone"].value("enabled",true))names.insert("R2R.VLM.Milestone");
        }
    }
    if(p.contains("operations")) names.insert("R2R.Core.TaskService");
    return names;
}
json freeze(const json& p,const json& caps) {
    auto out=clean(p); const auto names=actions(out);
    require(caps.is_object() && caps.size()==names.size(),"Flow capability closure mismatch");
    no_secrets(out);no_secrets(caps);
    for(const auto& a:names)require(caps.contains(a),"Flow capability missing");
    std::set<std::string> members;
    if(out.contains("operations")) {
        auto& config=out["operations"];
        for(auto& item:config["steps"]) {
            if(item.is_string()) item=json{{"step_id",item}};
            for(auto it=item.begin();it!=item.end();++it) members.insert(it.value().get<std::string>());
        }
        for(const auto* k:{"ready_timeout_ms","operation_timeout_ms"})
            if(!config.contains(k)) config[k]=30000;
    }
    for(auto& s:out["steps"]) {
        auto params=s.value("params",json::object());require(params.is_object(),"Flow params must be object");
        for(const auto& a:caps.at(s["action"].get<std::string>()).at("args")) {
            require(a.is_object() && a.contains("name") && a["name"].is_string(),"invalid Flow argument");
            const auto name=a["name"].get<std::string>();
            if(name=="channel" && members.count(s["step_id"].get<std::string>())) continue;
            if(!params.contains(name) && a.contains("default"))params[name]=a["default"];
        }
        if(params.empty())s.erase("params");else s["params"]=params;
    }
    no_secrets(out);
    return out;
}
}
std::string flow_canonical_bytes(const json& value) { Encoder e;e.visit(value);return e.out; }
std::string flow_digest(const json& value) {
    auto bytes=flow_canonical_bytes(value);r2r::transport::StreamSha256 sha;
    require(sha.valid(),"Flow hash unavailable");sha.update(bytes.data(),bytes.size());
    auto digest=sha.finalize();require(digest.size()==64,"Flow hash failure");return digest;
}
json flow_contract(const json& s) {
    require(s.is_object() && s.value("spec_declared",json())==true && s.contains("id") && s["id"].is_string() && !s["id"].get<std::string>().empty(),"Flow requires declared capability");
    json c=json::object();
    for(const auto* k:{"id","args","request_schema","result_channels","inputs","outputs","resident","supports_service","environment","operation_protocol","node_requirements","compatible","scheduling","spec_declared"})if(s.contains(k))c[k]=s[k];
    for(const auto* k:{"args","inputs","outputs"}) {if(!c.contains(k))c[k]=json::array();require(c[k].is_array(),"invalid Flow capability ports/args");}
    for (const auto& arg : c["args"]) {
        if (arg.is_object() && arg.contains("name") && arg["name"].is_string() && arg.contains("default")) {
            // Reuse exactly the credential key validator; no second vocabulary.
            no_secrets(json{{arg["name"].get<std::string>(), arg["default"]}});
        }
    }
    if(!c.contains("resident"))c["resident"]=false;
    for(const auto* k:{"environment","operation_protocol","node_requirements","compatible"})if(c.contains(k) && c[k].empty())c.erase(k);
    return c;
}
json verify_flow_plan(const json& plan,const FlowSpecLookup& lookup,const json& runtime_params) {
    if(!plan.is_object() || !plan.contains("metadata") || !plan["metadata"].is_object())return nullptr;
    const auto& meta=plan["metadata"];
    if(!meta.contains("flow_ref") && !meta.contains("flow_lock"))return nullptr;
    require(meta.contains("flow_ref") && meta.contains("flow_lock"),"Flow reference requires its content lock");
    require(runtime_params.empty(),"locked Flow forbids runtime parameter overrides; create a new revision");
    flow_canonical_bytes(plan);
    const auto& lock=meta["flow_lock"];
    require(lock.is_object(),"Flow lock must be object");
    const bool operations=lock.value("compiler_contract","")=="r2r.task-operations.v1";
    std::set<std::string> fields={"schema_version","canonicalization","compiler_contract","flow_id","revision","plan","capabilities"};
    if(operations) fields.insert("expanded_digest");
    require(lock.size()==fields.size(),"invalid Flow lock fields");
    for(const auto& field:fields) require(lock.contains(field),"missing Flow lock field");
    require(lock.value("schema_version","")=="r2r.flow-lock.v1" &&
            lock.value("canonicalization","")=="r2r.typed-json.v1" &&
            (operations || lock.value("compiler_contract","")=="r2r.flow-plan.v1"), "invalid Flow lock schema");
    require(lock.at("plan").is_object() && lock.at("plan").contains("operations")==operations,"Flow compiler contract does not match task");
    require(id(lock.at("flow_id")) && lock.at("revision").is_string() && std::regex_match(lock.at("revision").get<std::string>(),std::regex("[0-9a-f]{64}")),"invalid Flow identity");
    auto payload=lock;payload.erase("revision");
    require(flow_digest(payload)==lock["revision"],"Flow lock digest mismatch");
    const auto& caps=lock.at("capabilities");require(caps.is_object(),"Flow capability map required");
    for(auto it=caps.begin();it!=caps.end();++it) {
        require(it.value().at("id")==it.key() && flow_digest(flow_contract(it.value()))==flow_digest(it.value()),"invalid locked capability contract");
        require(lookup && flow_digest(flow_contract(lookup(it.key())))==flow_digest(it.value()),"live capability contract differs from Flow lock");
    }
    require(flow_digest(freeze(lock.at("plan"),caps))==flow_digest(lock.at("plan")),"Flow defaults not frozen");
    if(operations) require(flow_digest(expand_task_operations(lock.at("plan")))==lock.at("expanded_digest"),"Flow operations expansion mismatch");
    require(flow_digest(clean(plan))==flow_digest(lock.at("plan")),"submitted plan differs from locked Flow");
    json ref={{"id",lock["flow_id"]},{"revision",lock["revision"]},{"canonicalization",lock["canonicalization"]}};
    require(meta["flow_ref"]==ref,"Flow reference mismatch");
    return ref;
}
}
