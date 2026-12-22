#include <r2r/testing.hpp>
#include <cassert>
#include <unistd.h>

class Handler : public r2r::Primitive {
public:
    int starts=0,stops=0,calls=0;
    void setup() override { ++starts; }
    void teardown() override { ++stops; }
    r2r::Result serve(const r2r::Json&,r2r::InvocationContext& ctx) override {
        ++calls;
        if(ctx.cancelled())return ctx.result({},false,"cancelled",{{"calls",calls}});
        return {{"success",false},{"data",7},{"batch",ctx.batch_id}};
    }
};
class PrivateExecute : public r2r::Primitive {
    r2r::Json execute(r2r::Context&) override { return {{"private",true}}; }
};
class Conversational : public r2r::Primitive {
public:
    r2r::Json arbitrate(const r2r::Json&,const r2r::Json&) override {
        return r2r::arbitration::clarify("drink",r2r::Json::object(),"water or coffee?",{"beverage"},{"e1"});
    }
};
class ContextualConversational : public r2r::Primitive {
public:
    r2r::Json arbitrate(const r2r::Json&,const r2r::Json&,
                        r2r::InvocationContext& context) override {
        assert(!context.session_id.empty());
        return r2r::arbitration::wait();
    }
};
int main(int argc,char** argv) {
    if(argc==2) { try { r2r::DeviceLease lease(argv[1]);return 0; } catch(...) {return 2;} }
    const auto* old=r2r::detail::Export<PrivateExecute>::descriptor("R2R.Test.Private");
    assert(old->capabilities==R2R_NATIVE_CAP_EXECUTE);
    const auto* api=r2r::detail::Export<Handler>::descriptor("R2R.Test.Handler");
    assert(api->capabilities==R2R_NATIVE_CAP_SERVE);
    const auto* contextual=r2r::detail::Export<ContextualConversational>::descriptor("R2R.Test.ContextualChat");
    assert(contextual->capabilities&R2R_NATIVE_CAP_ARBITRATE);
    r2r::testing::PrimitiveTest<PrivateExecute> finite;
    assert(finite.execute()==r2r::Json({{"private",true}}));
    finite.close();
    bool closed=false;try {finite.execute();}catch(const std::logic_error&){closed=true;}assert(closed);
    r2r::testing::PrimitiveTest<Handler> test;
    const auto result=test.invoke();
    assert(result["success"]==true && result["data"]["success"]==false && result["data"]["data"]==7);
    test.cancel();const auto cancelled=test.invoke();
    assert(cancelled["success"]==false && cancelled["checkpoint"]["calls"]==2);
    test.cancel(false);assert(test.invoke(r2r::Json::object(),{{"activation",{{"scope_id","activity"},{"round",2}}}})["data"]["batch"]=="test/activity/2");
    assert(test.primitive().starts==1);test.close();assert(test.primitive().stops==1);
    r2r::testing::PrimitiveTest<Conversational> chat;
    r2r::Json frozen={{"schema_version","r2r.arbitration.context.v2"},{"base",{{"input_revision",1}}}};
    auto wire=chat.invoke({{"event",{{"event_id","e1"}}},{"context",frozen}},{{"interface","arbitrate"}})["data"];
    assert(wire["schema_version"]=="r2r.arbitration.response.v2");
    assert(wire["base"]==frozen["base"] && wire["decision"]["kind"]=="wait");
    r2r::testing::PrimitiveTest<ContextualConversational> contextual_chat;
    auto contextual_wire=contextual_chat.invoke({{"event",{{"event_id","e1"}}},{"context",frozen}},{{"interface","arbitrate"}})["data"];
    assert(contextual_wire["schema_version"]=="r2r.arbitration.response.v2");
    auto bad=r2r::arbitration::intent("drink");bad["interaction"]={{"kind","question"},{"text","wrong"},{"slot_targets",{"beverage"}},{"evidence_ids",{"e1"}}};
    bool invalid=false;try {r2r::arbitration::response(bad,frozen);}catch(const std::invalid_argument&){invalid=true;}assert(invalid);
    const auto id="native-sdk-lease-"+std::to_string(getpid());
    { r2r::DeviceLease lease(id);bool rejected=false;
      try { r2r::DeviceLease second(id); } catch(const std::runtime_error&) {rejected=true;}assert(rejected); }
    r2r::DeviceLease next(id);
}
