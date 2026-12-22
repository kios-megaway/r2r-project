#include <r2r/core/native_message_codec.hpp>
#include <r2r/core/msg_types.hpp>
#include <r2r/detail/topic_value.hpp>
#include <algorithm>
#include <cmath>
#include <codecvt>
#include <cstring>
#include <limits>
#include <locale>
#include <openssl/evp.h>
#include <stdexcept>
#include <regex>
#include <set>
#include <unordered_map>
#include <array>
#include <memory>
#include <r2r/transport/stream_sha256.hpp>
namespace r2r::core {
namespace {
using Json=nlohmann::json;
std::string normalize(const std::string& type) {return type.empty()?"":normalize_type_name(type).full;}
uint8_t hash_byte(const std::string& hash,size_t i) {
    const auto hex=[](char c)->uint8_t {return c<='9'?c-'0':c-'a'+10;};
    return uint8_t((hex(hash[i*2])<<4)|hex(hash[i*2+1]));
}
struct NativeSchema {
    MsgDef definition;
    std::array<uint8_t,32> hash;
    std::vector<uint8_t> header;
};
std::shared_ptr<const NativeSchema> native_schema(const std::string& name) {
    struct Cache {uint64_t revision=uint64_t(-1);std::unordered_map<std::string,std::shared_ptr<const NativeSchema>> entries;};
    thread_local Cache cache;
    auto& registry=MsgTypeRegistry::global();
    const auto revision=registry.revision();
    if(cache.revision!=revision){cache.entries.clear();cache.revision=revision;}
    auto found=cache.entries.find(name);if(found!=cache.entries.end())return found->second;
    auto definition=registry.get(name);
    if(!definition)throw std::runtime_error("unknown CDR type: "+name);
    if(name.size()>65535)throw std::runtime_error("message type name too long");
    auto result=std::make_shared<NativeSchema>();result->definition=std::move(*definition);
    const auto hash=registry.type_hash(name).substr(7);
    result->header.resize(42,0);std::memcpy(result->header.data(),"R2RM",4);result->header[4]=1;result->header[5]=1;
    for(size_t i=0;i<32;++i)result->header[8+i]=result->hash[i]=hash_byte(hash,i);
    result->header[40]=name.size()&255;result->header[41]=name.size()>>8;
    result->header.insert(result->header.end(),name.begin(),name.end());result->header.resize((result->header.size()+7)&~size_t(7),0);
    // A reset or registration invalidates every cached schema, including its nested hash.
    if(registry.revision()!=revision)return native_schema(name);
    if(cache.entries.size()>=64)cache.entries.clear();
    cache.entries.emplace(name,result);return result;
}
bool scalar_message(const NativeSchema& schema) {
    return std::all_of(schema.definition.fields.begin(),schema.definition.fields.end(),[](const auto& field) {
        return field.type.array==MsgFieldType::Array::None && field.type.is_primitive() && field.type.base!="wstring";
    });
}
Json validate(const std::string& type,const Json& value,int depth=0);
void check_scalar(const MsgFieldType& type,const Json& value) {
    const auto& base=type.base;
    if(base=="string" || base=="wstring") {
        if(!value.is_string()) throw std::runtime_error("expected string");
        const auto& text=value.get_ref<const std::string&>();
        auto length=base=="wstring"?std::wstring_convert<std::codecvt_utf8_utf16<char16_t>,char16_t>{}.from_bytes(text).size():text.size();
        if(type.string_bound>=0 && length>static_cast<size_t>(type.string_bound)) throw std::runtime_error("message string exceeds bound");
    } else if(base=="bool") {
        if(!value.is_boolean()) throw std::runtime_error("expected boolean");
    } else if(base=="float32" || base=="float64") {
        if(!value.is_number() || !std::isfinite(value.get<double>())) throw std::runtime_error("expected finite floating point number");
        if(base=="float32" && std::abs(value.get<double>())>std::numeric_limits<float>::max()) throw std::runtime_error("float32 overflow");
    } else {
        if(!value.is_number_integer()) throw std::runtime_error("expected integer");
        bool signed_value=base.rfind("int",0)==0;
        int bits=(base=="byte" || base=="char")?8:std::stoi(base.substr(signed_value?3:4));
        if(!signed_value) {
            if(value.is_number_integer() && !value.is_number_unsigned() && value.get<int64_t>()<0) throw std::runtime_error("negative unsigned integer");
            if(bits<64 && value.get<uint64_t>()>=(uint64_t(1)<<bits)) throw std::runtime_error("unsigned integer overflow");
        } else {
            if(value.is_number_unsigned() && value.get<uint64_t>()>static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) throw std::runtime_error("signed integer overflow");
            auto n=value.get<int64_t>();
            if(bits<64 && (n<-(int64_t(1)<<(bits-1)) || n>=(int64_t(1)<<(bits-1)))) throw std::runtime_error("signed integer overflow");
        }
    }
}
Json scalar(const MsgFieldType& type,const Json& value,int depth) {
    if(!type.is_primitive()) return validate(type.base,value,depth+1);
    check_scalar(type,value);
    return value;
}
Json default_scalar(const MsgFieldType& type,int depth) {
    if(!type.is_primitive()) return validate(type.base,Json::object(),depth+1);
    if(type.base=="string" || type.base=="wstring")return "";
    if(type.base=="bool")return false;
    return 0;
}
Json validate(const std::string& type,const Json& value,int depth) {
    if(depth>64 || !value.is_object()) throw std::runtime_error("expected bounded message object for "+type);
    auto schema=native_schema(type);const auto* definition=&schema->definition;
    if(!definition) throw std::runtime_error("unknown message type: "+type);
    Json out=Json::object();
    for(const auto& field:definition->fields) {
        const auto& ft=field.type;
        if(ft.array==MsgFieldType::Array::None) out[field.name]=value.contains(field.name)?scalar(ft,value.at(field.name),depth):default_scalar(ft,depth);
        else {
            Json array=value.value(field.name,Json::array());
            // Python's R2RM JSON encoding represents byte arrays as base64.
            if(array.is_string() && (ft.base=="uint8" || ft.base=="byte" || ft.base=="char")) {
                auto text=array.get<std::string>();
                if(text.size()%4!=0)throw std::runtime_error("invalid base64 byte array");
                size_t padding=0;
                while(padding<2 && text.size()>padding && text[text.size()-padding-1]=='=')++padding;
                for(size_t i=0;i<text.size();++i) {
                    auto c=static_cast<unsigned char>(text[i]);
                    if(i>=text.size()-padding) {if(c!='=')throw std::runtime_error("invalid base64 padding");}
                    else if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='+'||c=='/'))throw std::runtime_error("invalid base64 byte array");
                }
                std::vector<unsigned char> decoded(text.size()/4*3+1);
                int size=text.empty()?0:EVP_DecodeBlock(decoded.data(),reinterpret_cast<const unsigned char*>(text.data()),text.size());
                if(size<static_cast<int>(padding))throw std::runtime_error("invalid base64 byte array");
                array=Json::array();for(int i=0;i<size-static_cast<int>(padding);++i)array.push_back(decoded[i]);
            }
            if(!value.contains(field.name) && ft.array==MsgFieldType::Array::Fixed)
                for(int i=0;i<ft.size;++i) array.push_back(default_scalar(ft,depth));
            if(!array.is_array())throw std::runtime_error("expected array: "+field.name);
            if((ft.array==MsgFieldType::Array::Fixed && array.size()!=static_cast<size_t>(ft.size)) ||
               (ft.array==MsgFieldType::Array::Bounded && array.size()>static_cast<size_t>(ft.size))) throw std::runtime_error("message array violates bound");
            for(auto& item:array) item=scalar(ft,item,depth);
            out[field.name]=std::move(array);
        }
    }
    if(out.size()<value.size())throw std::runtime_error("unknown message fields for "+type);
    for(auto& item:value.items())if(!out.contains(item.key()))throw std::runtime_error("unknown message field: "+item.key());
    return out;
}
class CdrWriter {
public:
    std::vector<uint8_t> data;
    explicit CdrWriter(std::vector<uint8_t> header) : data(std::move(header)), start_(data.size()+4) {
        data.insert(data.end(),{0,1,0,0});
    }
    CdrWriter(const std::vector<uint8_t>& header, std::vector<uint8_t> storage)
        : data(std::move(storage)), start_(header.size()+4) {
        data.clear();
        data.insert(data.end(),header.begin(),header.end());
        data.insert(data.end(),{0,1,0,0});
    }
    void integer(uint64_t value, size_t width) {
        while ((data.size() - start_) % width) data.push_back(0);
        for (size_t i=0; i<width; ++i) data.push_back(uint8_t(value >> (8*i)));
    }
    void message(const std::string& type, const Json& value, int depth=0) {
        if(depth>64 || !value.is_object()) throw std::runtime_error("expected bounded message object for "+type);
        auto schema=native_schema(type);const auto* definition=&schema->definition;
        if (!definition) throw std::runtime_error("unknown CDR type: " + type);
        // Borrow scalar fields. Array normalization retains base64 and default handling.
        const bool arrays=std::any_of(definition->fields.begin(),definition->fields.end(),[](const auto& f) {
            return f.type.array!=MsgFieldType::Array::None;
        });
        if(arrays) { checked_message(type,validate(type,value,depth));return; }
        for(const auto& item:value.items())
            if(std::none_of(definition->fields.begin(),definition->fields.end(),[&](const auto& f){return f.name==item.key();}))
                throw std::runtime_error("unknown message field: "+item.key());
        if(definition->fields.empty())integer(0,1);
        for(const auto& field:definition->fields) {
            auto it=value.find(field.name);
            if(it==value.end()) scalar(field.type,default_scalar(field.type,depth),depth);
            else {if(field.type.is_primitive())check_scalar(field.type,*it);scalar(field.type,*it,depth);}
        }
    }
    void message(const std::string& type, const NativeSchema& schema, const r2r_value_v1* value) {
        if(!scalar_message(schema)) {message(type,r2r::detail::decode_topic_value(value));return;}
        if(!value || value->kind!=R2R_VALUE_OBJECT || value->size>schema.definition.fields.size() || (value->size && !value->data))
            throw std::runtime_error("expected bounded message object for "+type);
        const auto* children=static_cast<const r2r_value_v1*>(value->data);
        std::string_view previous;bool ordered=true;
        for(size_t i=0;i<value->size;++i) {
            const auto& child=children[i];
            if((child.name_size && !child.name) || child.name_size>r2r::detail::topic_value_limit)throw std::runtime_error("invalid message member name");
            const std::string_view key(child.name_size?child.name:"",child.name_size);
            if(std::none_of(schema.definition.fields.begin(),schema.definition.fields.end(),[&](const auto& field){return field.name==key;}))
                throw std::runtime_error("unknown message field");
            if(i && key<=previous)ordered=false;
            previous=key;
        }
        if(!ordered) {
            std::set<std::string_view> names;
            for(size_t i=0;i<value->size;++i)
                if(!names.emplace(children[i].name_size?children[i].name:"",children[i].name_size).second)throw std::runtime_error("duplicate message member");
        }
        size_t budget=r2r::detail::topic_value_limit;
        if(schema.definition.fields.empty())integer(0,1);
        for(const auto& field:schema.definition.fields) {
            const r2r_value_v1* child=nullptr;
            for(size_t i=0;i<value->size;++i)
                if(std::string_view(children[i].name_size?children[i].name:"",children[i].name_size)==field.name){child=children+i;break;}
            if(!child){scalar(field.type,default_scalar(field.type,0));continue;}
            if(field.type.base=="string") {
                if(child->kind!=R2R_VALUE_STRING || (child->size && !child->data) || child->size>budget || child->size>=UINT32_MAX)
                    throw std::runtime_error("invalid message string");
                if(field.type.string_bound>=0 && child->size>size_t(field.type.string_bound))throw std::runtime_error("message string exceeds bound");
                const auto* text=child->size?static_cast<const char*>(child->data):"";
                r2r::detail::validate_topic_utf8(text,child->size);budget-=child->size;
                integer(child->size+1,4);
                const auto required=data.size()+child->size+1;
                if(required>data.capacity())data.reserve(std::max(required,data.capacity()*2));
                data.insert(data.end(),text,text+child->size);data.push_back(0);
            } else {
                const auto item=r2r::detail::decode_topic_value(child);check_scalar(field.type,item);scalar(field.type,item);
            }
        }
    }
private:
    size_t start_;
    void checked_message(const std::string& type,const Json& value) {
        auto schema=native_schema(type);const auto* definition=&schema->definition;
        if(definition->fields.empty())integer(0,1);
        for (const auto& field : definition->fields) {
            const auto& ft = field.type;
            const auto& item = value.at(field.name);
            if (ft.array == MsgFieldType::Array::None) scalar(ft,item);
            else {
                if (ft.array != MsgFieldType::Array::Fixed) integer(item.size(),4);
                for (const auto& element : item) scalar(ft,element);
            }
        }
    }
    void scalar(const MsgFieldType& type, const Json& value, int depth=0) {
        const auto& base = type.base;
        if (!type.is_primitive()) { message(base,value,depth+1); return; }
        if (base=="string") {
            const auto& text = value.get_ref<const std::string&>();
            integer(text.size()+1,4);
            const auto required=data.size()+text.size()+1;
            if(required>data.capacity())data.reserve(std::max(required,data.capacity()*2));
            data.insert(data.end(),text.begin(),text.end()); data.push_back(0);
        } else if (base=="wstring") {
            const auto text = std::wstring_convert<std::codecvt_utf8_utf16<char16_t>,char16_t>{}.from_bytes(value.get<std::string>());
            integer(text.size(),4);
            for (auto c:text) { data.push_back(uint8_t(c)); data.push_back(uint8_t(c>>8)); }
        } else if (base=="bool") integer(value.get<bool>()?1:0,1);
        else if (base=="float32") {
            float number=value.get<float>(); uint32_t bits; std::memcpy(&bits,&number,4); integer(bits,4);
        } else if (base=="float64") {
            double number=value.get<double>(); uint64_t bits; std::memcpy(&bits,&number,8); integer(bits,8);
        } else {
            const bool sign=base.rfind("int",0)==0;
            const size_t width=(base=="byte" || base=="char")?1:std::stoi(base.substr(sign?3:4))/8;
            integer(sign?uint64_t(value.get<int64_t>()):value.get<uint64_t>(),width);
        }
    }
};
class CdrReader {
public:
    CdrReader(std::string_view data,size_t offset):data_(data),start_(offset+4),pos_(offset+4) {
        need_at(offset,4);
        if(data[offset]!=0 || (data[offset+1]!=0 && data[offset+1]!=1)) throw std::runtime_error("unsupported CDR encapsulation");
        little_=data[offset+1]==1;
    }
    Json message(const std::string& type,int depth=0) {
        if(depth>64)throw std::runtime_error("message nesting too deep");
        auto schema=native_schema(type);const auto* def=&schema->definition;
        if(!def)throw std::runtime_error("unknown CDR type: "+type);
        Json out=Json::object();
        if(def->fields.empty()) integer(1);
        for(auto& f:def->fields) {
            auto& ft=f.type;
            if(ft.array==MsgFieldType::Array::None) out[f.name]=value(ft,depth);
            else {
                auto size=ft.array==MsgFieldType::Array::Fixed?static_cast<uint64_t>(ft.size):integer(4);
                if(size>data_.size() || (ft.array==MsgFieldType::Array::Bounded && size>static_cast<uint64_t>(ft.size)))throw std::runtime_error("invalid CDR sequence length");
                Json array=Json::array();
                for(uint64_t i=0;i<size;++i)array.push_back(value(ft,depth));
                out[f.name]=std::move(array);
            }
        }
        return out;
    }
    void receive(const NativeSchema& schema,r2r_value_receiver_v1 receiver,void* context,
                 NativeTopicStringCheck string_check) {
        std::array<r2r_value_v1,16> inline_values{};std::vector<r2r_value_v1> overflow;
        const auto& fields=schema.definition.fields;
        r2r_value_v1* values;
        if(fields.size()<=inline_values.size())values=inline_values.data();
        else {overflow.resize(fields.size());values=overflow.data();}
        size_t budget=r2r::detail::topic_value_limit;
        if(fields.empty())integer(1);
        for(size_t i=0;i<fields.size();++i) {
            const auto& field=fields[i];auto& node=values[i];node.name=field.name.data();node.name_size=field.name.size();
            if(field.type.base=="string") {
                const auto n=integer(4);
                if(field.type.string_bound>=0 && n && n-1>size_t(field.type.string_bound))throw std::runtime_error("message string exceeds bound");
                need_at(pos_,n);if(n && data_[pos_+n-1]!=0)throw std::runtime_error("unterminated CDR string");
                node.kind=R2R_VALUE_STRING;node.data=data_.data()+pos_;node.size=n?n-1:0;pos_+=n;
                if(node.size>budget)throw std::runtime_error("topic value exceeds 64 MiB");
                budget -= node.size;
                if (string_check == NativeTopicStringCheck::Decoder)
                    r2r::detail::validate_topic_utf8(static_cast<const char*>(node.data), node.size);
            } else {
                const auto item=value(field.type,0);r2r::detail::TopicValueView view(item);const auto* scalar=view.get();
                node.kind=scalar->kind;node.scalar=scalar->scalar;
            }
        }
        r2r_value_v1 root{};root.kind=R2R_VALUE_OBJECT;root.size=fields.size();root.data=values;
        if(receiver && receiver(context,&root)<0)throw std::runtime_error("topic value receiver failed");
    }
private:
    void need_at(size_t p,size_t n) {if(p>data_.size() || n>data_.size()-p)throw std::runtime_error("truncated CDR message");}
    uint64_t integer(size_t width) {
        pos_+=(width-(pos_-start_)%width)%width;need_at(pos_,width);
        uint64_t value=0; for(size_t i=0;i<width;++i)value|=uint64_t(static_cast<uint8_t>(data_[pos_+i]))<<(8*(little_?i:width-1-i));
        pos_+=width; return value;
    }
    Json value(const MsgFieldType& type,int depth) {
        auto base=type.base;
        if(!type.is_primitive())return message(base,depth+1);
        if(base=="string" || base=="wstring") {
            auto n=integer(4);
            if(base=="wstring") {
                if(type.string_bound>=0 && n>static_cast<size_t>(type.string_bound))throw std::runtime_error("message string exceeds bound");
                if(n>data_.size()/2)throw std::runtime_error("invalid wide string length");
                need_at(pos_,n*2);std::u16string text;
                for(uint64_t i=0;i<n;++i){auto a=static_cast<uint8_t>(data_[pos_++]);auto b=static_cast<uint8_t>(data_[pos_++]);text+=static_cast<char16_t>(little_?a|(b<<8):b|(a<<8));}
                return std::wstring_convert<std::codecvt_utf8_utf16<char16_t>,char16_t>{}.to_bytes(text);
            }
            if(type.string_bound>=0 && n && n-1>static_cast<size_t>(type.string_bound))throw std::runtime_error("message string exceeds bound");
            need_at(pos_,n); if(n && data_[pos_+n-1]!=0)throw std::runtime_error("unterminated CDR string");
            std::string text(data_.data()+pos_,n?n-1:0);pos_+=n;return text;
        }
        if(base=="bool") {auto n=integer(1);if(n>1)throw std::runtime_error("invalid CDR boolean");return n==1;}
        if(base=="float32") {auto n=static_cast<uint32_t>(integer(4));float value;std::memcpy(&value,&n,4);if(!std::isfinite(value))throw std::runtime_error("expected finite floating point number");return value;}
        if(base=="float64") {auto n=integer(8);double value;std::memcpy(&value,&n,8);if(!std::isfinite(value))throw std::runtime_error("expected finite floating point number");return value;}
        bool signed_value=base.rfind("int",0)==0;
        size_t width=(base=="byte" || base=="char")?1:std::stoi(base.substr(signed_value?3:4))/8;
        auto n=integer(width);
        if(!signed_value)return n;
        if(width<8 && (n&(uint64_t(1)<<(width*8-1))))n|=(~uint64_t(0))<<(width*8);
        return static_cast<int64_t>(n);
    }
    std::string_view data_;size_t start_,pos_;bool little_;
};
}
std::vector<uint8_t> encode_native_message(const std::string& type,const Json& value) {
    auto name=normalize(type);
    // Retain legacy JSON payloads while framing explicit built-in message fields.
    const bool builtin_message=value.is_object() &&
        ((name=="r2r_msgs/msg/Json" && value.contains("json")) ||
         (name=="r2r_msgs/msg/Bytes" && value.contains("data")));
    if(name.empty() || (!builtin_message && (name=="r2r_msgs/msg/Json" || name=="r2r_msgs/msg/Bytes"))) {
        auto text=value.dump();return {text.begin(),text.end()};
    }
    auto checked=validate(name,value);
    if(name.size()>65535)throw std::runtime_error("message type name too long");
    std::vector<uint8_t> frame(42,0);std::memcpy(frame.data(),"R2RM",4);frame[4]=1;frame[5]=2;
    auto hash=MsgTypeRegistry::global().type_hash(name).substr(7);
    for(size_t i=0;i<32;++i)frame[8+i]=hash_byte(hash,i);
    frame[40]=name.size()&255;frame[41]=name.size()>>8;
    frame.insert(frame.end(),name.begin(),name.end());frame.resize((frame.size()+7)&~size_t(7),0);
    auto text=checked.dump();frame.insert(frame.end(),text.begin(),text.end());return frame;
}
Json decode_native_message(const std::string& type,const std::vector<char>& bytes) {
    return decode_native_message(type,std::string_view(bytes.data(),bytes.size()));
}
Json decode_native_message(const std::string& type,std::string_view bytes) {
    auto name=normalize(type);
    if(bytes.size()<4 || std::memcmp(bytes.data(),"R2RM",4)!=0) {
        if(name=="std_msgs/msg/String")return {{"data",std::string(bytes.begin(),bytes.end())}};
        auto value=Json::parse(bytes.begin(),bytes.end());
        return name.empty() || name=="r2r_msgs/msg/Json" || name=="r2r_msgs/msg/Bytes"?value:validate(name,value);
    }
    if(bytes.size()<42 || bytes[4]!=1)throw std::runtime_error("unsupported or truncated R2RM frame; use read_raw for blob-reference frames");
    auto length=uint8_t(bytes[40])|(uint16_t(uint8_t(bytes[41]))<<8);
    auto offset=(42+static_cast<size_t>(length)+7)&~size_t(7);
    auto flags=uint8_t(bytes[6])|(uint16_t(uint8_t(bytes[7]))<<8);
    if(flags&~1)throw std::runtime_error("unsupported R2RM flags");
    if(flags&1)offset+=16;
    if(offset>bytes.size())throw std::runtime_error("truncated R2RM type header");
    std::string actual(bytes.data()+42,length);
    if(!name.empty() && name!=actual)throw std::runtime_error("unexpected R2RM type: "+actual+", expected "+name);
    auto schema=native_schema(actual);
    bool has_hash=false;for(size_t i=0;i<32;++i)has_hash|=bytes[8+i]!=0;
    if(has_hash && std::memcmp(bytes.data()+8,schema->hash.data(),32))throw std::runtime_error("R2RM schema hash mismatch");
    Json value;
    if(bytes[5]==2)value=Json::parse(bytes.begin()+offset,bytes.end());
    else if(bytes[5]==1)return CdrReader(bytes,offset).message(actual);
    else throw std::runtime_error("unsupported R2RM message encoding");
    return validate(actual,value);
}
std::vector<uint8_t> encode_native_topic_message(const std::string& type, const Json& value) {
    auto name=normalize(type);
    auto schema=native_schema(name);
    CdrWriter writer(schema->header);writer.message(name,value);
    return std::move(writer.data);
}
std::vector<uint8_t> encode_native_topic_value(const std::string& type,const r2r_value_v1* value) {
    const auto name=normalize(type);const auto schema=native_schema(name);
    CdrWriter writer(schema->header);writer.message(name,*schema,value);return std::move(writer.data);
}
void encode_native_topic_value(const std::string& type,const r2r_value_v1* value,
                               std::vector<uint8_t>& storage) {
    const auto name=normalize(type);const auto schema=native_schema(name);
    CdrWriter writer(schema->header,std::move(storage));
    try { writer.message(name,*schema,value); }
    catch (...) { storage=std::move(writer.data);throw; }
    storage=std::move(writer.data);
}
void receive_native_topic_value(const std::string& type,std::string_view bytes,const NativeBlobFetch& fetch,
                                r2r_value_receiver_v1 receiver,void* context) {
    receive_native_topic_value(type, bytes, fetch, receiver, context, NativeTopicStringCheck::Decoder);
}
void receive_native_topic_value(const std::string& type,std::string_view bytes,const NativeBlobFetch& fetch,
                                r2r_value_receiver_v1 receiver,void* context, NativeTopicStringCheck string_check) {
    if (string_check == NativeTopicStringCheck::Receiver && !receiver)
        throw std::runtime_error("UTF-8 validating receiver is required");
    if(bytes.size()>=42 && bytes.substr(0,4)=="R2RM" && bytes[4]==1 && bytes[5]==1) {
        const size_t length=uint8_t(bytes[40])|(size_t(uint8_t(bytes[41]))<<8);
        size_t offset=(42+length+7)&~size_t(7);
        const auto flags=uint8_t(bytes[6])|(uint16_t(uint8_t(bytes[7]))<<8);
        if(flags&~1)throw std::runtime_error("unsupported R2RM flags");
        if(flags&1)offset+=16;
        if(offset>bytes.size())throw std::runtime_error("truncated R2RM type header");
        const std::string actual(bytes.data()+42,length),name=normalize(type);
        if(!name.empty() && name!=actual)throw std::runtime_error("unexpected R2RM type: "+actual+", expected "+name);
        const auto schema=native_schema(actual);
        bool has_hash=false;for(size_t i=0;i<32;++i)has_hash|=bytes[8+i]!=0;
        if(has_hash && std::memcmp(bytes.data()+8,schema->hash.data(),32))throw std::runtime_error("R2RM schema hash mismatch");
        if(scalar_message(*schema)){CdrReader(bytes,offset).receive(*schema,receiver,context,string_check);return;}
    }
    const auto value=decode_native_topic_message(type,bytes,fetch);r2r::detail::TopicValueView view(value);
    if(receiver && receiver(context,view.get())<0)throw std::runtime_error("topic value receiver failed");
}
Json decode_native_topic_message(const std::string& type, const std::vector<char>& bytes, const NativeBlobFetch& fetch) {
    return decode_native_topic_message(type,std::string_view(bytes.data(),bytes.size()),fetch);
}
Json decode_native_topic_message(const std::string& type, std::string_view bytes, const NativeBlobFetch& fetch) {
    if (bytes.size()<42 || std::memcmp(bytes.data(),"R2RM",4)!=0 || bytes[4]!=2)
        return decode_native_message(type,bytes);
    auto u16=[&](size_t pos) -> size_t {
        if(pos>bytes.size() || bytes.size()-pos<2) throw std::runtime_error("truncated blob reference");
        return uint8_t(bytes[pos])|(size_t(uint8_t(bytes[pos+1]))<<8);
    };
    const auto flags=u16(6);
    if (!(flags&2) || flags&~3) throw std::runtime_error("unsupported topic frame flags");
    size_t header=(42+u16(40)+7)&~size_t(7), pos=header+((flags&1)?16:0);
    struct Ref {std::string path,key,sha;size_t size;};
    std::vector<Ref> refs; std::set<std::string> paths;
    auto count=u16(pos); pos+=2;
    if(count>64) throw std::runtime_error("too many blob references");
    auto text=[&]() {
        auto length=u16(pos); pos+=2;
        if(pos>bytes.size() || length>bytes.size()-pos) throw std::runtime_error("truncated blob text");
        std::string value(bytes.data()+pos,length); pos+=length; return value;
    };
    size_t total=0;
    for(size_t i=0;i<count;++i) {
        Ref ref; ref.path=text();
        if(ref.path.size()>256 || !paths.insert(ref.path).second) throw std::runtime_error("invalid blob field path");
        if(pos>bytes.size() || bytes.size()-pos<40) throw std::runtime_error("truncated blob metadata");
        uint64_t size=0; for(size_t j=0;j<8;++j)size|=uint64_t(uint8_t(bytes[pos++]))<<(j*8);
        if(size>64*1024*1024 || total+size>64*1024*1024) throw std::runtime_error("topic blob budget exceeded");
        ref.size=size;total+=size;
        static const char hex[]="0123456789abcdef";
        for(size_t j=0;j<32;++j){auto c=uint8_t(bytes[pos++]);ref.sha+=hex[c>>4];ref.sha+=hex[c&15];}
        ref.key=text();
        if(ref.key.size()>1024 || ref.key.rfind("r2r/wblob/",0)!=0 || ref.key.find_first_of("*?#$")!=std::string::npos)
            throw std::runtime_error("invalid blob key");
        refs.push_back(std::move(ref));
    }
    pos=(pos+7)&~size_t(7);
    if(pos>bytes.size() || header>bytes.size()) throw std::runtime_error("truncated blob frame");
    std::vector<char> inline_frame(bytes.begin(),bytes.begin()+header+((flags&1)?16:0));
    inline_frame[4]=1;inline_frame[6]=flags&1;
    inline_frame.insert(inline_frame.end(),bytes.begin()+pos,bytes.end());
    auto message=decode_native_message(type,inline_frame);
    const std::string actual(bytes.data()+42,u16(40));
    static const std::regex segment("([A-Za-z_][A-Za-z0-9_]*)(?:\\[([0-9]+)\\])?");
    for(const auto& ref:refs) {
        Json* owner=&message; std::string schema=actual; size_t begin=0;
        while(true) {
            auto end=ref.path.find('.',begin); const auto part=ref.path.substr(begin,end==std::string::npos?end:end-begin);
            std::smatch match;
            if(!std::regex_match(part,match,segment)) throw std::runtime_error("invalid blob field path");
            auto definition=MsgTypeRegistry::global().get(schema);
            if(!definition) throw std::runtime_error("unknown blob owner type");
            auto field=std::find_if(definition->fields.begin(),definition->fields.end(),[&](const auto& f){return f.name==match[1].str();});
            if(field==definition->fields.end()) throw std::runtime_error("unknown blob field");
            owner=&owner->at(field->name);
            if(end==std::string::npos) {
                if(match[2].matched || (field->type.base!="uint8" && field->type.base!="byte" && field->type.base!="char") ||
                   (field->type.array!=MsgFieldType::Array::Unbounded && field->type.array!=MsgFieldType::Array::Bounded) ||
                   !owner->empty()) throw std::runtime_error("blob reference must target an empty byte sequence");
                if(field->type.array==MsgFieldType::Array::Bounded && ref.size>static_cast<size_t>(field->type.size))
                    throw std::runtime_error("topic blob exceeds sequence bound");
                std::string payload;
                if(!fetch || !fetch(ref.key,payload)) throw std::runtime_error("topic blob unavailable");
                r2r::transport::StreamSha256 hash;hash.update(payload.data(),payload.size());
                if(payload.size()!=ref.size || hash.finalize()!=ref.sha) throw std::runtime_error("topic blob checksum mismatch");
                *owner=Json::array();for(unsigned char c:payload)owner->push_back(c);
                break;
            }
            if(field->type.is_primitive()) throw std::runtime_error("invalid nested blob path");
            if(match[2].matched) owner=&owner->at(std::stoull(match[2].str()));
            else if(field->type.array!=MsgFieldType::Array::None) throw std::runtime_error("blob array index required");
            schema=field->type.base;begin=end+1;
        }
    }
    return validate(actual,message);
}

}
