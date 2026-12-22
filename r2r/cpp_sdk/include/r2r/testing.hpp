#pragma once
#include <r2r/primitive.hpp>

namespace r2r::testing {
// Local handler/lifecycle harness. Transport and manifest validation use Worker tests.
template<class T> class PrimitiveTest {
public:
    explicit PrimitiveTest(Json config=Json::object(),Json params=Json::object(),const r2r_host_v1* host=nullptr)
        : config_(std::move(config)),params_(std::move(params)),host_(host?host:&local_host_) {
        local_host_={R2R_PRIMITIVE_ABI_VERSION,sizeof(r2r_host_v1),this,call,detail::release};
    }
    ~PrimitiveTest() { try { close(); } catch(...) {} }
    PrimitiveTest(const PrimitiveTest&)=delete;
    PrimitiveTest& operator=(const PrimitiveTest&)=delete;
    Json invoke(const Json& request=Json::object(),Json context=Json::object()) {
        if(closed_)throw std::logic_error("test instance is closed");
        if(!request.is_object())throw std::invalid_argument("request must be an object");
        start();
        context["params"]=params_;
        context["session_id"]=context.value("session_id",std::string("test"));
        context["step_id"]=context.value("step_id",std::string("call"));
        context["payload"]=request;
        auto text=context.dump();r2r_buffer_v1 output{};
        const int status=detail::Export<T>::invoke(&primitive_,host_,text.c_str(),&output);
        return outcome(status,output);
    }
    Json execute(Json context=Json::object()) {
        if(closed_)throw std::logic_error("test instance is closed");
        start();
        context["params"]=params_;
        context["session_id"]=context.value("session_id",std::string("test"));
        context["step_id"]=context.value("step_id",std::string("execute"));
        auto text=context.dump();r2r_buffer_v1 output{};
        const int status=detail::Export<T>::execute(&primitive_,host_,text.c_str(),&output);
        return outcome(status,output);
    }
    void cancel(bool value=true) { cancelled_=value; }
    void close() {
        if(closed_)return;
        closed_=true;
        if(!started_)return;
        std::exception_ptr error;
        try { primitive_.teardown();primitive_.release_exclusive_devices(); } catch(...) { error=std::current_exception(); }
        try { primitive_.cleanup(); } catch(...) { if(!error)error=std::current_exception(); }
        if(error)std::rethrow_exception(error);
    }
    T& primitive() { return primitive_; }
private:
    T primitive_;
    Json config_,params_;
    r2r_host_v1 local_host_{};
    const r2r_host_v1* host_;
    std::atomic<bool> cancelled_{false};
    bool started_=false,closed_=false;
    void start() {
        if(started_)return;
        started_=true;
        try { primitive_.init(params_);primitive_.config=config_;primitive_.configure(config_);primitive_.setup(); }
        catch(...) { auto error=std::current_exception();try { close(); } catch(...) {} std::rethrow_exception(error); }
    }
    static Json outcome(int status,r2r_buffer_v1 output) {
        std::string value;
        try { if(output.size)value.assign(reinterpret_cast<const char*>(output.data),output.size); }
        catch(...) { detail::release(output);throw; }
        detail::release(output);
        if(status<0)throw std::runtime_error(value);
        return Json::parse(value);
    }
    static int call(void* value,const char* operation,const char*,const uint8_t*,size_t,r2r_buffer_v1* output) noexcept {
        return detail::guard([&] {
            auto& self=*static_cast<PrimitiveTest*>(value);
            if(std::strcmp(operation,"cancelled")==0)detail::buffer(self.cancelled_?"1":"0",output);
            else if(std::strcmp(operation,"report_status")!=0)throw std::runtime_error("provide a test host for transport operations");
        },output);
    }
};
}
