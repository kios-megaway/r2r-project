#include "catch.hpp"
#include "../src/cli_completion.hpp"
using namespace r2r::cli;
using namespace r2r::core;
using nlohmann::json;
namespace {
bool has(const Completion& c, const std::string& s) {
    return std::find(c.words.begin(), c.words.end(), s) != c.words.end();
}
}
TEST_CASE("completion follows command context and cursor", "[cli]") {
    REQUIRE(has(complete("", "jo"), "job"));
    REQUIRE(has(complete("", "bu"), "build"));
    REQUIRE(has(complete("  ", "pa"), "pack"));
    REQUIRE(complete("list ", "").words.size() == 6);
    REQUIRE(complete("list ", "pri").words == std::vector<std::string>{"primitives"});
    REQUIRE(has(complete("project ", ""), "reload"));
    REQUIRE(has(complete("arbitration ", ""), "describe"));
    REQUIRE(complete("harness ", "").words == std::vector<std::string>{"capabilities", "trace"});
    REQUIRE(has(complete("conversation ", ""), "watch"));
    REQUIRE(has(complete("", "mem"), "memory"));
    REQUIRE(has(complete("memory ", ""), "stats"));
    REQUIRE(has(complete("memory ", "app"), "append"));
    REQUIRE(has(complete("session session123 ", ""), "inspect"));
    REQUIRE(has(complete("session session123 ", "ev"), "events"));
    REQUIRE(has(complete("new ", ""), "primitive"));
    REQUIRE(has(complete("network ", "st"), "status"));
    REQUIRE(has(complete("new ", "res"), "resource"));
    REQUIRE(has(complete("new resource R2R --", "--"), "--source"));
    REQUIRE(complete("new resource foo --source ", "").kind == CompletionKind::Files);
    REQUIRE(complete("new resource foo --kind ", "").words.empty());
    REQUIRE(has(complete("new resource foo --option batch=2 ", "--opt"), "--option"));
    REQUIRE(complete("new resource foo --package-dir ", "").kind == CompletionKind::Files);
    REQUIRE(complete("new resource foo --option ", "").words.empty());
    REQUIRE(complete("new primitive R2R.Test --lang ", "c").words == std::vector<std::string>{"cpp"});
    REQUIRE(has(complete("run demo ", "--w"), "--wait"));
    REQUIRE(complete("run demo --wait ", "--w").words.empty());
    REQUIRE(complete("status ", "").words.empty());
    REQUIRE(complete("list tasks ", "").words.empty());
    REQUIRE(complete("new primitive R2R.Test --author ", "").words.empty());
    REQUIRE(has(complete("new primitive R2R.Test ", "--off"), "--official"));
    REQUIRE(complete("new primitive R2R.Test --dir ", "").kind == CompletionKind::Files);
    REQUIRE(complete("project load ", "").kind == CompletionKind::Files);
    REQUIRE(complete("validate ", "@/tmp/").kind == CompletionKind::Files);
    REQUIRE(complete("transfer ", "node:@/").kind == CompletionKind::Transfer);
    REQUIRE(complete("transfer a b ", "").kind == CompletionKind::Words);
}
TEST_CASE("completion queries only the needed read-only collection", "[cli]") {
    std::vector<std::string> requests;
    auto query = [&](const DaemonCommand& req) {
        requests.push_back(req.command);
        if (req.command == "list_tasks") return DaemonResponse::ok("", json::array({"demo", "detect"}));
        if (req.command == "list_primitives") {
            REQUIRE_FALSE(req.params.contains("warm"));
            return DaemonResponse::ok("", {{"primitives", {{{"id", "R2R.Test.Echo__acme"}},{{"id","R2R.Test.Echo__acme"},{"reference","R2R.Test.Echo__acme@2.0.0"}}}}});
        }
        if (req.command == "list_sessions") return DaemonResponse::ok("", {{"sessions", {{{"session_id", "session123"}}}}});
        if (req.command == "job_list") return DaemonResponse::ok("", {{"jobs", {{{"id", "watchdog"}}}}});
        return DaemonResponse::error("unavailable");
    };
    REQUIRE(complete("run ", "dem", query).words == std::vector<std::string>{"demo"});
    REQUIRE(has(complete("describe ", "R2R", query), "R2R.Test.Echo__acme"));
    REQUIRE(has(complete("describe ", "R2R", query), "R2R.Test.Echo__acme@2.0.0"));
    REQUIRE(has(complete("cancel ", "sess", query), "session123"));
    REQUIRE(has(complete("arbitration describe ", "sess", query), "session123"));
    REQUIRE(has(complete("conversation reply ", "sess", query), "session123"));
    REQUIRE(has(complete("cancel --task ", "dem", query), "demo"));
    REQUIRE(has(complete("job run ", "wat", query), "watchdog"));
    const auto count = requests.size();
    complete("list ", "", query);
    complete("status ", "", query);
    REQUIRE(requests.size() == count);
    auto failed = [](const DaemonCommand&) { return DaemonResponse::error("timeout"); };
    REQUIRE(complete("run ", "demo", failed).words.empty());
    auto malformed = [](const DaemonCommand&) { return DaemonResponse::ok("", {{"tasks", 1}}); };
    REQUIRE(complete("run ", "demo", malformed).words.empty());
}

TEST_CASE("workflow completion uses registered definitions and bounded run listings", "[cli]") {
    auto query = [](const DaemonCommand& req) {
        if (req.command == "workflow_definitions") return DaemonResponse::ok("", json::array({{{"id", "reception"}}}));
        if (req.command == "workflow_list") return DaemonResponse::ok("", json::array({{{"id", "run123"}}}));
        FAIL("completion must only query workflow read endpoints");
        return DaemonResponse::error("");
    };
    REQUIRE(has(complete("", "work"), "workflow"));
    REQUIRE(has(complete("workflow ", ""), "reconcile"));
    REQUIRE(has(complete("workflow run ", "", query), "reception"));
    REQUIRE(complete("workflow cancel ", "", query).words == std::vector<std::string>{"run123"});
    REQUIRE(complete("workflow run reception --input ", "").kind == CompletionKind::Files);
    REQUIRE(complete("workflow publish visit --payload ", "").kind == CompletionKind::Files);
    REQUIRE(complete("workflow run reception --request-key ", "").words.empty());
    REQUIRE(has(complete("new ", "man"), "managed-action"));
}

TEST_CASE("Task device inspection and receipt reconciliation complete in context", "[cli]") {
    REQUIRE(has(complete("", "dev"), "device"));
    REQUIRE(has(complete("device ", ""), "list"));
    REQUIRE(has(complete("device ", "rec"), "reconcile"));
    REQUIRE(has(complete("device ", "q"), "query"));
    REQUIRE(complete("device query ", "").words.empty());
    REQUIRE(complete("device reconcile session/step ", "").kind==CompletionKind::Files);
    REQUIRE(complete("device get ", "").words.empty());
}

TEST_CASE("Task event completion retains the argument position", "[cli]") {
    REQUIRE(has(complete("", "task_e"), "task_event"));
    REQUIRE(complete("task_event sess speech ", "@/tmp/").kind==CompletionKind::Files);
    REQUIRE(complete("task_event sess ", "").words.empty());
}

TEST_CASE("task definition commands use task and path completion", "[cli]") {
    REQUIRE(has(complete("task ", "re"), "reload"));
    REQUIRE(complete("task load ", "").kind==CompletionKind::Files);
    CompletionQuery query=[](const DaemonCommand& command) {
        REQUIRE(command.command=="list_tasks");
        return DaemonResponse::ok("tasks",json::array({"reception","patrol"}));
    };
    REQUIRE(complete("task run ","pat",query).words==std::vector<std::string>{"patrol"});
    REQUIRE(complete("task get ","rec",query).words==std::vector<std::string>{"reception"});
}

TEST_CASE("Interaction credential lookup completes without daemon queries", "[cli]") {
    using r2r::cli::complete;
    REQUIRE(complete("interaction ","tok",{}).words==std::vector<std::string>{"token"});
    REQUIRE(complete("interaction token app ","--co",{}).words==std::vector<std::string>{"--config"});
}

TEST_CASE("scaffold completion exposes interface and task templates", "[cli]") {
    REQUIRE(has(complete("new primitive R2R.Test.X --kind ", "model"), "model-arbiter"));
    REQUIRE(has(complete("new primitive R2R.Test.X --kind ", "rep"), "replica-stage"));
    REQUIRE(has(complete("new task ", "--service-s"), "--service-scheduling"));
    REQUIRE(complete("new task --service-scheduling ", "").words.empty());
    REQUIRE(has(complete("new task --service-scheduling seg:{} ", "--service-s"), "--service-scheduling"));
    REQUIRE(has(complete("new task --template ", "com"), "composed-service"));
    REQUIRE(complete("new task --from ", "").kind==CompletionKind::Files);
    REQUIRE(complete("new task --arbiter-param ", "").words.empty());
    REQUIRE(complete("new primitive --request-schema ", "").words.empty());
    REQUIRE(has(complete("new task --service a:R2R.Test.A ", "--serv"), "--service"));
    REQUIRE(has(complete("new primitive R2R.Test.X --input a:bytes ", "--inp"), "--input"));
}
