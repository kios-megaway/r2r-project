#include "catch.hpp"
#include "r2r/core/python_process_pool.hpp"
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
#include <thread>

using namespace r2r::core;
namespace {
struct Environment {
    std::map<std::string,std::optional<std::string>> saved;
    void set(const std::string& key,const std::string& value) {
        if(!saved.count(key)){const char* current=getenv(key.c_str());saved[key]=current?std::optional<std::string>(current):std::nullopt;}
        setenv(key.c_str(),value.c_str(),1);
    }
    ~Environment(){for(const auto& value:saved)if(value.second)setenv(value.first.c_str(),value.second->c_str(),1);else unsetenv(value.first.c_str());}
};
}
TEST_CASE("Worker startup applies operator environment and process limits", "[worker_policy]") {
    char pattern[]="/tmp/r2r-worker-policy-XXXXXX";
    const std::filesystem::path root=mkdtemp(pattern), program=root/"probe.py", output=root/"result.json";
    {
        std::ofstream file(program);
        file<<"#!/usr/bin/python3\nimport json,os,resource\nfrom pathlib import Path\n"
            <<"Path("<<nlohmann::json(output.string()).dump()<<").write_text(json.dumps(dict(secret=os.getenv('R2R_TEST_SECRET'), kept=os.getenv('R2R_TEST_ALLOWED'), preload=os.getenv('LD_PRELOAD'), cxx_policy=os.getenv('R2R_CXX_RUNTIME'), limits=resource.getrlimit(resource.RLIMIT_NOFILE), no_new_privs='NoNewPrivs:\\t1' in Path('/proc/self/status').read_text())))\n";
    }
    chmod(program.c_str(),0700);
    Environment env;env.set("R2R_TEST_SECRET","must-not-leak");env.set("R2R_TEST_ALLOWED","ok");
    env.set("R2R_WORKER_ENV_ALLOWLIST","R2R_TEST_ALLOWED");env.set("R2R_WORKER_OPEN_FILES","32");
    env.set("R2R_WORKER_NO_NEW_PRIVS","1");
    env.set("LD_PRELOAD","libm.so.6");env.set("R2R_CXX_RUNTIME","bundled");
    PythonWorkerProcess worker;
    REQUIRE(worker.start(root.string(),0,"","",0,0,"",program.string()));
    for(int i=0;i<100 && !std::filesystem::exists(output);++i)std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(std::filesystem::exists(output));
    nlohmann::json result;std::ifstream(output)>>result;
    REQUIRE(result["secret"].is_null());REQUIRE(result["kept"]=="ok");
    REQUIRE(result["preload"]=="libm.so.6");REQUIRE(result["cxx_policy"]=="bundled");
    REQUIRE(result["limits"]==nlohmann::json::array({32,32}));REQUIRE(result["no_new_privs"]==true);
    worker.stop();
    env.set("R2R_WORKER_OPEN_FILES","invalid");
    REQUIRE_FALSE(worker.start(root.string(),0,"","",0,0,"",program.string()));
    std::filesystem::remove_all(root);
}
