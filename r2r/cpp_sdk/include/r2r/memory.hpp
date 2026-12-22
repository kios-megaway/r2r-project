#pragma once
#include <nlohmann/json.hpp>
#include <functional>
#include <string>
#include <stdexcept>

namespace r2r {
class MemoryError : public std::runtime_error {
public:
    const std::string code;
    MemoryError(std::string code,const std::string& message)
        : std::runtime_error(message),code(std::move(code)) {}
};

class Memory {
public:
    using Json=nlohmann::json;
    using Request=std::function<Json(const Json&)>;
    Memory(Request request,std::string name_space,std::string key="default")
        : request_(std::move(request)),namespace_(std::move(name_space)),key_(std::move(key)) {}
    Json open(const Json& limits=Json::object()) const {return call("open",limits);}
    Json snapshot() const {return call("read");}
    Json append(const Json& messages,const Json& expected,const std::string& request_id,const Json& metadata=Json::object()) const {
        return write("append",expected,request_id,{{"messages",messages},{"metadata",metadata}});
    }
    Json replace(const Json& messages,const Json& expected,const std::string& request_id,const Json& metadata=Json::object()) const {
        return write("replace",expected,request_id,{{"messages",messages},{"metadata",metadata}});
    }
    Json clear(const Json& expected,const std::string& request_id) const {return write("clear",expected,request_id);}
    Json erase(const Json& expected) const {return call("delete",{{"memory_id",expected.at("memory_id")},{"expected_revision",expected.at("revision")}});}
    static Json messages(const Json& snapshot,size_t max_bytes=131072) {
        Json result=Json::array();
        const auto& turns=snapshot.at("turns");
        for(auto it=turns.rbegin();it!=turns.rend();++it) {
            auto candidate=it->at("messages");for(const auto& message:result)candidate.push_back(message);
            if(candidate.dump().size()>max_bytes) {
                if(result.empty())throw std::runtime_error("latest memory turn exceeds context budget; compact explicitly");
                break;
            }
            result=std::move(candidate);
        }
        if(result.dump().size()>max_bytes)throw std::runtime_error("memory context budget too small");
        return result;
    }
private:
    Json call(const std::string& action,Json args=Json::object()) const {
        args["action"]=action;args["namespace"]=namespace_;args["key"]=key_;return request_(args);
    }
    Json write(const std::string& action,const Json& expected,const std::string& request_id,Json args=Json::object()) const {
        args["memory_id"]=expected.at("memory_id");args["expected_revision"]=expected.at("revision");args["request_id"]=request_id;return call(action,std::move(args));
    }
    Request request_;
    std::string namespace_,key_;
};
}
