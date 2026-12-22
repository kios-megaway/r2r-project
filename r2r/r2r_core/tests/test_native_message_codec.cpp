#include "catch.hpp"
#include <r2r/detail/topic_value.hpp>
#include <r2r/core/native_message_codec.hpp>
#include <r2r/core/topic_buffer_pool.hpp>
#include <r2r/core/msg_types.hpp>
#include <r2r/core/primitives.hpp>
#include <r2r/core/primitive_registry.hpp>
#include <cstring>
#include <limits>
#include <r2r/core/capture_wire.hpp>
#include <r2r/transport/stream_sha256.hpp>
using namespace r2r::core;
using Json=nlohmann::json;
namespace {
std::vector<char> chars(const std::vector<uint8_t>& bytes) {return {bytes.begin(),bytes.end()};}
class Alias final : public IPrimitive {
public:
    std::string name() const override {return "R2R.Test.Canonical";}
    double estimate_cost() const override {return 0;}
    ExecutionResult execute_internal(const PrimitiveContext& ctx) override {
        auto a=ctx.open_input("data");auto b=ctx.open_output("data");
        return ExecutionResult::ok("",{{"in",bool(a)},{"out",bool(b)}});
    }
};
class Input final : public IInputStream {
public: std::vector<uint8_t> read(int) override {return {};}
    void close() override {}
};
class Output final : public IOutputStream {
public: bool write(const std::vector<uint8_t>&) override {return true;}
    void close() override {}
};
}
TEST_CASE("Native messages exchange R2RM JSON and ROS2 CDR", "[native]") {
    auto frame=encode_native_message("std_msgs/msg/String",{{"data","中文 native"}});
    REQUIRE(decode_native_message("std_msgs/msg/String",chars(frame))==Json{{"data","中文 native"}});
    REQUIRE_THROWS(decode_native_message("std_msgs/msg/Bool",chars(frame)));
    auto wrong_hash=frame;wrong_hash[8]^=1;
    REQUIRE_THROWS(decode_native_message("std_msgs/msg/String",chars(wrong_hash)));
    for(size_t length:{size_t(4),size_t(8),size_t(41),size_t(42)}) {
        auto truncated=frame;truncated.resize(length);
        REQUIRE_THROWS(decode_native_message("std_msgs/msg/String",chars(truncated)));
    }
    // Python/ROS2 default CDR encapsulation + u32 string length + UTF-8 and NUL.
    auto offset=(42+std::string("std_msgs/msg/String").size()+7)&~size_t(7);
    frame.resize(offset);frame[5]=1;
    for(auto value:std::vector<uint8_t>{0,1,0,0,6,0,0,0,'h','e','l','l','o',0})frame.push_back(static_cast<uint8_t>(value));
    REQUIRE(decode_native_message("std_msgs/msg/String",chars(frame))==Json{{"data","hello"}});
    // Big-endian CDR is supported as well.
    frame[offset+1]=0;frame[offset+4]=0;frame[offset+7]=6;
    REQUIRE(decode_native_message("std_msgs/msg/String",chars(frame))==Json{{"data","hello"}});
}
TEST_CASE("Native message schema constraints reject malformed values", "[native]") {
    auto& registry=MsgTypeRegistry::global();
    registry.add_text("native_test","Message","int8 x\nuint64 y\nstring<=5 text\nuint16[2] pair\nfloat32 value\n");
    REQUIRE_THROWS(encode_native_message("native_test/msg/Message",{{"x",128}}));
    REQUIRE_THROWS(encode_native_message("native_test/msg/Message",{{"y",-1}}));
    REQUIRE_THROWS(encode_native_message("native_test/msg/Message",{{"x",1.5}}));
    REQUIRE_THROWS(encode_native_message("native_test/msg/Message",{{"text","too long"}}));
    REQUIRE_THROWS(encode_native_message("native_test/msg/Message",{{"pair",Json::array({1})}}));
    REQUIRE_THROWS(encode_native_message("native_test/msg/Message",{{"value",1e50}}));
    REQUIRE_THROWS(encode_native_message("native_test/msg/Message",{{"unknown",1}}));
    auto bytes=encode_native_message("native_test/msg/Message",{{"x",-128},{"y",uint64_t(-1)},{"pair",{4,5}}});
    auto result=decode_native_message("native_test/msg/Message",chars(bytes));
    REQUIRE(result["x"]==-128);REQUIRE(result["y"]==uint64_t(-1));REQUIRE(result["text"]=="");
    registry.add_text("native_test","ByteArray","uint8[] data\n");
    auto python_json=encode_native_message("native_test/msg/ByteArray",{{"data","AP8B"}});
    REQUIRE(decode_native_message("native_test/msg/ByteArray",chars(python_json))["data"]==Json::array({0,255,1}));
    REQUIRE_THROWS(encode_native_message("native_test/msg/ByteArray",{{"data","!!!!"}}));
    auto twist=encode_native_message("geometry_msgs/msg/Twist",{{"linear",{{"x",1.25}}}});
    auto decoded=decode_native_message("geometry_msgs/msg/Twist",chars(twist));
    REQUIRE(decoded["linear"]["x"]==1.25);REQUIRE(decoded["angular"]["z"]==0);
}
TEST_CASE("Legacy C++ context understands current direction keys and tunnel types", "[native]") {
    PrimitiveContext::set_tunnel_factory([](const r2r::DataTunnelConfig&){return std::make_shared<Output>();},
        [](const r2r::DataTunnelConfig&){return std::make_shared<Input>();});
    auto primitive=std::make_shared<Alias>();
    PrimitiveRegistry registry;registry.register_primitive("R2R.Test.Alias",primitive);
    REQUIRE(registry.get_primitive_silent("R2R.Test.Alias")==primitive);
    REQUIRE_FALSE(registry.get_primitive_silent("R2R.Test.Canonical"));
    auto result=primitive->generic_execute(R"({"__tunnels":{"in:data":{"type":"shm","topic":"input"},"out:data":{"type":"websocket","topic":"output"}}})").get();
    REQUIRE(result.success);REQUIRE(result.data==Json{{"in",true},{"out",true}});
    PrimitiveContext::set_tunnel_factory({},{});
}

TEST_CASE("Native topic CDR matches ROS layout and roundtrips nested fields", "[native][topic]") {
    const auto bytes=encode_native_topic_message("geometry_msgs/msg/Twist",{{"linear",{{"x",1.25}}}});
    const auto offset=(42+std::string("geometry_msgs/msg/Twist").size()+7)&~size_t(7);
    REQUIRE(bytes[5]==1);
    REQUIRE(bytes.size()==offset+4+48);
    REQUIRE(std::vector<uint8_t>(bytes.begin()+offset,bytes.begin()+offset+4)==std::vector<uint8_t>{0,1,0,0});
    const double number=1.25;
    REQUIRE(std::memcmp(bytes.data()+offset+4,&number,8)==0);
    REQUIRE(decode_native_topic_message("geometry_msgs/msg/Twist",chars(bytes),{})["linear"]["x"]==1.25);
    auto& reg=MsgTypeRegistry::global();
    reg.add_text("topic_test","Nested","uint8 a\nuint64 b\nfloat64 c\nstring text\nwstring wide\nint16[2] pair\n");
    reg.add_text("topic_test","Message","topic_test/Nested[] entries\nbool enabled\n");
    Json value={{"entries",Json::array({{{"a",7},{"b",uint64_t(-1)},{"c",2.25},{"text","中文"},{"wide","你好😀"},{"pair",{-2,3}}}})},{"enabled",true}};
    auto frame=encode_native_topic_message("topic_test/msg/Message",value);
    REQUIRE(decode_native_topic_message("topic_test/msg/Message",chars(frame),{})==value);
    REQUIRE_THROWS(encode_native_topic_message("missing/msg/Type",Json::object()));
}
TEST_CASE("Native topics resolve bounded blob references and verify their bytes", "[native][topic]") {
    const auto type="r2r_msgs/msg/Tensor";
    auto frame=encode_native_topic_message(type,{{"dtype","uint8"},{"shape",{3}},{"strides",{1}}});
    const auto header=(42+std::strlen(type)+7)&~size_t(7);
    std::string refs;
    auto u16=[&](size_t value){refs+=char(value);refs+=char(value>>8);};
    auto text=[&](const std::string& value){u16(value.size());refs+=value;};
    const std::string payload("a\0b",3);
    r2r::transport::StreamSha256 hash;hash.update(payload.data(),payload.size());const auto sha=hash.finalize();
    u16(1);text("data");r2r::core::capture_append_u64(refs,payload.size());
    for(size_t i=0;i<32;++i)refs+=char(std::stoul(sha.substr(i*2,2),nullptr,16));
    text("r2r/wblob/test/1");refs.resize((refs.size()+7)&~size_t(7),0);
    frame.insert(frame.begin()+header,refs.begin(),refs.end());frame[4]=2;frame[6]=2;
    auto value=decode_native_topic_message(type,chars(frame),[&](const auto& key,auto& out){out=payload;return key=="r2r/wblob/test/1";});
    REQUIRE(value["data"]==Json::array({97,0,98}));
    REQUIRE_THROWS(decode_native_topic_message(type,chars(frame),[](const auto&,auto& out){out="wrong";return true;}));
    REQUIRE_THROWS(decode_native_topic_message(type,chars(frame),{}));
    for(size_t length:{size_t(42),header,frame.size()-10}) {
        auto broken=frame;broken.resize(length);
        REQUIRE_THROWS(decode_native_topic_message(type,chars(broken),{}));
    }
}

TEST_CASE("Native rejects out-of-bound blob references before fetching", "[native][topic]") {
    const std::string type="topic_test/msg/BoundedBlob";
    MsgTypeRegistry::global().add_text("topic_test", "BoundedBlob", "uint8[<=2] data\n");
    auto frame=encode_native_topic_message(type,Json::object());
    const auto header=(42+type.size()+7)&~size_t(7);
    std::string refs;
    auto text=[&](const std::string& value){refs+=char(value.size());refs+=char(value.size()>>8);refs+=value;};
    refs+=char(1);refs+=char(0);text("data");
    r2r::core::capture_append_u64(refs,3);refs.append(32,'\0');text("r2r/wblob/test/oversized");
    refs.resize((refs.size()+7)&~size_t(7),0);
    frame.insert(frame.begin()+header,refs.begin(),refs.end());frame[4]=2;frame[6]=2;
    bool fetched=false;
    REQUIRE_THROWS(decode_native_topic_message(type,chars(frame),[&](const auto&,auto&){fetched=true;return false;}));
    REQUIRE_FALSE(fetched);
}

TEST_CASE("CDR validates borrowed fields and decoded bounds without normalization copies", "[native][topic]") {
    auto& registry=MsgTypeRegistry::global();
    registry.add_text("topic_checks","Bounded","string<=3 text\nwstring<=2 wide\nfloat32 small\nfloat64 large\n");
    const std::string type="topic_checks/msg/Bounded";
    const Json value={{"text","abc"},{"wide","你好"},{"small",1.25},{"large",2.5}};
    const auto frame=encode_native_topic_message(type,value);
    CHECK(decode_native_topic_message(type,chars(frame),{})==value);
    CHECK(decode_native_topic_message(type,std::string_view(reinterpret_cast<const char*>(frame.data()),frame.size()),{})==value);
    CHECK_THROWS(encode_native_topic_message(type,{{"text","abcd"}}));
    CHECK_THROWS(encode_native_topic_message(type,{{"wide","你好啊"}}));
    CHECK_THROWS(encode_native_topic_message(type,{{"unknown",1}}));
    CHECK_THROWS(encode_native_topic_message(type,{{"small",std::numeric_limits<double>::infinity()}}));
    CHECK_THROWS(encode_native_topic_message(type,{{"small",1e100}}));
    const auto defaults=decode_native_topic_message(type,chars(encode_native_topic_message(type,Json::object())),{});
    CHECK(defaults.at("text")=="");CHECK(defaults.at("wide")=="");CHECK(defaults.at("large")==0);
    registry.add_text("topic_checks","WideString","wstring data\n");
    registry.add_text("topic_checks","BoundedWideString","wstring<=1 data\n");
    auto wide=encode_native_topic_message("topic_checks/msg/WideString",{{"data","你好"}});
    // Keep the bounded type's valid envelope, then substitute an oversized CDR body.
    auto bounded=encode_native_topic_message("topic_checks/msg/BoundedWideString",{{"data","你"}});
    const auto from=(42+std::string("topic_checks/msg/WideString").size()+7)&~size_t(7);
    const auto to=(42+std::string("topic_checks/msg/BoundedWideString").size()+7)&~size_t(7);
    bounded.resize(to);bounded.insert(bounded.end(),wide.begin()+from,wide.end());
    CHECK_THROWS(decode_native_topic_message("topic_checks/msg/BoundedWideString",chars(bounded),{}));
    registry.add_text("topic_checks","Float","float64 data\n");
    auto nonfinite=encode_native_topic_message("topic_checks/msg/Float",{{"data",0.0}});
    const double infinity=std::numeric_limits<double>::infinity();
    const auto offset=(42+std::string("topic_checks/msg/Float").size()+7)&~size_t(7);
    uint64_t bits;std::memcpy(&bits,&infinity,8);
    for(size_t i=0;i<8;++i)nonfinite[offset+4+i]=uint8_t(bits>>(8*i));
    CHECK_THROWS(decode_native_topic_message("topic_checks/msg/Float",chars(nonfinite),{}));
    auto mismatch=frame;mismatch[8]^=1;CHECK_THROWS(decode_native_topic_message(type,chars(mismatch),{}));
    for(size_t size=0;size<frame.size();++size) {
        // A partial envelope with the R2RM prefix must always be rejected.
        if(size>=4)CHECK_THROWS(decode_native_topic_message(type,std::vector<char>(frame.begin(),frame.begin()+size),{}));
    }
}

TEST_CASE("Native schema cache follows registry reset and bounded nested eviction", "[native][topic]") {
    auto& registry=MsgTypeRegistry::global();
    registry.add_text("cache_test","Value","string text\n");
    const auto old=encode_native_topic_message("cache_test/msg/Value",{{"text","x"}});
    REQUIRE(decode_native_topic_message("cache_test/msg/Value",chars(old),{})==Json{{"text","x"}});
    registry.reset();
    registry.add_text("cache_test","Value","string<=1 text\n");
    REQUIRE_THROWS(decode_native_topic_message("cache_test/msg/Value",chars(old),{}));
    REQUIRE_THROWS(encode_native_topic_message("cache_test/msg/Value",{{"text","xx"}}));
    std::string fields;Json input=Json::object();
    for(int i=0;i<70;++i) {
        const auto name="Child"+std::to_string(i),field="field"+std::to_string(i);
        registry.add_text("cache_test",name,"uint32 n\n");
        fields+="cache_test/"+name+" "+field+"\n";input[field]={{"n",i}};
    }
    registry.add_text("cache_test","Large",fields);
    const auto bytes=encode_native_topic_message("cache_test/msg/Large",input);
    REQUIRE(decode_native_topic_message("cache_test/msg/Large",chars(bytes),{})==input);
    registry.reset();
}

TEST_CASE("Native Topic borrows scalar CDR fields and preserves generic decoding", "[native][topic][value]") {
    auto& registry=MsgTypeRegistry::global();
    registry.add_text("borrowed_test","Scalars","string<=8 text\nint8 small\nuint64 large\nfloat32 f\nbool enabled\n");
    registry.add_text("borrowed_test","Array","uint8[] data\n");
    struct Output {
        Json value;
        static int receive(void* context,const r2r_value_v1* value) {
            static_cast<Output*>(context)->value=r2r::detail::decode_topic_value(value);return 1;
        }
    } output;
    for(const auto& item:std::vector<std::pair<std::string,Json>>{
            {"std_msgs/msg/String",{{"data",std::string(1048576,'x')+"中文😀"}}},
            {"borrowed_test/msg/Scalars",{{"text","中文"},{"small",-128},{"large",UINT64_MAX},{"f",1.5},{"enabled",true}}},
            {"borrowed_test/msg/Scalars",Json::object()},
            {"borrowed_test/msg/Array",{{"data","AP8B"}}},
            {"geometry_msgs/msg/Point",{{"x",1.25},{"y",-2},{"z",3}}}}) {
        r2r::detail::TopicValueView input(item.second);
        const auto frame=encode_native_topic_value(item.first,input.get());
        CHECK(frame==encode_native_topic_message(item.first,item.second));
        const auto wire=std::string_view(reinterpret_cast<const char*>(frame.data()),frame.size());
        receive_native_topic_value(item.first,wire,{},Output::receive,&output);
        CHECK(output.value==decode_native_topic_message(item.first,wire,{}));
        for(size_t cut=4;cut<frame.size();cut=std::max(cut+1,cut*2)) {
            const auto truncated=wire.substr(0,cut);
            CHECK_THROWS(receive_native_topic_value(item.first,truncated,{},Output::receive,&output));
        }
    }
    for(const auto& value:std::vector<Json>{{{"text","123456789"}},{{"small",128}},{{"large",-1}},{{"enabled",1}},{{"f",1e50}},{{"unknown",1}}}) {
        r2r::detail::TopicValueView input(value);
        CHECK_THROWS(encode_native_topic_value("borrowed_test/msg/Scalars",input.get()));
    }
    r2r_value_v1 nodes[2]{};
    for(auto& node:nodes){node.name="text";node.name_size=4;node.kind=R2R_VALUE_STRING;node.data="";}
    r2r_value_v1 root{};root.kind=R2R_VALUE_OBJECT;root.data=nodes;root.size=2;
    CHECK_THROWS(encode_native_topic_value("borrowed_test/msg/Scalars",&root));
    root.size=1;nodes[0].data=nullptr;nodes[0].size=1;
    CHECK_THROWS(encode_native_topic_value("borrowed_test/msg/Scalars",&root));
    auto frame=encode_native_topic_message("std_msgs/msg/String",{{"data","hello"}});
    const auto offset=(42+std::string("std_msgs/msg/String").size()+7)&~size_t(7);
    frame[offset+1]=0;frame[offset+4]=0;frame[offset+7]=6;
    receive_native_topic_value("std_msgs/msg/String",std::string_view(reinterpret_cast<const char*>(frame.data()),frame.size()),{},Output::receive,&output);
    CHECK(output.value==Json{{"data","hello"}});
    frame[8]^=1;
    CHECK_THROWS(receive_native_topic_value("std_msgs/msg/String",std::string_view(reinterpret_cast<const char*>(frame.data()),frame.size()),{},Output::receive,&output));
}

TEST_CASE("Topic encoding reuses owned capacity and recovers after invalid input", "[native][topic][value]") {
    std::vector<uint8_t> storage;
    storage.reserve(2 * 1024 * 1024);
    const auto* allocation=storage.data();
    for (const auto& text : {std::string(1048576, 'x'), std::string("中文\0水", 10), std::string()}) {
        const Json value={{"data",text}};
        r2r::detail::TopicValueView input(value);
        encode_native_topic_value("std_msgs/msg/String",input.get(),storage);
        CHECK(storage == encode_native_topic_message("std_msgs/msg/String",value));
        CHECK(storage.data() == allocation);
    }
    for (const auto& item : std::vector<std::pair<std::string,Json>>{
            {"std_msgs/msg/Int32",{{"data",-42}}}, {"std_msgs/msg/Bool",{{"data",true}}}}) {
        r2r::detail::TopicValueView input(item.second);
        encode_native_topic_value(item.first,input.get(),storage);
        CHECK(storage == encode_native_topic_message(item.first,item.second));
        CHECK(storage.data() == allocation);
    }
    const std::string invalid("\xed\xa0\x80",3);
    r2r_value_v1 child{R2R_VALUE_STRING,"data",4,invalid.data(),invalid.size(),0};
    r2r_value_v1 root{R2R_VALUE_OBJECT,nullptr,0,&child,1,0};
    CHECK_THROWS(encode_native_topic_value("std_msgs/msg/String",&root,storage));
    const Json value={{"data","recovered"}};
    r2r::detail::TopicValueView input(value);
    encode_native_topic_value("std_msgs/msg/String",input.get(),storage);
    CHECK(storage == encode_native_topic_message("std_msgs/msg/String",value));
    CHECK(storage.data() == allocation);
}

TEST_CASE("Topic buffer cache bounds idle memory and separates live frames", "[native][topic][buffer]") {
    auto pool = std::make_shared<TopicBufferPool>();
    CHECK_FALSE(TopicBufferPool::eligible(256));
    CHECK(TopicBufferPool::eligible(65536));
    CHECK(TopicBufferPool::eligible(1048576));
    CHECK_FALSE(TopicBufferPool::eligible(TopicBufferPool::max_bytes));
    const uint8_t* first;
    {
        TopicFrame frame(pool->take(), pool);
        frame.bytes.assign(65536, 42);
        first = frame.bytes.data();
        CHECK(pool->take().empty());
        TopicFrame concurrent(pool->take(), pool);
        concurrent.bytes.assign(65536, 13);
        CHECK(concurrent.bytes.data() != first);
        CHECK(frame.bytes.front() == 42);
    }
    auto a = pool->take();
    auto b = pool->take();
    CHECK(a.capacity() == 65536);
    CHECK(b.capacity() == 65536);
    CHECK((a.data() == first || b.data() == first));
    CHECK(a.empty());
    CHECK(b.empty());
    CHECK(pool->take().capacity() == 0);
    pool->recycle(std::vector<uint8_t>(TopicBufferPool::max_bytes + 1));
    CHECK(pool->take().capacity() == 0);
    pool->recycle(std::move(a));
    pool->recycle(std::move(b));
    pool->recycle(std::vector<uint8_t>(65536));
    a = pool->take();
    b = pool->take();
    CHECK(a.capacity() + b.capacity() <= 2 * TopicBufferPool::max_bytes);
    CHECK(pool->take().capacity() == 0);
    const auto* allocation = a.data();
    try {
        TopicFrame frame(std::move(a), pool);
        throw std::runtime_error("encoding failed");
    } catch (const std::runtime_error&) {}
    CHECK(pool->take().data() == allocation);
}

TEST_CASE("Native Topic validates UTF-8 before invoking plugin receivers", "[native][topic][value]") {
    auto frame = encode_native_topic_message("std_msgs/msg/String", {{"data", "hello"}});
    bool called = false;
    const auto receive = [](void* context, const r2r_value_v1*) {
        *static_cast<bool*>(context) = true;
        return 0;
    };
    auto bytes = [&] { return std::string_view(reinterpret_cast<const char*>(frame.data()), frame.size()); };
    receive_native_topic_value("std_msgs/msg/String", bytes(), {}, receive, &called);
    CHECK(called);
    called = false;
    frame[frame.size() - 2] = 0x80;
    CHECK_THROWS(receive_native_topic_value("std_msgs/msg/String", bytes(), {}, receive, &called));
    CHECK_FALSE(called);
    CHECK_THROWS(receive_native_topic_value("std_msgs/msg/String", bytes(), {}, nullptr, nullptr,
                                           NativeTopicStringCheck::Receiver));
}

TEST_CASE("Built-in native message fields preserve typed Stream framing", "[native]") {
    for(const auto& type:std::vector<std::string>{"r2r_msgs/msg/Json","r2r_msgs/msg/Bytes"}) {
        const Json message=type=="r2r_msgs/msg/Json"?Json{{"json","payload"}}:Json{{"data",Json::array({0,255})}};
        const auto wire=encode_native_message(type,message);
        REQUIRE(std::string(wire.begin(),wire.begin()+4)=="R2RM");
        REQUIRE(decode_native_message(type,chars(wire))==message);
    }
    const Json legacy={{"sample_id",7}};
    const auto wire=encode_native_message("r2r_msgs/msg/Json",legacy);
    REQUIRE(Json::parse(wire)==legacy);
}
