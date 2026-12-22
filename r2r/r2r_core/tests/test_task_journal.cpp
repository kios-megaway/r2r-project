/**
 * @file test_task_journal.cpp
 * @brief TaskJournal unit testing
 *
 * Test coverage:
 * 1. Recording of incidents
 * 2. session query
 * 3. Sustainability
 * 4. Statistical functions
 */

#include "catch.hpp"
#include "r2r/collab/task_journal.hpp"
#include "r2r/collab/task_event.hpp"
#include <filesystem>
#include <fstream>
#include <chrono>

using namespace r2r::collab;

TEST_CASE("TaskJournal - 基本操作", "[journal]") {
    TaskJournal journal;

    SECTION("初始化") {
        // Use memory only, do not set a drop-down directory
        REQUIRE_NOTHROW(journal.stats());
    }

    SECTION("设置日志目录") {
        std::string test_dir = "/tmp/test_journal_dir";

        // Create Directory
        std::filesystem::create_directories(test_dir);

        REQUIRE_NOTHROW(journal.set_log_dir(test_dir));

        // Cleaning
        std::filesystem::remove_all(test_dir);
    }
}

TEST_CASE("TaskJournal - 事件记录", "[journal]") {
    TaskJournal journal;

    SECTION("记录单个事件") {
        TaskEvent event;
        event.session_id = "session_001";
        event.step_id = "step_1";
        event.status = "RUNNING";
        event.timestamp_us = 1000000;

        REQUIRE_NOTHROW(journal.append(event));
    }

    SECTION("记录多个事件") {
        for (int i = 0; i < 10; i++) {
            TaskEvent event;
            event.session_id = "session_multi";
            event.step_id = "step_" + std::to_string(i);
            event.status = "RUNNING";
            event.timestamp_us = 1000000 + i * 1000;

            journal.append(event);
        }

        auto events = journal.get_events("session_multi");
        REQUIRE(events.size() >= 10);
    }

    SECTION("不同事件状态") {
        std::vector<std::string> statuses = {
            "RUNNING",
            "COMPLETED",
            "FAILED",
            "RETRYING",
            "CANCELLED"
        };

        for (size_t i = 0; i < statuses.size(); i++) {
            TaskEvent event;
            event.session_id = "session_statuses";
            event.step_id = "step_" + std::to_string(i);
            event.status = statuses[i];
            event.timestamp_us = 1000000 + i * 1000;

            REQUIRE_NOTHROW(journal.append(event));
        }
    }
}

TEST_CASE("TaskJournal - 会话查询", "[journal]") {
    TaskJournal journal;

    SECTION("获取会话摘要") {
        TaskEvent event1;
        event1.session_id = "session_query";
        event1.step_id = "step_a";
        event1.status = "RUNNING";
        event1.timestamp_us = 1000000;
        journal.append(event1);

        TaskEvent event2;
        event2.session_id = "session_query";
        event2.step_id = "step_a";
        event2.status = "COMPLETED";
        event2.timestamp_us = 2000000;
        journal.append(event2);

        auto summary = journal.get_session("session_query");
        REQUIRE(summary.has_value());
        REQUIRE(summary->session_id == "session_query");
    }

    SECTION("获取不存在的会话") {
        auto summary = journal.get_session("non_existent");
        REQUIRE_FALSE(summary.has_value());
    }

    SECTION("列出所有会话") {
        // Create several sessions
        for (int i = 0; i < 5; i++) {
            TaskEvent event;
            event.session_id = "session_list_" + std::to_string(i);
            event.step_id = "step_1";
            event.status = "RUNNING";
            journal.append(event);
        }

        auto sessions = journal.list_sessions();
        REQUIRE(sessions.size() >= 5);
    }

    SECTION("限制返回数量") {
        // Create multiple sessions
        for (int i = 0; i < 10; i++) {
            TaskEvent event;
            event.session_id = "session_limit_" + std::to_string(i);
            event.step_id = "step_1";
            event.status = "RUNNING";
            journal.append(event);
        }

        auto sessions = journal.list_sessions(3);
        REQUIRE(sessions.size() <= 3);
    }
}

TEST_CASE("TaskJournal - 事件检索", "[journal]") {
    TaskJournal journal;

    SECTION("获取会话的所有事件") {
        std::string session_id = "session_events";

        // Add Multiple Events
        for (int i = 0; i < 5; i++) {
            TaskEvent event;
            event.session_id = session_id;
            event.step_id = "step_" + std::to_string(i);
            event.status = "RUNNING";
            event.timestamp_us = 1000000 + i * 1000;
            journal.append(event);
        }

        auto events = journal.get_events(session_id);
        REQUIRE(events.size() >= 5);
    }

    SECTION("获取不存在会话的事件") {
        auto events = journal.get_events("non_existent_session");
        REQUIRE(events.empty());
    }
}

TEST_CASE("TaskJournal - 统计功能", "[journal]") {
    TaskJournal journal;

    SECTION("获取统计信息") {
        auto stats = journal.stats();
        REQUIRE_FALSE(stats.empty());
    }

    SECTION("记录后统计变化") {
        auto stats_before = journal.stats();

        TaskEvent event;
        event.session_id = "session_stats";
        event.step_id = "step_1";
        event.status = "RUNNING";
        journal.append(event);

        auto stats_after = journal.stats();
        REQUIRE_FALSE(stats_after.empty());
    }
}

TEST_CASE("TaskJournal - 持久化", "[journal]") {
    std::string test_dir = "/tmp/test_journal_persist";

    // Clear old directories
    std::filesystem::remove_all(test_dir);
    std::filesystem::create_directories(test_dir);

    SECTION("写入后读取") {
        std::string session_id = "persist_session";

        {
            TaskJournal journal1;
            journal1.set_log_dir(test_dir);

            TaskEvent event;
            event.session_id = session_id;
            event.step_id = "step_persist";
            event.status = "RUNNING";
            event.timestamp_us = 1000000;
            journal1.append(event);
        }

        // Reload
        {
            TaskJournal journal2;
            journal2.set_log_dir(test_dir);

            auto events = journal2.get_events(session_id);
            REQUIRE_FALSE(events.empty());
        }
    }

    // Cleaning
    std::filesystem::remove_all(test_dir);
}

TEST_CASE("TaskJournal - 边界情况", "[journal]") {
    TaskJournal journal;

    SECTION("空会话ID") {
        TaskEvent event;
        event.session_id = "";
        event.step_id = "step_1";
        event.status = "RUNNING";

        REQUIRE_NOTHROW(journal.append(event));
    }

    SECTION("长会话ID") {
        TaskEvent event;
        event.session_id = std::string(1000, 'x');
        event.step_id = "step_1";
        event.status = "RUNNING";

        REQUIRE_NOTHROW(journal.append(event));
    }

    SECTION("大量事件") {
        std::string session_id = "session_many";

        for (int i = 0; i < 100; i++) {
            TaskEvent event;
            event.session_id = session_id;
            event.step_id = "step_" + std::to_string(i);
            event.status = "RUNNING";
            event.timestamp_us = 1000000 + i * 1000;
            journal.append(event);
        }

        auto events = journal.get_events(session_id);
        REQUIRE_FALSE(events.empty());
    }
}


TEST_CASE("TaskJournal - 会话终态回调", "[journal]") {
    TaskJournal journal;
    std::vector<SessionSummary> ended;
    journal.set_session_end_handler([&](const SessionSummary& s) {
        ended.push_back(s);
        // Call back outside the lock. Check here. journal can't be locked.
        REQUIRE(journal.get_session(s.session_id).has_value());
    });
    auto ev = [](const std::string& sid, const std::string& st, int64_t ts) {
        TaskEvent e; e.session_id = sid; e.step_id = "s"; e.status = st; e.timestamp_us = ts; return e;
    };

    journal.append(ev("a", "RUNNING", 1));
    journal.append(ev("a", "COMPLETED", 2));          // Step completion is not the end of the conversation.
    REQUIRE(ended.empty());
    journal.append(ev("a", "SESSION_COMPLETED", 3));
    REQUIRE(ended.size() == 1);
    REQUIRE(ended[0].session_id == "a");
    REQUIRE(ended[0].status == "COMPLETED");
    REQUIRE(ended[0].ended_us == 3);

    journal.append(ev("a", "SESSION_FAILED", 4));      // The late event after the final event is no longer triggered
    REQUIRE(ended.size() == 1);

    journal.append(ev("b", "SESSION_FAILED", 5));
    journal.append(ev("c", "SESSION_CANCELLED", 6));
    REQUIRE(ended.size() == 3);
    REQUIRE(ended[1].status == "FAILED");
    REQUIRE(ended[2].status == "CANCELLED");
}

TEST_CASE("TaskJournal cursor pagination stays bounded and exposes gaps", "[journal][cursor]") {
    TaskJournal journal;
    TaskEvent event;
    event.session_id="cursor_test";
    event.status="RUNNING";
    event.step_id="one";
    for (size_t i=0; i<TaskJournal::kMaxEventsPerSession+3; ++i) {
        event.timestamp_us=i+1;
        journal.append(event);
    }
    auto first=journal.events_page(event.session_id,0,2);
    REQUIRE(first["gap"]==true);
    REQUIRE(first["first_cursor"]==4);
    REQUIRE(first["events"].size()==2);
    REQUIRE(first["events"][0]["journal_cursor"]==4);
    REQUIRE(first["next_cursor"]==5);
    REQUIRE(first["has_more"]==true);
    auto next=journal.events_page(event.session_id,5,1);
    REQUIRE(next["gap"]==false);
    REQUIRE(next["events"][0]["journal_cursor"]==6);
    auto empty=journal.events_page(event.session_id,2003,1);
    REQUIRE(empty["events"].empty());
    REQUIRE(empty["next_cursor"]==2003);
    REQUIRE(empty["has_more"]==false);
    REQUIRE_THROWS(journal.events_page(event.session_id,2004,1));
    REQUIRE_THROWS(journal.events_page(event.session_id,0,0));
    REQUIRE_THROWS(journal.events_page(event.session_id,0,1001));
}

TEST_CASE("TaskJournal cursor survives reload and memory eviction", "[journal][cursor]") {
    auto root=std::filesystem::temp_directory_path()/("r2r-journal-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root);
    {
        TaskJournal journal;
        journal.set_log_dir(root.string());
        TaskEvent event;
        event.session_id="persisted";event.step_id="one";event.status="RUNNING";
        journal.append(event);journal.append(event);journal.append(event);
        for(size_t i=0;i<TaskJournal::kMaxSessionsInMemory;++i){event.session_id="other_"+std::to_string(i);journal.append(event);}
        auto disk=journal.events_page("persisted",1,1);
        REQUIRE(disk["events"].size()==1);
        REQUIRE(disk["next_cursor"]==2);
        REQUIRE(disk["has_more"]==true);
        event.session_id="persisted";journal.append(event);
        auto continued=journal.events_page("persisted",3,2);
        REQUIRE(continued["events"][0]["journal_cursor"]==4);
        REQUIRE(continued["gap"]==false);
    }
    TaskJournal restored;restored.set_log_dir(root.string());
    auto page=restored.events_page("persisted",2,100);
    REQUIRE(page["events"].size()==2);
    REQUIRE(page["next_cursor"]==4);
    REQUIRE(page["has_more"]==false);
    std::filesystem::remove_all(root);
}

TEST_CASE("TaskJournal event pages omit oversized payloads explicitly", "[journal][cursor]") {
    TaskJournal journal;
    TaskEvent event;event.session_id="large";event.status="COMPLETED";
    event.result={{"payload",std::string(1100000,'x')}};
    journal.append(event);
    const auto page=journal.events_page("large",0,100);
    REQUIRE(page["events"][0]["payload_omitted"]==true);
    REQUIRE(page["next_cursor"]==1);
    REQUIRE(page.dump().size()<1024);
}

TEST_CASE("TaskJournal historical cursor reports corrupt-line gaps", "[journal][cursor]") {
    auto root=std::filesystem::temp_directory_path()/("r2r-journal-gap-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root);
    {
        TaskJournal journal;journal.set_log_dir(root.string());
        TaskEvent event;event.session_id="corrupt";event.step_id="one";event.status="RUNNING";
        journal.append(event);journal.append(event);journal.append(event);
    }
    auto file=root/"corrupt.jsonl";
    std::ifstream input(file);std::string one,two,three;
    std::getline(input,one);std::getline(input,two);std::getline(input,three);input.close();
    {std::ofstream output(file);output<<one<<"\n{truncated\n"<<three<<"\n";}
    TaskJournal journal;journal.set_log_dir(root.string());
    auto page=journal.events_page("corrupt",0,100);
    REQUIRE(page["events"].size()==2);
    REQUIRE(page["gap"]==true);
    REQUIRE(page["next_cursor"]==3);
    REQUIRE(page["total"]==3);
    std::filesystem::remove_all(root);
}

TEST_CASE("TaskJournal byte-limited pages never skip smaller later records", "[journal][cursor]") {
    TaskJournal journal;
    TaskEvent event;event.session_id="bytes";event.status="RUNNING";
    event.result={{"payload",std::string(700000,'x')}};
    journal.append(event);journal.append(event);journal.append(event);
    event.result={{"payload","small"}};journal.append(event);
    auto first=journal.events_page("bytes",0,100);
    REQUIRE(first["events"].size()==2);
    REQUIRE(first["next_cursor"]==2);
    REQUIRE(first["has_more"]==true);
    REQUIRE(first.dump().size()<2*1024*1024);
    auto next=journal.events_page("bytes",2,100);
    REQUIRE(next["events"].size()==2);
    REQUIRE(next["next_cursor"]==4);
    REQUIRE(next["has_more"]==false);
}

#include "r2r/collab/session_debugger.hpp"
#include "r2r/core/task_launch_ledger.hpp"

TEST_CASE("Debug admission parks without blocking and steps one executable node", "[debug]") {
    SessionDebugger debug({{"start_paused",true},{"breakpoints",{"later"}}});
    std::vector<std::string> ran;
    auto add=[&](const std::string& id,bool structure=false) {
        if(debug.admit(id,structure,[&,id]{ran.push_back(id);}))ran.push_back(id);
    };
    add("b");add("a");add("group",true);
    REQUIRE(ran==std::vector<std::string>{"group"});
    REQUIRE(debug.snapshot()["state"]=="PAUSED");
    debug.control("step",{{"step_id","b"}});
    REQUIRE(ran==std::vector<std::string>{"group","b"});
    REQUIRE(debug.snapshot()["state"]=="STEPPING");
    REQUIRE_THROWS(debug.control("step",nlohmann::json::object()));
    debug.settled("b");
    REQUIRE(debug.snapshot()["state"]=="PAUSED");
    debug.control("continue",nlohmann::json::object());REQUIRE(ran.back()=="a");debug.settled("a");
    add("later");REQUIRE(ran.back()=="a");
    REQUIRE(debug.snapshot()["breakpoint_hit"]=="later");
    debug.control("continue",nlohmann::json::object());REQUIRE(ran.back()=="later");
    debug.control("pause",nlohmann::json::object());REQUIRE(debug.snapshot()["state"]=="PAUSING");
    debug.settled("later");REQUIRE(debug.snapshot()["state"]=="PAUSED");
    add("cancelled");debug.close();REQUIRE(debug.snapshot()["state"]=="CLOSED");
    REQUIRE(ran.back()=="later");
}

TEST_CASE("Materialized state and disk backfill survive event retention", "[journal][debug]") {
    auto root=std::filesystem::temp_directory_path()/("r2r-materialized-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        TaskJournal journal;journal.set_log_dir(root.string());
        TaskEvent event;event.session_id="retained";event.step_id="early";event.status="COMPLETED";
        REQUIRE(journal.append(event)==1);
        event.step_id="ongoing";event.status="RUNNING";
        for(size_t i=0;i<2001;++i)journal.append(event);
        REQUIRE(journal.recent_events("retained").size()==TaskJournal::kMaxEventsPerSession);
        REQUIRE(journal.get_events("retained").size()==2002);
        auto snapshot=journal.snapshot("retained");
        REQUIRE(snapshot["cursor"]==2002);REQUIRE(snapshot["steps"].size()==2);
        REQUIRE(snapshot["summary"]["total_steps"]==2);
        event.step_id="early";event.status="COMPLETED";journal.append(event);
        REQUIRE(journal.get_session("retained")->total_steps==2);
        REQUIRE(journal.get_session("retained")->completed_steps==1);
        auto page=journal.events_page("retained",0,2);
        REQUIRE(page["gap"]==false);REQUIRE(page["events"][0]["step_id"]=="early");
    }
    {
        TaskJournal recovered;recovered.set_log_dir(root.string());
        REQUIRE(recovered.list_sessions().size()==1);
        REQUIRE(recovered.list_sessions()[0].status=="INTERRUPTED");
        REQUIRE(recovered.snapshot("retained")["steps"].size()==2);
        REQUIRE(recovered.snapshot("retained")["cursor"]==2003);
    }
    std::filesystem::remove_all(root);
}

TEST_CASE("Launch receipts persist reservations and reject conflicting retries", "[debug][launch]") {
    auto path=std::filesystem::temp_directory_path()/("r2r-launch-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+".sqlite3");
    const nlohmann::json identity={{"task_id","a"}},receipt={{"session_id","stable"},{"launch_state","RESERVED"}};
    {r2r::core::TaskLaunchLedger ledger(path.string());REQUIRE(ledger.reserve("request",identity,receipt));}
    {r2r::core::TaskLaunchLedger ledger(path.string());REQUIRE(ledger.lookup("request")==receipt);
     REQUIRE_FALSE(ledger.reserve("request",identity,receipt));
     REQUIRE_THROWS(ledger.reserve("request",{{"task_id","b"}},receipt));}
    std::filesystem::remove(path);
}

TEST_CASE("Segmented payload and artifact reads preserve UTF8 and binary bytes", "[journal][debug]") {
    auto root=std::filesystem::temp_directory_path()/("r2r-payload-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    TaskJournal journal;journal.set_log_dir(root.string());
    TaskEvent event;event.session_id="payload";event.status="INPUT_RESOLVED";event.result={{"text","中文调试"}};
    const auto cursor=journal.append(event);
    std::string bytes;size_t offset=0;
    auto decode=[&](const std::string& value) {for(size_t i=0;i<value.size();i+=2)bytes+=static_cast<char>(std::stoul(value.substr(i,2),nullptr,16));};
    while(true) {auto page=journal.event_payload("payload",cursor,offset,7);decode(page["data"]);
        offset=page["next_offset"];if(!page["has_more"].get<bool>())break;}
    REQUIRE(nlohmann::json::parse(bytes)["result"]==event.result);
    auto artifact=journal.store_artifact({0,127,128,255});
    REQUIRE(artifact["available"]==true);
    bytes.clear();auto page=journal.read_artifact(artifact["artifact_id"],1,2);decode(page["data"]);
    REQUIRE(bytes.size()==2);REQUIRE(static_cast<unsigned char>(bytes[1])==128);
    REQUIRE_THROWS(journal.read_artifact("../private",0,100));
    REQUIRE_THROWS(journal.event_payload("payload",cursor,0,131073));
    std::filesystem::remove_all(root);
}

TEST_CASE("Parallel breakpoints cross individually and revision guards are atomic", "[debug]") {
    using Json=nlohmann::json;
    SessionDebugger debug(Json{{"breakpoints",{"a","b"}}});std::vector<std::string> ran;
    REQUIRE_FALSE(debug.admit("a",false,[&]{ran.push_back("a");}));
    REQUIRE_FALSE(debug.admit("b",false,[&]{ran.push_back("b");}));
    auto state=debug.snapshot();
    REQUIRE_THROWS(debug.control("continue",{{"expected_revision",0}}));
    REQUIRE(debug.snapshot()==state);
    REQUIRE_THROWS(debug.control("step",{{"step_id","missing"}}));
    REQUIRE(debug.snapshot()==state);
    debug.control("continue",Json::object());REQUIRE(ran==std::vector<std::string>{"a"});
    debug.settled("a");REQUIRE(debug.snapshot()["breakpoint_hit"]=="b");
    debug.control("continue",Json::object());REQUIRE(ran==std::vector<std::string>{"a","b"});
}

TEST_CASE("Repeated debug control receipt never admits a second node", "[debug]") {
    using Json=nlohmann::json;
    SessionDebugger debug(Json{{"start_paused",true}});int launches=0;
    REQUIRE_FALSE(debug.admit("a",false,[&]{++launches;}));
    REQUIRE_FALSE(debug.admit("b",false,[&]{++launches;}));
    Json request={{"request_id","retry_1"},{"expected_revision",debug.snapshot()["revision"]}};
    const auto receipt=debug.control("step",request);REQUIRE(launches==1);
    debug.settled("a");
    auto duplicate=debug.control("step",request);REQUIRE(duplicate["duplicate"]==true);
    REQUIRE(duplicate["revision"]==receipt["revision"]);REQUIRE(launches==1);
    REQUIRE_THROWS(debug.control("continue",request));REQUIRE(launches==1);
}

TEST_CASE("Ordinary running fast path preserves metadata and resets retry counters", "[journal]") {
    TaskJournal journal;TaskEvent event;
    event.session_id="ordinary_retry";event.step_id="leaf";event.status="FAILED";
    journal.append(event);REQUIRE(journal.get_session(event.session_id)->failed_steps==1);
    event.status="RUNNING";event.task_name="captured_task";event.task_description="description";
    event.context_id="context";event.result={{"value","caller-owned"}};
    const auto cursor=journal.append(event);
    REQUIRE(cursor==2);REQUIRE(event.result["value"]=="caller-owned");
    auto summary=journal.get_session(event.session_id);
    REQUIRE(summary->failed_steps==0);REQUIRE(summary->total_steps==1);
    REQUIRE(summary->task_name=="captured_task");REQUIRE(summary->context_id=="context");
    REQUIRE(summary->task_description=="description");
    auto page=journal.events_page(event.session_id,1,1);
    REQUIRE(page["events"][0]["result"]==event.result);
    event.status="COMPLETED";journal.append(event);journal.append(event);
    REQUIRE(journal.get_session(event.session_id)->completed_steps==1);
}
