// Standalone reproducer: only Zenoh 0.11 C++/C binding, no R2R core/Python.
#include <zenoh.hxx>
#include <chrono>
#include <thread>
#include <iostream>
#include <string>
#include <unistd.h>
namespace z = zenoh;
int main(int argc,char** argv) {
    std::string role=argc>1?argv[1]:"churn";
    int rounds=argc>2?std::stoi(argv[2]):100;
    std::string isolation=argc>3?argv[3]:"default";
    std::string endpoint=argc>4?argv[4]:"";
    for(int n=0;n<(role=="hold"?1:rounds);++n){
        std::cout<<"pid="<<getpid()<<" open="<<n<<" role="<<role<<" isolation="<<isolation<<std::endl;
        z::Config cfg;
        cfg.insert_json("mode",isolation=="client" && role!="hold"?"\"client\"":"\"peer\"");
        if(isolation=="explicit" || isolation=="client") cfg.insert_json("scouting/multicast/enabled","false");
        if(isolation=="isolated") {
            cfg.insert_json("scouting/multicast/enabled","false");
            cfg.insert_json("scouting/gossip/enabled","false");
        }
        if(!endpoint.empty()) cfg.insert_json(role=="hold"?"listen/endpoints":"connect/endpoints",("[\""+endpoint+"\"]").c_str());
        auto sess=z::expect(z::open(std::move(cfg)));
        auto sub=z::expect(sess.declare_subscriber("r2r/risk/**",[](const z::Sample&){}));
        auto q=z::expect(sess.declare_queryable("r2r/risk/**",[](const z::Query& query){query.reply(query.get_keyexpr(),"pong");}));
        for(int j=0;j<(role=="hold"?rounds*20:10);++j){
            sess.put(("r2r/risk/data/"+std::to_string(getpid())+"/"+std::to_string(n)).c_str(),"hello");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::cout<<"pid="<<getpid()<<" closing="<<n<<std::endl;
    }
    std::cout<<"DONE"<<std::endl;
}
