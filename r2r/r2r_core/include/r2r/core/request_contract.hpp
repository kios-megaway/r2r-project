#pragma once
#include <nlohmann/json.hpp>
#include <cmath>
#include <set>
#include <map>
#include <regex>
#include <stdexcept>
#include <string>
#include <array>
#include <limits>

// Synchronous call inputs. Kept in sync with python_runtime/r2r/request_contract.py.
namespace r2r::core {
inline void contract_need(bool ok, const std::string& path, const std::string& message) {
    if (!ok) throw std::invalid_argument(path + ": " + message);
}
struct ContractPattern {
    std::array<bool,128> chars{};
    size_t low=0, high=std::numeric_limits<size_t>::max();
};
inline ContractPattern parse_contract_pattern(const std::string& pattern, const std::string& path) {
    contract_need(pattern.size()<=256,path,"pattern must be an anchored ASCII character class");
    contract_need(pattern.size()>=6 && pattern.substr(0,2)=="^[" && pattern.back()=='$',path,"pattern supports an anchored ASCII character class only");
    const auto close=pattern.find(']',2);
    contract_need(close!=std::string::npos && close>2 && close+2<pattern.size(),path,"invalid ASCII pattern class");
    const auto body=pattern.substr(2,close-2), repeat=pattern.substr(close+1,pattern.size()-close-2);
    static const std::regex repetition(R"(\+|\*|\?|\{[0-9]+(,[0-9]*)?\})");
    contract_need(std::regex_match(repeat,repetition),path,"pattern supports +, *, ?, or {min,max} repetition only");
    ContractPattern out;
    auto allowed=[](unsigned char c){return c>=32 && c<127 && c!='^' && c!='[' && c!=']' && c!='\\';};
    for(size_t i=0;i<body.size();) {
        unsigned char first=body[i];
        contract_need(allowed(first),path,"invalid ASCII pattern class");
        if(i+2<body.size() && body[i+1]=='-') {
            unsigned char last=body[i+2];
            contract_need(allowed(last) && first<=last,path,"invalid ASCII pattern range");
            for(unsigned int c=first;c<=last;++c)out.chars[c]=true;
            i+=3;
        } else {out.chars[first]=true;++i;}
    }
    if(repeat=="+")out.low=1;
    else if(repeat=="?")out.high=1;
    else if(repeat!="*") {
        auto bounds=repeat.substr(1,repeat.size()-2);auto comma=bounds.find(',');
        auto low=bounds.substr(0,comma),high=comma==std::string::npos?low:bounds.substr(comma+1);
        contract_need(low.size()<=9 && high.size()<=9,path,"pattern repetition exceeds supported bound");
        out.low=std::stoull(low);if(!high.empty())out.high=std::stoull(high);
        contract_need(out.low<=out.high,path,"pattern repetition bounds are reversed");
    }
    return out;
}
inline size_t contract_string_length(const std::string& text) {
    size_t length=0;for(unsigned char c:text)if((c&0xc0)!=0x80)++length;return length;
}
inline nlohmann::json normalize_request_value(const nlohmann::json& value,
        const nlohmann::json& schema, const std::string& path="request", bool bindings=false, bool defaults=true) {
    using Json=nlohmann::json;
    if (bindings && value.is_object() &&
        ((value.contains("from") && value["from"].is_string()) ||
         (value.contains("$ref") && value["$ref"].is_string()))) {
        if (value.contains("default")) normalize_request_value(value["default"],schema,path+".default");
        return value;
    }
    const auto type=schema.value("type",std::string("any"));
    const bool valid=type=="any" || (type=="object" && value.is_object()) ||
        (type=="array" && value.is_array()) || (type=="string" && value.is_string()) ||
        (type=="integer" && value.is_number_integer()) ||
        (type=="number" && value.is_number() && std::isfinite(value.get<double>())) ||
        (type=="boolean" && value.is_boolean()) || (type=="null" && value.is_null());
    contract_need(valid,path,"type mismatch: "+type);
    if (schema.contains("enum")) {
        bool found=false;for(const auto& item:schema["enum"])if(item==value)found=true;
        contract_need(found,path,"outside enum");
    }
    if(value.is_number()) {
        for(const auto* key:{"minimum","maximum","exclusiveMinimum","exclusiveMaximum"})if(schema.contains(key)) {
            const long double number=value.is_number_float()?static_cast<long double>(value.get<double>()):
                value.is_number_unsigned()?static_cast<long double>(value.get<uint64_t>()):static_cast<long double>(value.get<int64_t>());
            const auto& bound=schema[key];
            const long double limit=bound.is_number_float()?static_cast<long double>(bound.get<double>()):
                bound.is_number_unsigned()?static_cast<long double>(bound.get<uint64_t>()):static_cast<long double>(bound.get<int64_t>());
            std::string k=key;
            contract_need(k=="minimum"?number>=limit:k=="maximum"?number<=limit:k=="exclusiveMinimum"?number>limit:number<limit,path,"violates "+k);
        }
    }
    if(value.is_string() || value.is_array()) {
        const auto length=value.is_string()?contract_string_length(value.get_ref<const std::string&>()):value.size();
        const auto low=value.is_string()?"minLength":"minItems", high=value.is_string()?"maxLength":"maxItems";
        contract_need(!schema.contains(low) || length>=schema[low].get<size_t>(),path,"length outside declared bounds");
        contract_need(!schema.contains(high) || length<=schema[high].get<size_t>(),path,"length outside declared bounds");
        if(value.is_string() && schema.contains("pattern")) {
            const auto pattern=parse_contract_pattern(schema["pattern"].get<std::string>(),path);
            const auto& text=value.get_ref<const std::string&>();
            bool matches=text.size()>=pattern.low && text.size()<=pattern.high;
            for(unsigned char c:text)if(c>=128 || !pattern.chars[c]){matches=false;break;}
            contract_need(matches,path,"pattern mismatch");
        }
    }
    auto result=value;
    if(result.is_object()) {
        const auto properties=schema.value("properties",Json::object());
        for(const auto& item:properties.items())
            if(defaults && !result.contains(item.key()) && item.value().contains("default"))result[item.key()]=item.value()["default"];
        for(const auto& name:schema.value("required",Json::array()))
            contract_need(result.contains(name.get<std::string>()),path+"."+name.get<std::string>(),"missing required field");
        for(auto& item:result.items()) {
            if(properties.contains(item.key()))item.value()=normalize_request_value(item.value(),properties[item.key()],path+"."+item.key(),bindings,defaults);
            else contract_need(schema.value("additionalProperties",true),path+"."+item.key(),"unknown field");
        }
    }
    if(result.is_array() && schema.contains("items"))for(size_t i=0;i<result.size();++i)
        result[i]=normalize_request_value(result[i],schema["items"],path+"["+std::to_string(i)+"]",bindings,defaults);
    return result;
}
inline void validate_request_schema(const nlohmann::json& schema,
        const std::string& path="request_schema",int depth=0) {
    using Json=nlohmann::json;
    contract_need(depth<32 && schema.is_object(),path,"schema must be an object with depth < 32");
    static const std::set<std::string> keywords={"type","properties","required","items","enum","additionalProperties","title","description","default","minimum","maximum","exclusiveMinimum","exclusiveMaximum","minLength","maxLength","minItems","maxItems","pattern"};
    static const std::set<std::string> types={"any","object","array","string","integer","number","boolean","null"};
    for(const auto& item:schema.items())contract_need(keywords.count(item.key()),path,"unsupported schema keyword "+item.key());
    if(schema.contains("type"))contract_need(schema["type"].is_string() && types.count(schema["type"].get<std::string>()),path,"unsupported schema type");
    for(const auto* key:{"title","description"})if(schema.contains(key))contract_need(schema[key].is_string(),path,std::string(key)+" must be a string");
    const auto properties=schema.value("properties",Json::object());
    contract_need(properties.is_object(),path,"properties must be an object");
    for(const auto& item:properties.items())validate_request_schema(item.value(),path+".properties."+item.key(),depth+1);
    const auto required=schema.value("required",Json::array());
    contract_need(required.is_array(),path,"required must be an array");
    std::set<std::string> seen;
    for(const auto& name:required) {
        contract_need(name.is_string(),path,"required entries must be strings");
        const auto key=name.get<std::string>();
        contract_need(seen.insert(key).second,path,"duplicate required field");
        contract_need(properties.contains(key),path,"required field "+key+" must be declared in properties");
    }
    if(schema.contains("enum"))contract_need(schema["enum"].is_array() && !schema["enum"].empty(),path,"enum must be a nonempty array");
    if(schema.contains("additionalProperties"))contract_need(schema["additionalProperties"].is_boolean(),path,"additionalProperties must be boolean");
    if(schema.contains("items"))validate_request_schema(schema["items"],path+".items",depth+1);
    for(const auto* key:{"minimum","maximum","exclusiveMinimum","exclusiveMaximum"})if(schema.contains(key)) {
        contract_need(schema.value("type",std::string())=="integer" || schema.value("type",std::string())=="number",path,std::string(key)+" requires integer or number type");
        contract_need(schema[key].is_number() && std::isfinite(schema[key].get<double>()),path,std::string(key)+" must be finite numeric");
    }
    for(const auto* key:{"minLength","maxLength","minItems","maxItems"})if(schema.contains(key)) {
        contract_need(schema.value("type",std::string())==(std::string(key).find("Length")!=std::string::npos?"string":"array"),path,std::string(key)+" requires matching type");
        contract_need(schema[key].is_number_integer() && schema[key]>=0 && schema[key]<=2147483647,path,std::string(key)+" must be a nonnegative 32-bit integer");
    }
    for(const auto& keys:std::vector<std::pair<std::string,std::string>>{{"minimum","maximum"},{"minLength","maxLength"},{"minItems","maxItems"}})
        if(schema.contains(keys.first) && schema.contains(keys.second))contract_need(schema[keys.first]<=schema[keys.second],path,keys.first+" exceeds "+keys.second);
    if(schema.contains("pattern")) {
        contract_need(schema.value("type",std::string())=="string",path,"pattern requires string type");
        contract_need(schema["pattern"].is_string(),path,"pattern must be an anchored ASCII character class");
        parse_contract_pattern(schema["pattern"].get<std::string>(),path);
    }
    if(schema.contains("default"))normalize_request_value(schema["default"],schema,path+".default");
}
// The same named synchronous output contract is used by Python leaves and graphs.
inline nlohmann::json result_channel_schema(const nlohmann::json& channels) {
    using Json=nlohmann::json;
    contract_need(channels.is_array(),"result_channels","must be an array");
    Json schema={{"type","object"},{"properties",Json::object()},{"required",Json::array()},{"additionalProperties",false}};
    const std::map<std::string,std::string> types={{"any","any"},{"string","string"},{"int","integer"},{"integer","integer"},{"float","number"},{"number","number"},{"bool","boolean"},{"boolean","boolean"},{"array","array"},{"list","array"},{"object","object"},{"dict","object"},{"null","null"}};
    for(const auto& channel:channels) {
        contract_need(channel.is_object(),"result_channels","entries must be objects");
        contract_need(channel.contains("name") && channel["name"].is_string(),"result_channels","name must be a string");
        auto name=channel["name"].get<std::string>();
        contract_need(std::regex_match(name,std::regex("[A-Za-z_][A-Za-z0-9_]*")),"result_channels","invalid channel name");
        contract_need(!schema["properties"].contains(name),"result_channels","duplicate channel "+name);
        contract_need(!channel.contains("type") || channel["type"].is_string(),"result_channels","type must be a string");
        const auto type=channel.value("type",std::string("any"));
        contract_need(types.count(type),"result_channels","unsupported channel type "+type);
        contract_need(!channel.contains("required") || channel["required"].is_boolean(),"result_channels","required must be boolean");
        contract_need(!channel.contains("summary") || channel["summary"].is_string(),"result_channels","summary must be a string");
        if(channel.contains("schema")) {
            validate_request_schema(channel["schema"],"result_channels."+name+".schema");
            contract_need(type=="any" || channel["schema"].value("type",std::string("any"))==types.at(type),"result_channels."+name,"schema type conflicts with channel type");
            schema["properties"][name]=channel["schema"];
        } else schema["properties"][name]={{"type",types.at(type)}};
        if(channel.value("required",true))schema["required"].push_back(name);
    }
    return schema;
}
inline void validate_flow_contract(const nlohmann::json& definition) {
    if(definition.contains("request_schema")) {
        validate_request_schema(definition["request_schema"]);
        contract_need(definition["request_schema"].value("type",std::string())=="object","request_schema","type must be object");
        const auto properties=definition["request_schema"].value("properties",nlohmann::json::object());
        for(const auto& item:properties.items()) {
            const auto& name=item.key();
            contract_need(std::regex_match(name,std::regex("[A-Za-z_][A-Za-z0-9_]*")) && name.rfind("__",0)!=0 && name!="channel" && name!="profile","request_schema.properties."+name,"must be a public ASCII identifier");
        }
    }
    if(definition.contains("result_channels")) {
        const auto schema=result_channel_schema(definition["result_channels"]);
        contract_need(definition.contains("result") && definition["result"].is_object(),"result","named mapping required with result_channels");
        // Bindings defer value validation, but missing/extra channel names are checked now.
        normalize_request_value(definition["result"],schema,"result",true);
    }
}
inline void validate_flow_result(const nlohmann::json& definition,const nlohmann::json& result) {
    if(definition.contains("result_channels"))normalize_request_value(result,result_channel_schema(definition["result_channels"]),"result",false,false);
}
} // namespace r2r::core
