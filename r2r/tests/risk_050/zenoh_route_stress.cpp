// Native-only regression: overlapping routes, repeated peer teardown, verify
// actual publish/query delivery after churn (not just "did not crash").
#include <zenoh.hxx>
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>
namespace z=zenoh;
int main(int argc,char**argv) {
    int rounds=argc>1?std::stoi(argv[1]):120;
    std::atomic<int> samples{0},queries{0},failures{0};
    z::Config cfg;cfg.insert_json("mode","\"peer\"");cfg.insert_json("listen/endpoints","[\"tcp/127.0.0.1:35890\"]");
    auto held=z::expect(z::open(std::move(cfg)));
    auto hs=z::expect(held.declare_subscriber("r2r/risk/**",[&](const z::Sample&){++samples;}));
    auto hq=z::expect(held.declare_queryable("r2r/risk/**",[](const z::Query&q){q.reply(q.get_keyexpr(),"pong");}));
    auto query=[&](z::Session& session) {
        z::GetOptions opt;opt.set_timeout_ms(1500);opt.set_consolidation(z::ConsolidationMode::Z_CONSOLIDATION_MODE_NONE);
        auto [send,recv]=z::reply_fifo_new(16);session.get("r2r/risk/ping","",std::move(send),opt);
        bool got=false;z::Reply reply(nullptr);
        for (;;) {recv(reply);if(!reply.check())break;if(!reply.is_ok())continue;
            auto v=reply.get();if(auto* s=std::get_if<z::Sample>(&v)) if(s->get_payload().as_string_view()=="pong")got=true;
        }
        if(got)++queries;else ++failures;
    };
    std::vector<std::thread> churn;
    for(int thread=0;thread<3;++thread)churn.emplace_back([&,thread] {
        for(int i=0;i<rounds;++i) {
            z::Config c;c.insert_json("mode","\"peer\"");c.insert_json("connect/endpoints","[\"tcp/127.0.0.1:35890\"]");
            auto session=z::expect(z::open(std::move(c)));
            auto s=z::expect(session.declare_subscriber("r2r/risk/**",[](const z::Sample&){}));
            auto q=z::expect(session.declare_queryable("r2r/risk/**",[](const z::Query&q){q.reply(q.get_keyexpr(),"pong");}));
            session.put("r2r/risk/data","live");query(session);
            if(i%20==0)std::cout<<"thread="<<thread<<" round="<<i<<std::endl;
        }
    });
    for(auto&thread:churn)thread.join();query(held);
    std::cout<<"samples="<<samples<<" queries="<<queries<<" failures="<<failures<<std::endl;
    return failures==0 && queries==3*rounds+1 && samples>=3*rounds ? 0:2;
}
