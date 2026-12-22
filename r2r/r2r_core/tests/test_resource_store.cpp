#include "catch.hpp"
#include "r2r/core/resource_store.hpp"
#include "r2r/core/daemon_protocol.hpp"
#include <r2r/resources.hpp>
#include <fstream>
#include <unistd.h>
using namespace r2r::core;
namespace fs=std::filesystem;
namespace {
struct Fixture {
    fs::path root=fs::temp_directory_path()/("r2r-resource-store-test-"+std::to_string(getpid()));
    Fixture(){fs::remove_all(root);fs::create_directories(root/"source/files");
        std::ofstream(root/"source/files/weights.json")<<"{\"scale\":2}";
        std::ofstream(root/"source/resource.json")<<R"({"schema_version":"r2r.resource.v1","id":"mock","kind":"weights","version":"1","uri":"bundle://files/weights.json","loader":"json"})";
    }
    ~Fixture(){fs::remove_all(root);}
};
}
TEST_CASE("resource packages are immutable snapshots with content identity", "[resource_store]") {
    Fixture f; ResourceStore store(f.root/"store");
    auto first=store.import_package(f.root/"source","import1");
    REQUIRE(first["package_id"].get<std::string>().size()==64);
    REQUIRE_FALSE(first["already_exists"].get<bool>());
    REQUIRE(store.get(first["package_id"])["descriptor"].contains("sha256"));
    REQUIRE(store.import_package(f.root/"source","import1")["already_exists"].get<bool>());
    std::ofstream(f.root/"source/files/weights.json")<<"{\"scale\":3}";
    REQUIRE_THROWS_AS(store.import_package(f.root/"source","import1"),ResourceStoreError);
    auto second=store.import_package(f.root/"source","import2");
    REQUIRE(first["package_id"]!=second["package_id"]);
    REQUIRE(store.list()["total"]==2);
    REQUIRE(store.list(1,1)["items"].size()==1);
    REQUIRE_THROWS_AS(store.get("../source"),ResourceStoreError);
    REQUIRE_THROWS_AS(store.list(0,101),ResourceStoreError);
    REQUIRE(store.list(99)["items"].empty());
    const auto previous=std::getenv("R2R_RESOURCE_STORE");
    const std::string saved=previous?previous:"";
    setenv("R2R_RESOURCE_STORE",(f.root/"store").c_str(),1);
    {
        auto spec=r2r::resources::ResourceSpec::from_reference(first["reference"]);
        r2r::resources::ResourceManager manager(f.root);
        auto lease=manager.acquire(spec);
        REQUIRE(lease.value<json>()["scale"]==2);
        lease.close();manager.close();
    }
    if(previous)setenv("R2R_RESOURCE_STORE",saved.c_str(),1);else unsetenv("R2R_RESOURCE_STORE");
}
TEST_CASE("resource import rejects incomplete packages, symlinks and invalid integrity", "[resource_store]") {
    Fixture f;ResourceStore store(f.root/"store");
    fs::create_symlink("weights.json",f.root/"source/files/link");
    REQUIRE_THROWS_AS(store.import_package(f.root/"source","symlink"),ResourceStoreError);
    fs::remove(f.root/"source/files/link");
    auto descriptor=json::parse(std::ifstream(f.root/"source/resource.json"));
    descriptor["sha256"]=std::string(64,'0');
    std::ofstream(f.root/"source/resource.json")<<descriptor.dump();
    REQUIRE_THROWS(store.import_package(f.root/"source","corrupt"));
    REQUIRE(store.list()["total"]==0);
    descriptor.erase("sha256");descriptor["uri"]="file:///etc/passwd";
    std::ofstream(f.root/"source/resource.json")<<descriptor.dump();
    REQUIRE_THROWS_AS(store.import_package(f.root/"source","external"),ResourceStoreError);
    REQUIRE_THROWS_AS(store.import_package(f.root/"source","bad/id"),ResourceStoreError);
}
TEST_CASE("daemon responses use one envelope and preserve legacy data", "[api_protocol]") {
    auto ok=DaemonResponse::ok("ready",{{"generation",2}});ok.request_id="query_1";
    auto value=json::parse(ok.serialize());
    REQUIRE(value["schema_version"]=="r2r.api.response.v1");
    REQUIRE(value["request_id"]=="query_1");
    REQUIRE(value["error"].is_null());
    REQUIRE(value["data"]["generation"]==2);
    auto rejected=DaemonResponse::ok("management",{{"accepted",false},{"code","REVISION_CONFLICT"}}).document();
    REQUIRE(rejected["success"]==false);
    REQUIRE(rejected["error"]["code"]=="REVISION_CONFLICT");
    auto failure=DaemonResponse::error("busy",json::object(),"STORE_BUSY").document();
    REQUIRE(failure["error"]["retryable"]==true);
    REQUIRE_THROWS(DaemonCommand::deserialize(R"({"command":"status","params":[]})"));
    REQUIRE(DaemonCommand::deserialize(R"({"command":"status","request_id":"abc"})").request_id=="abc");
}
