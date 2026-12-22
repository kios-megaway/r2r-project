#include "catch.hpp"
#include "r2r/core/primitive_distribution.hpp"
#include "r2r/core/config_loader.hpp"
#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace r2r::core;
namespace fs = std::filesystem;
using Json = nlohmann::json;
namespace {
struct Fixture {
    fs::path root;
    PrimitiveCatalog source_catalog, target_catalog;
    PrimitiveDistribution source, target;
    PrimitiveDistributionOptions options;
    ExecutionResult package;
    int fetches=0;
    Fixture() : source(source_catalog,{},{}),
        target(target_catalog,[]{return std::vector<std::string>{"source"};},
               [this](const auto&,const auto&){++fetches;return package;}) {
        auto name=(fs::temp_directory_path()/"r2r-distribution-XXXXXX").string();
        root=::mkdtemp(name.data());fs::create_directories(root/"target");
        std::ofstream(root/"primitive.py")<<"import definitely_missing_distribution_dependency\n";
        CatalogEntry entry;
        entry.spec=PrimitiveSpec::from_json({{"id","R2R.Test.Distributed"},{"version","1.0.0"},
            {"author","tests"},{"lang","python"},{"summary","Distribution fixture"},
            {"args",Json::array()},{"inputs",Json::array()},{"outputs",Json::array()},
            {"waits",Json::array()},{"emits",Json::array()}});
        entry.spec.spec_declared=true;entry.resolved=true;entry.script_path=(root/"primitive.py").string();
        source_catalog.add_installed(entry);
        options.enabled=true;options.python_directories={{"",(root/"target").string()}};
        PoolEnvironment environment;environment.python_home=R2R_DISTRIBUTION_PYTHON_HOME;
        options.python_environments.push_back(environment);
        source.configure(options);target.configure(options);
        package=source.export_package({{"reference","R2R.Test.Distributed"}});
        REQUIRE(package.success);
    }
    ~Fixture(){std::error_code ec;fs::remove_all(root,ec);}
    ExecutionResult install(){return target.ensure("R2R.Test.Distributed@1.0.0");}
    void failed(const std::string& reason) {
        auto result=install();CHECK_FALSE(result.success);CHECK(result.data.dump().find(reason)!=std::string::npos);
        CHECK_FALSE(target_catalog.contains("R2R.Test.Distributed"));
        CHECK_FALSE(fs::exists(root/"target/R2R_Test_Distributed.py"));
        for(const auto& entry:fs::directory_iterator(root/"target"))
            CHECK(entry.path().filename().string().find(".r2r-distribute-")!=0);
    }
};
}

TEST_CASE("Primitive distribution validates export identity and opt-in", "[distribution]") {
    Fixture fixture;
    CHECK(fixture.package.blobs.size()==1);
    CHECK(fixture.package.data["reference"]=="R2R.Test.Distributed@1.0.0");
    CHECK(fixture.package.data["spec"]["author"]=="tests");
    CHECK_FALSE(fixture.source.export_package({{"reference","R2R.Test.Distributed@2.0.0"}}).success);
    CHECK_FALSE(fixture.source.export_package({{"reference","../escape"}}).success);
    CHECK_FALSE(fixture.source.export_package({{"reference","R2R.Core.TaskService"}}).success);
    fixture.options.enabled=false;fixture.target.configure(fixture.options);
    CHECK_FALSE(fixture.install().success);CHECK(fixture.fetches==0);
    fixture.source.configure(fixture.options);
    CHECK_FALSE(fixture.source.export_package({{"reference","R2R.Test.Distributed"}}).success);
}

TEST_CASE("Primitive transfer rejects malformed or incompatible payloads before publication", "[distribution]") {
    Fixture fixture;
    SECTION("traversal") {fixture.package.data["files"][0]["path"]="../escape";fixture.failed("unsafe");}
    SECTION("absolute path") {fixture.package.data["files"][0]["path"]="/tmp/escape";fixture.failed("unsafe");}
    SECTION("credential") {fixture.package.data["files"][0]["path"]=".env";fixture.failed("unsafe");}
    SECTION("checksum") {fixture.package.blobs[0].data[0]^=1;fixture.failed("checksum");}
    SECTION("size") {fixture.package.data["files"][0]["size"]=1;fixture.failed("size differs");}
    SECTION("total") {fixture.package.data["total_bytes"]=1;fixture.failed("total size");}
    SECTION("file count") {fixture.package.blobs.clear();fixture.failed("file count");}
    SECTION("version") {fixture.package.data["spec"]["version"]="2.0.0";fixture.failed("version differs");}
    SECTION("platform") {fixture.package.data["binary"]=true;fixture.package.data["platform"]["architecture"]="other";fixture.failed("platform");}
    SECTION("size limit") {fixture.options.max_bytes=1;fixture.target.configure(fixture.options);fixture.failed("byte limit");}
    SECTION("environment") {fixture.package.data["spec"]["environment"]="missing";fixture.package.data["environment"]="missing";fixture.failed("not configured");}
    SECTION("missing dependencies") {fixture.failed("probe failed");}
    SECTION("existing version") {
        std::ofstream(fixture.root/"target/R2R_Test_Distributed.py")<<"existing";
        std::ofstream(fixture.root/"target/R2R_Test_Distributed@1.0.0.py")<<"existing release";
        auto result=fixture.install();CHECK_FALSE(result.success);
        CHECK(result.data.dump().find("already exists")!=std::string::npos);
        CHECK(fs::file_size(fixture.root/"target/R2R_Test_Distributed.py")==8);
    }
    SECTION("author contract") {
        auto contract=fixture.package.data["spec"];contract["author"]="someone_else";
        auto result=fixture.target.ensure("R2R.Test.Distributed",{{"version","1.0.0"},{"contract",contract}});
        CHECK_FALSE(result.success);CHECK(result.data.dump().find("primitive-contract-mismatch")!=std::string::npos);
    }
}

TEST_CASE("Primitive export refuses links and credentials in Python packages", "[distribution]") {
    Fixture fixture;
    auto directory=fixture.root/"package";fs::create_directories(directory);
    fs::rename(fixture.root/"primitive.py",directory/"__init__.py");
    PrimitiveCatalog catalog;
    auto entry=fixture.source_catalog.list().front();entry.script_path=(directory/"__init__.py").string();
    catalog.add_installed(entry);PrimitiveDistribution source(catalog,{},{});source.configure(fixture.options);
    SECTION("symlink") {fs::create_symlink("/etc/hosts",directory/"linked");}
    SECTION("secret") {std::ofstream(directory/"project.tokens.json")<<"secret";}
    CHECK_FALSE(source.export_package({{"reference","R2R.Test.Distributed"}}).success);
}

TEST_CASE("Primitive distribution limits are validated during configuration loading", "[distribution]") {
    Fixture fixture;
    auto file=fixture.root/"config.yaml";
    auto load=[&](const std::string& options) {
        std::ofstream(file)<<"extensions:\n  primitive_distribution: "<<options<<"\n";
        return RuntimeConfig::load(file.string());
    };
    CHECK_FALSE(load("{}").extensions.primitive_distribution.enabled);
    CHECK(load("{enabled: true, max_bytes: 1000, max_files: 10, max_peers: 2}").extensions.primitive_distribution.max_bytes==1000);
    CHECK_THROWS(load("{max_bytes: -1}"));CHECK_THROWS(load("{max_files: 4097}"));
    CHECK_THROWS(load("{max_peers: 0}"));CHECK_THROWS(load("true"));
}

TEST_CASE("Versioned export uses the exact installed path before the default release", "[distribution]") {
    Fixture fixture;
    auto entry=fixture.source_catalog.list().front();
    entry.reference="R2R.Test.Distributed@1.0.0";
    entry.script_path=(fixture.root/"release.py").string();
    std::ofstream(entry.script_path)<<"versioned implementation\n";
    fixture.source_catalog.add_installed(entry);
    auto result=fixture.source.export_package({{"reference",entry.reference}});
    REQUIRE(result.success);REQUIRE(result.blobs.size()==1);
    CHECK(std::string(result.blobs[0].data.begin(),result.blobs[0].data.end())=="versioned implementation\n");
    result=fixture.source.export_package({{"reference","R2R.Test.Distributed"}});
    REQUIRE(result.success);
    CHECK(std::string(result.blobs[0].data.begin(),result.blobs[0].data.end()).find("missing_distribution_dependency")!=std::string::npos);
}

TEST_CASE("Primitive distribution applies model checks to installed and incoming code", "[distribution][robot]") {
    Fixture f;
    SECTION("already installed") {
        auto entry = f.source_catalog.list().at(0);
        entry.spec.compatible = {{"Unitree", "G1"}};
        f.target_catalog.add_installed(entry);
        auto result = f.install();
        REQUIRE_FALSE(result.success);
        REQUIRE(result.message.find("robot-model-incompatible") != std::string::npos);
        REQUIRE(f.fetches == 0);
    }
    SECTION("incoming package") {
        f.package.data["spec"]["compatible"] = Json::array({{{"vendor", "Unitree"}, {"product", "G1"}}});
        f.failed("robot-model-incompatible");
        REQUIRE(f.fetches == 1);
    }
}
