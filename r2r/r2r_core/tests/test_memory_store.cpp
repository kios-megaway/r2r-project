#include "catch.hpp"
#include <r2r/core/memory_store.hpp>
#include <filesystem>
#include <thread>
#include <atomic>
#include <unistd.h>

using r2r::core::MemoryStore;
using r2r::core::MemoryError;
using Json=nlohmann::json;

TEST_CASE("Memory persists versioned turns, deduplicates commits, and rejects stale writers", "[memory]") {
    const auto path=(std::filesystem::temp_directory_path()/ ("r2r-memory-"+std::to_string(getpid())+".sqlite3")).string();
    std::filesystem::remove(path);std::filesystem::remove(path+"-wal");std::filesystem::remove(path+"-shm");
    Json opened;
    {
        MemoryStore store(path);
        opened=store.call({{"action","open"},{"namespace","session/test/step/chat"},{"key","default"}});
        const Json turn=Json::array({{{"role","user"},{"content","hello"}},{{"role","assistant"},{"content","hi"}}});
        auto committed=store.call({{"action","append"},{"namespace","session/test/step/chat"},{"key","default"},
            {"memory_id",opened["memory_id"]},{"expected_revision",0},{"request_id","turn-1"},{"messages",turn}});
        CHECK(committed["revision"]==1);
        auto replay=store.call({{"action","append"},{"namespace","session/test/step/chat"},{"key","default"},
            {"memory_id",opened["memory_id"]},{"expected_revision",0},{"request_id","turn-1"},{"messages",turn}});
        CHECK(replay["duplicate"]==true);
        CHECK(replay["revision"]==1);
        auto altered=turn;altered[1]["content"]="different";
        CHECK_THROWS_AS(store.call({{"action","append"},{"namespace","session/test/step/chat"},{"key","default"},
            {"memory_id",opened["memory_id"]},{"expected_revision",0},{"request_id","turn-1"},{"messages",altered}}),MemoryError);
        CHECK_THROWS_AS(store.call({{"action","append"},{"namespace","session/test/step/chat"},{"key","default"},
            {"memory_id",opened["memory_id"]},{"expected_revision",0},{"request_id","turn-2"},{"messages",turn}}),MemoryError);
    }
    {
        MemoryStore recovered(path);
        auto snapshot=recovered.call({{"action","read"},{"namespace","session/test/step/chat"},{"key","default"}});
        CHECK(snapshot["memory_id"]==opened["memory_id"]);
        CHECK(snapshot["revision"]==1);
        CHECK(snapshot["turns"].size()==1);
        auto cleared=recovered.call({{"action","clear"},{"namespace","session/test/step/chat"},{"key","default"},
            {"memory_id",snapshot["memory_id"]},{"expected_revision",1},{"request_id","clear-1"}});
        CHECK(cleared["turn_count"]==0);
        CHECK(recovered.call({{"action","stats"}})["conversations"]==1);
        CHECK(recovered.call({{"action","delete"},{"namespace","session/test/step/chat"},{"key","default"},
            {"memory_id",snapshot["memory_id"]},{"expected_revision",2}})["deleted"]==true);
        CHECK(recovered.call({{"action","stats"}})["conversations"]==0);
    }
    std::filesystem::remove(path);std::filesystem::remove(path+"-wal");std::filesystem::remove(path+"-shm");
}

TEST_CASE("Memory request validation rejects unknown roles and undeclared fields", "[memory]") {
    MemoryStore store(":memory:");
    auto opened=store.call({{"action","open"},{"namespace","test"},{"key","chat"}});
    auto bad=Json::array({{{"role","root"},{"content","invalid"}}});
    CHECK_THROWS_AS(store.call({{"action","append"},{"namespace","test"},{"key","chat"},
        {"memory_id",opened["memory_id"]},{"expected_revision",0},{"request_id","x"},{"messages",bad}}),MemoryError);
    CHECK_THROWS_AS(store.call({{"action","read"},{"namespace","test"},{"key","chat"},{"path","/tmp/x"}}),MemoryError);
}

TEST_CASE("Independent memory store connections serialize concurrent revision checks", "[memory]") {
    const auto path=(std::filesystem::temp_directory_path()/ ("r2r-memory-race-"+std::to_string(getpid())+".sqlite3")).string();
    std::filesystem::remove(path);
    MemoryStore first(path),second(path);
    auto opened=first.call({{"action","open"},{"namespace","race"},{"key","one"}});
    std::atomic<int> wins{0},conflicts{0};
    auto write=[&](MemoryStore& store,const char* id){try{store.call({{"action","append"},{"namespace","race"},{"key","one"},
        {"memory_id",opened["memory_id"]},{"expected_revision",0},{"request_id",id},
        {"messages",Json::array({{{"role","user"},{"content",id}}})}});++wins;}catch(const MemoryError&){++conflicts;}};
    std::thread a(write,std::ref(first),"a"),b(write,std::ref(second),"b");a.join();b.join();
    CHECK(wins==1);CHECK(conflicts==1);
    std::filesystem::remove(path);std::filesystem::remove(path+"-wal");std::filesystem::remove(path+"-shm");
}
