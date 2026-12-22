#pragma once
#include <r2r/detail/topic_value.hpp>
#include <string_view>

namespace r2r::detail {
inline bool has_zero_byte(uint64_t word) {
    return ((word-UINT64_C(0x0101010101010101))&~word&UINT64_C(0x8080808080808080))!=0;
}
inline size_t json_string_size(std::string_view text) {
    validate_topic_utf8(text.data(),text.size());
    size_t count=text.size()+2,pos=0;
    while(pos<text.size()) {
        while(text.size()-pos>=8) {
            uint64_t word;std::memcpy(&word,text.data()+pos,8);
            if(has_zero_byte(word^UINT64_C(0x2222222222222222)) ||
               has_zero_byte(word^UINT64_C(0x5c5c5c5c5c5c5c5c)) ||
               has_zero_byte(word&UINT64_C(0xe0e0e0e0e0e0e0e0)))break;
            pos+=8;
        }
        if(pos==text.size())break;
        const auto c=static_cast<unsigned char>(text[pos++]);
        if(c=='"' || c=='\\' || c=='\b' || c=='\f' || c=='\n' || c=='\r' || c=='\t')++count;
        else if(c<32)count+=5;
    }
    return count;
}
inline size_t json_serialized_size(const nlohmann::json& value,size_t depth=0) {
    if(depth>64)throw std::runtime_error("ledger nesting too deep");
    if(value.is_string())return json_string_size(value.get_ref<const std::string&>());
    if(value.is_object() || value.is_array()) {
        size_t count=2;
        for(auto it=value.begin();it!=value.end();++it) {
            if(it!=value.begin())++count;
            if(value.is_object())count+=json_string_size(it.key())+1;
            count+=json_serialized_size(it.value(),depth+1);
            if(count>64*1024*1024)throw std::runtime_error("provider ledger exceeds limit");
        }
        return count;
    }
    if(value.is_null())return 4;
    if(value.is_boolean())return value.get<bool>()?4:5;
    if(value.is_number_integer()) {
        const auto signed_value=value.is_number_unsigned()?int64_t(0):value.get<int64_t>();
        uint64_t number=value.is_number_unsigned()?value.get<uint64_t>():signed_value<0?uint64_t(-(signed_value+1))+1:uint64_t(signed_value);
        size_t count=signed_value<0?2:1;
        while(number>=10){number/=10;++count;}return count;
    }
    return value.dump().size();
}
// Preserve canonical JSON identity, including distinctions such as 1 vs 1.0.
inline bool same_json_identity(const nlohmann::json& left,const nlohmann::json& right) {
    if(left.is_number_float() || right.is_number_float())return left.dump()==right.dump();
    if(left.is_number_integer() && right.is_number_integer()) {
        if(left.is_number_unsigned())return (right.is_number_unsigned() || right.get<int64_t>()>=0) && left.get<uint64_t>()==right.get<uint64_t>();
        if(right.is_number_unsigned())return left.get<int64_t>()>=0 && left.get<uint64_t>()==right.get<uint64_t>();
        return left.get<int64_t>()==right.get<int64_t>();
    }
    if(left.is_object() && right.is_object()) {
        if(left.size()!=right.size())return false;
        for(auto it=left.begin();it!=left.end();++it) {
            auto found=right.find(it.key());
            if(found==right.end() || !same_json_identity(it.value(),*found))return false;
        }
        return true;
    }
    if(left.is_array() && right.is_array()) {
        if(left.size()!=right.size())return false;
        for(size_t i=0;i<left.size();++i)if(!same_json_identity(left[i],right[i]))return false;
        return true;
    }
    return left==right;
}
} // namespace r2r::detail
