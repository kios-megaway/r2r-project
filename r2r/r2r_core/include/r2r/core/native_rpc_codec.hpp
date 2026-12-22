#pragma once
#include <r2r/detail/topic_value.hpp>
#include <algorithm>
#include <string_view>
#include <set>

namespace r2r::core {
namespace native_rpc_detail {
using Json=nlohmann::json;
inline constexpr size_t max_bytes=4*1024*1024;
class Writer {
    std::string bytes_{"R2RP\1",5};
    void room(size_t count) {
        if(count>max_bytes-bytes_.size())throw std::runtime_error("RPC payload exceeds 4 MiB");
    }
    void byte(uint8_t value){room(1);bytes_+=char(value);}
    void number(uint64_t value,size_t width) {
        room(width);for(size_t i=width;i>0;--i)bytes_+=char(value>>(8*(i-1)));
    }
    void length(size_t size,uint8_t small,uint8_t medium,uint8_t large,size_t fixed) {
        if(fixed && size<fixed){byte(small|uint8_t(size));return;}
        if(medium==0xd9 && size<=255){byte(medium);number(size,1);return;}
        if(size<=65535){byte(medium==0xd9?0xda:medium);number(size,2);return;}
        if(size>UINT32_MAX)throw std::runtime_error("RPC container exceeds limit");
        byte(large);number(size,4);
    }
    void text(std::string_view value) {
        r2r::detail::validate_topic_utf8(value.data(),value.size());
        length(value.size(),0xa0,0xd9,0xdb,32);room(value.size());bytes_.append(value.data(),value.size());
    }
    void write(const Json& value,size_t depth) {
        if(depth>64)throw std::runtime_error("RPC nesting too deep");
        if(value.is_string())text(value.get_ref<const std::string&>());
        else if(value.is_null())byte(0xc0);
        else if(value.is_boolean())byte(value.get<bool>()?0xc3:0xc2);
        else if(value.is_number_float()) {
            const double number=value.get<double>();
            if(!std::isfinite(number)){byte(0xc0);return;}
            uint64_t bits;std::memcpy(&bits,&number,8);byte(0xcb);this->number(bits,8);
        } else if(value.is_number_integer()) {
            const bool negative=!value.is_number_unsigned() && value.get<int64_t>()<0;
            const auto n=negative?uint64_t(value.get<int64_t>()):value.get<uint64_t>();
            if(negative) {
                if(value.get<int64_t>()>=-32)byte(uint8_t(n));
                else {byte(0xd3);number(n,8);}
            } else if(n<128)byte(uint8_t(n));
            else {const size_t width=n<=UINT8_MAX?1:n<=UINT16_MAX?2:n<=UINT32_MAX?4:8;
                  byte(width==1?0xcc:width==2?0xcd:width==4?0xce:0xcf);number(n,width);}
        } else if(value.is_array() || value.is_object()) {
            const bool object=value.is_object();length(value.size(),object?0x80:0x90,object?0xde:0xdc,object?0xdf:0xdd,16);
            for(auto it=value.begin();it!=value.end();++it){if(object)text(it.key());write(it.value(),depth+1);}
        } else throw std::runtime_error("unsupported RPC value");
    }
    static size_t capacity_hint(const Json& value,size_t depth=0) {
        if(depth>64)throw std::runtime_error("RPC nesting too deep");
        if(value.is_string())return std::min(max_bytes,value.get_ref<const std::string&>().size()+5);
        if(!value.is_structured())return 9;
        size_t size=5;
        for(auto it=value.begin();it!=value.end();++it) {
            if(value.is_object())size=std::min(max_bytes,size+it.key().size()+5);
            size=std::min(max_bytes,size+capacity_hint(it.value(),depth+1));
        }
        return size;
    }
    static size_t capacity_hint(const r2r_value_v1& value,size_t& budget,size_t depth=0) {
        if(depth>64 || !budget--)throw std::runtime_error("RPC nesting too deep");
        if(value.kind==R2R_VALUE_STRING) {
            if((!value.data && value.size) || value.size>max_bytes)throw std::runtime_error("invalid RPC string");
            return value.size+5;
        }
        if(value.kind!=R2R_VALUE_ARRAY && value.kind!=R2R_VALUE_OBJECT)return 9;
        if(value.size>r2r::detail::topic_value_limit/sizeof(r2r_value_v1) || (value.size && !value.data))throw std::runtime_error("invalid RPC container");
        const auto* children=static_cast<const r2r_value_v1*>(value.data);size_t size=5;
        for(size_t i=0;i<value.size;++i) {
            if(value.kind==R2R_VALUE_OBJECT) {
                if((!children[i].name && children[i].name_size) || children[i].name_size>max_bytes)throw std::runtime_error("invalid RPC key");
                size=std::min(max_bytes,size+children[i].name_size+5);
            }
            size=std::min(max_bytes,size+capacity_hint(children[i],budget,depth+1));
        }
        return size;
    }
    size_t nodes_=r2r::detail::topic_value_limit/sizeof(r2r_value_v1);
    void write(const r2r_value_v1& value,size_t depth) {
        if(depth>64 || !nodes_--)throw std::runtime_error("RPC nesting or value limit exceeded");
        switch(value.kind) {
        case R2R_VALUE_NULL:byte(0xc0);break;
        case R2R_VALUE_BOOL:
            if(value.scalar>1)throw std::runtime_error("invalid RPC boolean");
            byte(value.scalar?0xc3:0xc2);break;
        case R2R_VALUE_INT: {
            int64_t number;std::memcpy(&number,&value.scalar,8);
            if(number<0) {if(number>=-32)byte(uint8_t(number));else {byte(0xd3);this->number(value.scalar,8);}break;}
            [[fallthrough]];
        }
        case R2R_VALUE_UINT: {
            const auto n=value.scalar;
            if(n<128)byte(uint8_t(n));
            else {const size_t width=n<=UINT8_MAX?1:n<=UINT16_MAX?2:n<=UINT32_MAX?4:8;
                  byte(width==1?0xcc:width==2?0xcd:width==4?0xce:0xcf);number(n,width);}break;
        }
        case R2R_VALUE_FLOAT: {
            double n;std::memcpy(&n,&value.scalar,8);
            if(!std::isfinite(n))byte(0xc0);else {byte(0xcb);number(value.scalar,8);}break;
        }
        case R2R_VALUE_STRING:
            text(std::string_view(value.size?static_cast<const char*>(value.data):"",value.size));break;
        case R2R_VALUE_ARRAY:
        case R2R_VALUE_OBJECT: {
            const bool object=value.kind==R2R_VALUE_OBJECT;
            length(value.size,object?0x80:0x90,object?0xde:0xdc,object?0xdf:0xdd,16);
            const auto* children=static_cast<const r2r_value_v1*>(value.data);
            std::string_view previous;bool ordered=true;
            for(size_t i=0;i<value.size;++i) {
                if(object) {
                    const auto& child=children[i];const std::string_view key(child.name_size?child.name:"",child.name_size);
                    if(i && key<=previous)ordered=false;
                    previous=key;text(key);
                }
                write(children[i],depth+1);
            }
            if(object && !ordered) {
                std::set<std::string_view> keys;
                for(size_t i=0;i<value.size;++i)
                    if(!keys.emplace(children[i].name_size?children[i].name:"",children[i].name_size).second)
                        throw std::runtime_error("duplicate RPC object key");
            }
            break;
        }
        default:throw std::runtime_error("invalid RPC value kind");
        }
    }
public:
    std::string encode(const r2r_value_v1* value) {
        if(!value){byte(0xc0);return std::move(bytes_);}
        size_t budget=r2r::detail::topic_value_limit/sizeof(r2r_value_v1);
        bytes_.reserve(std::min(max_bytes,5+capacity_hint(*value,budget)));write(*value,0);return std::move(bytes_);
    }
    std::string encode(const Json& value){bytes_.reserve(std::min(max_bytes,5+capacity_hint(value)));write(value,0);return std::move(bytes_);}
};
class Reader {
    std::string_view bytes_;size_t pos_=5;
    size_t nodes_=max_bytes;
    void need(size_t count) {if(count>bytes_.size()-pos_)throw std::runtime_error("truncated RPC value");}
    uint8_t byte(){need(1);return uint8_t(bytes_[pos_++]);}
    uint64_t number(size_t width){need(width);uint64_t n=0;while(width--)n=(n<<8)|uint8_t(bytes_[pos_++]);return n;}
    size_t text_length(uint8_t tag) {
        if((tag&0xe0)==0xa0)return tag&31;
        if(tag==0xd9)return number(1);
        if(tag==0xda)return number(2);
        if(tag==0xdb)return number(4);
        throw std::runtime_error("RPC object key must be a string");
    }
    std::string text(size_t size) {
        need(size);const auto* data=bytes_.data()+pos_;
        r2r::detail::validate_topic_utf8(data,size);pos_+=size;return std::string(data,size);
    }
    Json container(size_t size,bool object,size_t depth) {
        if(size>nodes_ || size>(bytes_.size()-pos_)/(object?2:1))throw std::runtime_error("invalid RPC container length");
        Json value=object?Json::object():Json::array();
        if(!object)value.get_ref<Json::array_t&>().reserve(std::min(size,size_t(256)));
        for(size_t i=0;i<size;++i) {
            if(object) {auto name=text(text_length(byte()));auto item=read(depth+1);
                if(!value.emplace(std::move(name),std::move(item)).second)throw std::runtime_error("duplicate RPC object key");}
            else value.push_back(read(depth+1));
        }
        return value;
    }
    Json read(size_t depth) {
        if(depth>64 || !nodes_--)throw std::runtime_error("RPC nesting or value limit exceeded");
        const auto tag=byte();
        if(tag<=0x7f)return uint64_t(tag);
        if(tag>=0xe0)return int64_t(int8_t(tag));
        if((tag&0xe0)==0xa0 || tag==0xd9 || tag==0xda || tag==0xdb)return text(text_length(tag));
        if((tag&0xf0)==0x90)return container(tag&15,false,depth);
        if((tag&0xf0)==0x80)return container(tag&15,true,depth);
        if(tag==0xc0)return nullptr;
        if(tag==0xc2 || tag==0xc3)return tag==0xc3;
        if(tag>=0xcc && tag<=0xcf)return number(size_t(1)<<(tag-0xcc));
        if(tag>=0xd0 && tag<=0xd3) {
            const auto width=size_t(1)<<(tag-0xd0);auto bits=number(width);
            if(width<8 && (bits&(UINT64_C(1)<<(width*8-1))))bits|=(~UINT64_C(0))<<(width*8);
            int64_t value;std::memcpy(&value,&bits,8);return value;
        }
        if(tag==0xca) {auto bits=uint32_t(number(4));float f;std::memcpy(&f,&bits,4);return std::isfinite(f)?Json(f):Json(nullptr);}
        if(tag==0xcb) {auto bits=number(8);double f;std::memcpy(&f,&bits,8);return std::isfinite(f)?Json(f):Json(nullptr);}
        if(tag==0xdc || tag==0xdd || tag==0xde || tag==0xdf) {
            const auto size=number(tag==0xdc || tag==0xde?2:4);return container(size,tag>=0xde,depth);
        }
        throw std::runtime_error("unsupported RPC value tag");
    }
public:
    explicit Reader(std::string_view bytes):bytes_(bytes){}
    Json decode(){auto result=read(0);if(pos_!=bytes_.size())throw std::runtime_error("trailing RPC data");return result;}
};
class ValueReader {
    std::string_view bytes_;size_t pos_=5,nodes_=r2r::detail::topic_value_limit/sizeof(r2r_value_v1);
    std::array<r2r_value_v1,64> inline_{};size_t used_=0;
    std::vector<std::vector<r2r_value_v1>> blocks_;
    r2r_value_v1 root_{};
    void need(size_t count) const {if(count>bytes_.size()-pos_)throw std::runtime_error("truncated RPC value");}
    uint8_t byte(){need(1);return uint8_t(bytes_[pos_++]);}
    uint64_t number(size_t width){need(width);uint64_t n=0;while(width--)n=(n<<8)|uint8_t(bytes_[pos_++]);return n;}
    std::string_view text(uint8_t tag) {
        size_t size;
        if((tag&0xe0)==0xa0)size=tag&31;
        else if(tag==0xd9 || tag==0xda || tag==0xdb)size=number(tag==0xd9?1:tag==0xda?2:4);
        else throw std::runtime_error("RPC object key must be a string");
        need(size);const auto text=bytes_.substr(pos_,size);
        r2r::detail::validate_topic_utf8(text.data(),size);pos_+=size;return text;
    }
    void container(r2r_value_v1& value,size_t size,bool object,size_t depth) {
        if(size>nodes_ || size>(bytes_.size()-pos_)/(object?2:1))throw std::runtime_error("invalid RPC container length");
        value.kind=object?R2R_VALUE_OBJECT:R2R_VALUE_ARRAY;value.size=size;
        r2r_value_v1* children;
        if(size<=inline_.size()-used_) {children=inline_.data()+used_;used_+=size;}
        else {blocks_.emplace_back(size);children=blocks_.back().data();}
        value.data=children;
        bool ordered=true;std::string_view previous;
        for(size_t i=0;i<size;++i) {
            if(object) {const auto key=text(byte());children[i].name=key.data();children[i].name_size=key.size();
                if(i && key<=previous)ordered=false;
                previous=key;}
            read(children[i],depth+1);
        }
        if(object && !ordered) {
            std::set<std::string_view> names;
            for(size_t i=0;i<size;++i)
                if(!names.emplace(children[i].name,children[i].name_size).second)throw std::runtime_error("duplicate RPC object key");
        }
    }
    void read(r2r_value_v1& value,size_t depth) {
        if(depth>64 || !nodes_--)throw std::runtime_error("RPC nesting or value limit exceeded");
        const auto tag=byte();
        if(tag<=0x7f){value.kind=R2R_VALUE_UINT;value.scalar=tag;return;}
        if(tag>=0xe0){value.kind=R2R_VALUE_INT;value.scalar=uint64_t(int64_t(int8_t(tag)));return;}
        if((tag&0xe0)==0xa0 || tag==0xd9 || tag==0xda || tag==0xdb) {
            const auto data=text(tag);value.kind=R2R_VALUE_STRING;value.data=data.data();value.size=data.size();return;
        }
        if((tag&0xf0)==0x90){container(value,tag&15,false,depth);return;}
        if((tag&0xf0)==0x80){container(value,tag&15,true,depth);return;}
        if(tag==0xc0){value.kind=R2R_VALUE_NULL;return;}
        if(tag==0xc2 || tag==0xc3){value.kind=R2R_VALUE_BOOL;value.scalar=tag==0xc3;return;}
        if(tag>=0xcc && tag<=0xcf){value.kind=R2R_VALUE_UINT;value.scalar=number(size_t(1)<<(tag-0xcc));return;}
        if(tag>=0xd0 && tag<=0xd3) {
            value.kind=R2R_VALUE_INT;const auto width=size_t(1)<<(tag-0xd0);auto bits=number(width);
            if(width<8 && (bits&(UINT64_C(1)<<(width*8-1))))bits|=(~UINT64_C(0))<<(width*8);
            value.scalar=bits;return;
        }
        if(tag==0xca || tag==0xcb) {
            double n;
            if(tag==0xca){const auto bits=uint32_t(number(4));float f;std::memcpy(&f,&bits,4);n=f;}
            else {const auto bits=number(8);std::memcpy(&n,&bits,8);}
            value.kind=std::isfinite(n)?R2R_VALUE_FLOAT:R2R_VALUE_NULL;std::memcpy(&value.scalar,&n,8);return;
        }
        if(tag==0xdc || tag==0xdd || tag==0xde || tag==0xdf){container(value,number(tag==0xdc || tag==0xde?2:4),tag>=0xde,depth);return;}
        throw std::runtime_error("unsupported RPC value tag");
    }
public:
    explicit ValueReader(std::string_view bytes):bytes_(bytes) {
        if(bytes.size()>max_bytes)throw std::runtime_error("RPC payload exceeds 4 MiB");
        if(bytes.size()<6 || bytes.substr(0,5)!=std::string_view("R2RP\1",5))throw std::runtime_error("unsupported or truncated RPC frame");
        read(root_,0);if(pos_!=bytes_.size())throw std::runtime_error("trailing RPC data");
    }
    ValueReader(const ValueReader&)=delete;
    ValueReader& operator=(const ValueReader&)=delete;
    const r2r_value_v1* get() const {return &root_;}
};
} // namespace native_rpc_detail
inline bool native_rpc_packed(std::string_view bytes) {
    return bytes.size()>=4 && bytes.substr(0,4)=="R2RP";
}
inline std::string encode_native_rpc(const nlohmann::json& value,const std::string& encoding) {
    if(encoding.empty() || encoding=="json")return value.dump();
    if(encoding!="msgpack")throw std::runtime_error("unsupported RPC encoding");
    return native_rpc_detail::Writer{}.encode(value);
}
inline std::string encode_native_rpc(const r2r_value_v1* value,const std::string& encoding) {
    if(encoding.empty() || encoding=="json")return value?r2r::detail::decode_topic_value(value).dump():"null";
    if(encoding!="msgpack")throw std::runtime_error("unsupported RPC encoding");
    return native_rpc_detail::Writer{}.encode(value);
}
inline nlohmann::json decode_native_rpc(std::string_view bytes) {
    if(bytes.size()>native_rpc_detail::max_bytes)throw std::runtime_error("RPC payload exceeds 4 MiB");
    if(!native_rpc_packed(bytes))return nlohmann::json::parse(bytes.begin(),bytes.end());
    if(bytes.size()<6 || bytes[4]!=1)throw std::runtime_error("unsupported or truncated RPC frame");
    return native_rpc_detail::Reader(bytes).decode();
}
} // namespace r2r::core
