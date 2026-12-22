#include <catch.hpp>
#include "r2r/collab/operation_observation.hpp"
#include "r2r/collab/task_journal.hpp"
#include "r2r/core/primitive_spec.hpp"
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
using nlohmann::json;
using namespace r2r::collab;
namespace {
json plan() {
    return json::parse(R"({"steps":[
      {"step_id":"pick","action":"Pick","background":true,"params":{"channel":"ops"}},
      {"step_id":"verify","action":"Verify","background":true,"params":{"channel":"ops"}},
      {"step_id":"coordinator","action":"R2R.Core.OperationPipeline","background":true,
       "params":{"record_business":true,"channel":"ops","steps":[{"step_id":"pick","milestone":"verify"}]}}
    ]})");
}
auto lookup = [](const std::string&) { return std::string("r2r.operation.v1"); };
struct Temp {
    std::filesystem::path root;
    Temp() { char p[] = "/tmp/r2r-observations-XXXXXX"; root = mkdtemp(p); std::filesystem::create_directory(root/"sess"); }
    ~Temp() { std::filesystem::remove_all(root); }
};
json record(size_t sequence, const json& source) {
    return {{"schema_version","r2r.observation.v1"}, {"session_id","sess"},
            {"coordinator_step_id","coordinator"}, {"channel","ops"}, {"reporter_instance_id","epoch"},
            {"source_seq",sequence}, {"source_timestamp_ms",uint64_t(1000)},
            {"payload", sequence == 1 ? json{{"scope","source"},{"status","SOURCE_REGISTERED"},
                 {"operation_protocol","r2r.operation.v1"},{"steps",source["steps"]}}
             : json{{"schema_version","r2r.operation.v1"},{"session_id","sess"}, {"scope","request"},
                    {"status","ACCEPTED"},{"request_id","order"},{"event_id",std::string(64,'a')}}}};
}
void write(const std::filesystem::path& path, const std::string& raw) {
    std::ofstream(path) << raw; chmod(path.c_str(),0600);
}
}
TEST_CASE("managed operation compilation is opt in and protocol checked", "[observation]") {
    auto p=plan(); auto sources=managed_operation_sources(p,lookup);
    REQUIRE(sources.size()==1);
    REQUIRE(sources[0]["steps"][0]["milestone"]=="verify");
    REQUIRE_THROWS(managed_operation_sources(p,[](const std::string&){return std::string();}));
    p["steps"][2]["params"].erase("record_business");
    REQUIRE(managed_operation_sources(p,{}).empty());
    p["steps"][2]["params"]["record_business"]="true";
    REQUIRE_THROWS(managed_operation_sources(p,lookup));
    auto spec=r2r::core::PrimitiveSpec::from_json({{"operation_protocol","r2r.operation.v1"}});
    REQUIRE(spec.to_json()["operation_protocol"]=="r2r.operation.v1");
    REQUIRE_FALSE(r2r::core::PrimitiveSpec::stub("legacy","python").to_json().contains("operation_protocol"));
}
TEST_CASE("managed operation references cannot alias actors or cross channels", "[observation]") {
    auto p=plan();
    SECTION("missing") {p["steps"][2]["params"]["steps"][0]["step_id"]="absent";}
    SECTION("wrong channel") {p["steps"][0]["params"]["channel"]="other";}
    SECTION("not background") {p["steps"][0]["background"]=false;}
    SECTION("duplicate step id") {p["steps"].push_back(p["steps"][0]);}
    SECTION("coordinator used as actor") {p["steps"][2]["params"]["steps"][0]["step_id"]="coordinator";}
    SECTION("shared verifier") {p["steps"][2]["params"]["steps"].push_back("verify");}
    SECTION("reinject") {p["reinject"]=true;}
    SECTION("unsafe id") {p["steps"][2]["step_id"]="../bad";}
    SECTION("legacy channel conflict") {auto legacy=p["steps"][2];legacy["step_id"]="other";legacy["params"].erase("record_business");p["steps"].push_back(legacy);}
    REQUIRE_THROWS(managed_operation_sources(p,lookup));
}
TEST_CASE("business queries are bounded frozen-prefix reads, not status writes", "[observation]") {
    Temp t; auto sources=managed_operation_sources(plan(),lookup);
    auto path=t.root/"sess/coordinator.observations.jsonl";
    write(path,record(1,sources[0]).dump()+"\n"+record(2,sources[0]).dump()+"\n");
    auto first=read_business_page(t.root,"sess",sources,{{"business_limit",1}});
    REQUIRE(first["observations"].size()==1); REQUIRE(first["from_start"]==true);
    REQUIRE_FALSE(first["next_cursor"].is_null());
    // The next page excludes appends after the first snapshot.
    std::ofstream(path,std::ios::app)<<record(3,sources[0]).dump()<<"\n";
    auto next=read_business_page(t.root,"sess",sources,{{"business_cursor",first["next_cursor"]}});
    REQUIRE(next["observations"].size()==1);REQUIRE(next["snapshot_complete"]==true);
    REQUIRE(next["observations"][0]["source_seq"]==2);
    REQUIRE_THROWS(read_business_page(t.root,"sess",sources,{{"business_coordinator_step_id","../secret"}}));
    REQUIRE_THROWS(read_business_page(t.root,"sess",sources,{{"business_limit",201}}));
    REQUIRE_THROWS(read_business_page(t.root,"sess",sources,{{"business_limit",true}}));
    REQUIRE_THROWS(read_business_page(t.root,"sess",sources,{{"business_request_id","order"}}));
}
TEST_CASE("unsafe or truncated sources never appear complete", "[observation]") {
    Temp t;auto sources=managed_operation_sources(plan(),lookup);auto path=t.root/"sess/coordinator.observations.jsonl";
    SECTION("partial tail") {
        write(path,record(1,sources[0]).dump()+"\n{\"partial\":");
        auto page=read_business_page(t.root,"sess",sources,{});
        REQUIRE(page["integrity"]=="incomplete");REQUIRE(page["observations"].size()==1);
    }
    SECTION("wrong registration") {
        auto r=record(1,sources[0]);r["channel"]="wrong";write(path,r.dump()+"\n");
        REQUIRE(read_business_page(t.root,"sess",sources,{})["integrity"]=="incomplete");
    }
    SECTION("symlink file") {
        write(t.root/"private",record(1,sources[0]).dump()+"\n");std::filesystem::create_symlink(t.root/"private",path);
        REQUIRE(read_business_page(t.root,"sess",sources,{})["observations"].empty());
    }
    SECTION("symlink directory") {
        std::filesystem::create_directory_symlink(t.root,t.root/"alias");
        REQUIRE(read_business_page(t.root/"alias","sess",sources,{})["observations"].empty());
    }
    SECTION("insecure mode") {
        write(path,record(1,sources[0]).dump()+"\n");chmod(path.c_str(),0644);
        REQUIRE(read_business_page(t.root,"sess",sources,{})["observations"].empty());
    }
    SECTION("duplicate json key") {
        auto raw=record(1,sources[0]).dump();raw.insert(1,"\"source_seq\":2,");write(path,raw+"\n");
        REQUIRE(read_business_page(t.root,"sess",sources,{})["integrity"]=="incomplete");
    }
}
TEST_CASE("business registration survives journal reload without changing summary", "[observation]") {
    Temp t;auto source=managed_operation_sources(plan(),lookup)[0];
    TaskEvent compiled;compiled.session_id="sess";compiled.status="COMPILATION_COMPLETED";
    compiled.result=json::array({{{"step_id","coordinator"},{"business_source",source}}});
    TaskJournal journal;journal.set_log_dir(t.root);journal.append(compiled);
    auto before=journal.get_session("sess")->to_json();
    REQUIRE(journal.business_sources("sess").size()==1);
    REQUIRE(journal.get_session("sess")->to_json()==before);
    TaskJournal reloaded;reloaded.set_log_dir(t.root);
    REQUIRE(reloaded.business_sources("sess")==journal.business_sources("sess"));
}

TEST_CASE("runtime overrides are validated against effective operation configuration", "[observation]") {
    auto p=plan();p["steps"][2]["params"].erase("record_business");
    REQUIRE(managed_operation_sources(p,lookup).empty());
    REQUIRE(managed_operation_sources(p,lookup,{{"record_business",true}}).size()==1);
    REQUIRE_THROWS(managed_operation_sources(p,lookup,{{"record_business",true},{"steps",json::array({"absent"})}}));
    auto source=managed_operation_sources(p,lookup,{{"record_business",true},{"channel","changed"}});
    REQUIRE(source[0]["channel"]=="changed");
}
