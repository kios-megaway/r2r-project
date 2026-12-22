#include "catch.hpp"
#include <r2r/resources.hpp>
#include <future>
#include <unistd.h>
using namespace r2r::resources;
namespace {
struct Fixture {
    fs::path root=fs::temp_directory_path()/("r2r-resource-"+std::to_string(::getpid())+"-"+
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Fixture() {fs::create_directories(root);std::ofstream(root/"a.json")<<"{\"weight\":2}";std::ofstream(root/"b.json")<<"{\"weight\":3}";}
    ~Fixture() {fs::remove_all(root);}
    Json spec(std::string name="a") const {
        return {{"schema_version","r2r.resource.v1"},{"id",name},{"kind","mock-model"},{"version","1"},
            {"uri","package://"+name+".json"},{"loader","test"}};
    }
};
struct Counting final : ResourceLoader {
    std::vector<std::string> loads,unloads;
    bool fail=false,fail_unload=false,mutate=false;
    std::function<void()> loading;
    std::any load(const ResolvedResource& resource,const ResourceContext& context) override {
        loads.push_back(resource.spec.id());if(loading) loading();context.check_cancelled();
        if(fail) throw std::runtime_error("load failure");
        if(mutate) std::ofstream(resource.path)<<"changed";
        return resource.spec.id();
    }
    void unload(std::any& value) override {unloads.push_back(std::any_cast<std::string>(value));if(fail_unload) throw std::runtime_error("unload failure");}
};
}
TEST_CASE("resource SHA-256 matches standard vectors", "[resources]") {
    REQUIRE(detail::sha256("")=="e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    REQUIRE(detail::sha256("abc")=="ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    REQUIRE(detail::sha256(std::string(1000000,'a'))=="cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}
TEST_CASE("leases pin entries and resource switching evicts only idle values", "[resources]") {
    Fixture fixture;auto loader=std::make_shared<Counting>();ResourceManager manager(fixture.root,1);
    manager.register_loader("test",loader);
    auto a=manager.acquire(fixture.spec());auto b=manager.acquire(fixture.spec());
    REQUIRE(a.key()==b.key());REQUIRE(loader->loads.size()==1);
    REQUIRE(manager.snapshot()["entries"][0]["refs"]==2);
    REQUIRE_THROWS_AS(manager.acquire(fixture.spec("b")),ResourceBusy);
    a.close();b.close();
    REQUIRE_THROWS_AS(a.value<std::string>(),ResourceClosed);
    auto next=manager.acquire(fixture.spec("b"));REQUIRE(loader->unloads==std::vector<std::string>{"a"});
    manager.close();REQUIRE(next.value<std::string>()=="b");
    REQUIRE_THROWS_AS(manager.acquire(fixture.spec()),ResourceClosed);
    next.close();REQUIRE(loader->unloads==std::vector<std::string>{"a","b"});
}
TEST_CASE("resource cache distinguishes content options versions and evicts LRU", "[resources]") {
    Fixture fixture;auto loader=std::make_shared<Counting>();ResourceManager manager(fixture.root,2);
    manager.register_loader("test",loader);
    auto a=manager.acquire(fixture.spec());auto first_key=a.key();a.close();
    {auto b=manager.acquire(fixture.spec("b"));}
    {auto a2=manager.acquire(fixture.spec());REQUIRE(a2.key()==first_key);}
    auto changed=fixture.spec();changed["options"]={{"device","cpu"}};
    {auto c=manager.acquire(changed);REQUIRE(c.key()!=first_key);}
    REQUIRE(loader->unloads==std::vector<std::string>{"b"});
    std::ofstream(fixture.root/"a.json")<<"{\"weight\":9}";
    {auto c=manager.acquire(fixture.spec());REQUIRE(c.key()!=first_key);}
}
TEST_CASE("resource failures clean returned values and allow load retry", "[resources]") {
    Fixture fixture;auto loader=std::make_shared<Counting>();ResourceManager manager(fixture.root);
    manager.register_loader("test",loader);loader->fail=true;
    REQUIRE_THROWS_AS(manager.acquire(fixture.spec()),ResourceLoadError);
    REQUIRE(manager.snapshot()["entries"].empty());
    loader->fail=false;loader->mutate=true;
    REQUIRE_THROWS_AS(manager.acquire(fixture.spec()),ResourceIntegrityError);
    REQUIRE(loader->unloads==std::vector<std::string>{"a"});
    loader->mutate=false;{auto a=manager.acquire(fixture.spec());}
    REQUIRE(manager.clear_idle()==1);
}
TEST_CASE("failed resource unload prevents further admission", "[resources]") {
    Fixture fixture;auto loader=std::make_shared<Counting>();ResourceManager manager(fixture.root,1);
    manager.register_loader("test",loader);{auto a=manager.acquire(fixture.spec());}
    loader->fail_unload=true;
    REQUIRE_THROWS_AS(manager.acquire(fixture.spec("b")),ResourceCleanupError);
    REQUIRE(manager.snapshot()["unload_failed"]==true);
    REQUIRE_THROWS_AS(manager.acquire(fixture.spec()),ResourceCleanupError);
}
TEST_CASE("resource resolver supports handles without files", "[resources]") {
    struct Resolver : ResourceResolver {
        ResolvedResource resolve(const ResourceSpec& spec,const ResourceContext&) override {return {spec,"device-123-revision-2",{},123};}
    };
    struct Loader : ResourceLoader {
        std::any load(const ResolvedResource& resource,const ResourceContext&) override {return std::any_cast<int>(resource.data);}
    };
    Fixture fixture;ResourceManager manager(fixture.root);
    manager.register_resolver("device",std::make_shared<Resolver>());manager.register_loader("device",std::make_shared<Loader>());
    auto spec=fixture.spec();spec["uri"]="device://camera/123";spec["loader"]="device";spec["kind"]="camera";
    auto lease=manager.acquire(spec);REQUIRE(lease.value<int>()==123);
}
TEST_CASE("resource cancellation and close during loading discard returned values", "[resources]") {
    Fixture fixture;auto loader=std::make_shared<Counting>();bool cancelled=false;
    ResourceManager manager(fixture.root,2,0,[&]{return cancelled;});manager.register_loader("test",loader);
    loader->loading=[&]{cancelled=true;};
    REQUIRE_THROWS_AS(manager.acquire(fixture.spec()),ResourceCancelled);
    cancelled=false;loader->loading=[&]{manager.close();};
    REQUIRE_THROWS_AS(manager.acquire(fixture.spec()),ResourceClosed);
    REQUIRE(loader->unloads==std::vector<std::string>{"a"});
}
TEST_CASE("resource misses coalesce and recursive loading is rejected", "[resources]") {
    Fixture fixture;auto loader=std::make_shared<Counting>();ResourceManager manager(fixture.root);
    manager.register_loader("test",loader);
    std::promise<void> entered,proceed;auto permission=proceed.get_future().share();
    loader->loading=[&]{entered.set_value();permission.wait();};
    auto first=std::async(std::launch::async,[&]{return manager.acquire(fixture.spec());});
    entered.get_future().wait();
    auto second=std::async(std::launch::async,[&]{return manager.acquire(fixture.spec());});
    proceed.set_value();auto a=first.get();auto b=second.get();
    REQUIRE(a.key()==b.key());REQUIRE(loader->loads.size()==1);
    a.close();b.close();manager.clear_idle();
    loader->loading=[&]{manager.acquire(fixture.spec("b"));};
    REQUIRE_THROWS_AS(manager.acquire(fixture.spec()),ResourceConfigError);
}
TEST_CASE("file resources check digests package containment and manifests", "[resources]") {
    Fixture fixture;ResourceManager manager(fixture.root);
    auto spec=fixture.spec();spec["loader"]="json";
    {auto a=manager.acquire(spec);REQUIRE(a.value<Json>()["weight"]==2);}
    spec["sha256"]=std::string(64,'0');REQUIRE_THROWS_AS(manager.acquire(spec),ResourceIntegrityError);spec.erase("sha256");
    for(auto uri:{"package://../escape","package:///a.json","file://remote/file","package://a.json?x=1","package://%2e%2e/escape"}) {
        spec["uri"]=uri;REQUIRE_THROWS_AS(manager.acquire(spec),ResourceConfigError);
    }
    fs::create_directory(fixture.root/"bundle");std::ofstream(fixture.root/"bundle/weights")<<"abc";
    auto descriptor=fixture.spec();descriptor["uri"]="package://bundle";descriptor["loader"]="test";
    descriptor["files"]={{"weights",detail::sha256("abc")}};
    auto loader=std::make_shared<Counting>();manager.register_loader("test",loader);
    {auto a=manager.acquire(descriptor);REQUIRE(a.fingerprint()==detail::sha256(Json::array({Json::array({"weights",detail::sha256("abc")})}).dump()));}
    fs::create_symlink(fixture.root/"a.json",fixture.root/"bundle/link");
    REQUIRE_THROWS_AS(manager.acquire(descriptor),ResourceConfigError);
}
TEST_CASE("Python and C++ share the resource descriptor contract", "[resources]") {
    std::ifstream input(R2R_RESOURCE_CONTRACT_PATH);auto cases=Json::parse(input);
    for(const auto& item:cases) {
        INFO(item.at("name").get<std::string>());
        if(item.at("valid").get<bool>()) REQUIRE_NOTHROW(ResourceSpec(item.at("document")));
        else REQUIRE_THROWS_AS(ResourceSpec(item.at("document")),ResourceConfigError);
    }
}

TEST_CASE("resource descriptors load from files with typed errors", "[resources]") {
    Fixture fixture;
    REQUIRE_THROWS_AS(ResourceSpec::from_file(fixture.root/"missing.json"),ResourceConfigError);
    std::ofstream(fixture.root/"resource.json")<<"not-json";
    REQUIRE_THROWS_AS(ResourceSpec::from_file(fixture.root/"resource.json"),ResourceConfigError);
    std::ofstream(fixture.root/"resource.json")<<fixture.spec().dump()<<" {}";
    REQUIRE_THROWS_AS(ResourceSpec::from_file(fixture.root/"resource.json"),ResourceConfigError);
    std::ofstream(fixture.root/"resource.json")<<fixture.spec().dump();
    REQUIRE(ResourceSpec::from_file(fixture.root/"resource.json").id()=="a");
}

TEST_CASE("bundle descriptors are reusable and relocatable across primitive roots", "[resources]") {
    Fixture fixture;
    auto document=fixture.spec();document["uri"]="bundle://a.json";document["loader"]="json";
    auto descriptor=fixture.root/"resource.json";
    std::ofstream(descriptor)<<document.dump();
    auto spec=ResourceSpec::from_file(descriptor);
    ResourceManager first(fixture.root/"primitive-a"),second(fixture.root/"primitive-b");
    auto a=first.acquire(spec),b=second.acquire(ResourceSpec::from_file(descriptor));
    REQUIRE(a.value<Json>()==b.value<Json>());
    REQUIRE(a.value<Json>()["weight"]==2);
    REQUIRE(a.key()==b.key());
    REQUIRE(a.fingerprint()==b.fingerprint());
    auto moved=fixture.root/"moved";fs::create_directory(moved);
    fs::copy_file(fixture.root/"a.json",moved/"payload #%.json");
    document["uri"]="bundle://payload%20%23%25.json";
    std::ofstream(moved/"resource.json")<<document.dump();
    auto relocated=second.acquire(ResourceSpec::from_file(moved/"resource.json"));
    REQUIRE(relocated.value<Json>()==a.value<Json>());
}
TEST_CASE("bundle descriptors reject escapes and preserve package URI meaning", "[resources]") {
    Fixture fixture;
    auto descriptor=fixture.root/"resource.json";
    auto document=fixture.spec();
    fs::create_symlink(fixture.root.parent_path()/"outside-bundle",fixture.root/"escape");
    for(auto uri:{"bundle://../outside","bundle:///absolute","bundle://%2e%2e/outside",
                  "bundle://escape","bundle://a.json?x=1","bundle://a.json#x","bundle:relative"}) {
        document["uri"]=uri;std::ofstream(descriptor)<<document.dump();
        INFO(uri);
        REQUIRE_THROWS_AS(ResourceSpec::from_file(descriptor),ResourceConfigError);
    }
    document["uri"]="package://assets/config.json";std::ofstream(descriptor)<<document.dump();
    REQUIRE(ResourceSpec::from_file(descriptor).uri()=="package://assets/config.json");
}
