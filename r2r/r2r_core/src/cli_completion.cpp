#include "cli_completion.hpp"
#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace r2r::cli {
namespace {
using Words = std::vector<std::string>;
const Words commands = {
    "scheduler", "network", "capture", "top", "htop", "status", "list", "execute_task", "run", "warmup_task", "inject_plan", "validate",
    "describe", "harness", "arbitration", "conversation", "memory", "interaction", "session", "task", "task_event", "signal", "trigger", "probe", "cancel", "job", "workflow", "device", "key", "list-remote-dir", "lsr",
    "ntp_sync", "ntp_sync_online", "wait_until", "wait_for", "barrier", "distributed_barrier",
    "lint", "new", "edit", "env", "project", "transfer", "secret", "doctor", "msg", "build", "pack", "install",
    "shutdown", "help", "quit", "exit"
};
const std::map<std::string, Words> subcommands = {
    {"scheduler", {"status", "migrate"}},
    {"network", {"status"}},
    {"interaction", {"token"}},
    {"capture", {"channels", "start", "list", "status", "stop", "read", "export", "delete"}},
    {"task", {"list", "get", "load", "reload", "run", "remove"}},
    {"list", {"tasks", "peers", "nodes", "groups", "primitives", "sessions"}},
    {"project", {"create", "edit", "env", "export", "import", "load", "reload", "current"}},
    {"new", {"primitive", "task", "resource", "managed-action"}}, {"env", {"create", "install", "list"}},
    {"workflow", {"definitions", "run", "get", "list", "cancel", "reconcile", "publish", "events", "calls", "devices"}},
    {"arbitration", {"describe"}},
    {"harness", {"capabilities", "trace"}},
    {"conversation", {"status", "snapshot", "events", "watch", "reply"}},
    {"memory", {"open", "read", "append", "replace", "clear", "delete", "list", "stats", "gc"}},
    {"device", {"list", "get", "query", "reconcile"}},
    {"job", {"list", "status", "run", "stop", "enable", "disable", "reset", "history"}},
    {"key", {"issue", "verify", "verify-all", "status"}},
    {"secret", {"get", "set", "generate"}}, {"msg", {"list", "show", "hash", "check"}}
};
const std::map<std::string, Words> options = {
    {"interaction token", {"--config"}},
    {"capture start", {"--channel", "--duration-ms", "--max-hz", "--max-bytes", "--sample-bytes", "--max-frames", "--queue-bytes"}},
    {"capture export", {"--out"}}, {"capture list", {"--session", "--offset", "--limit"}}, {"capture read", {"--after", "--limit"}},
    {"top", {"--once", "--steps", "--gpu", "--session", "--step", "--node", "--offset", "--limit", "--interval", "--sort"}},
    {"htop", {"--once", "--steps", "--gpu", "--session", "--step", "--node", "--offset", "--limit", "--interval", "--sort"}},
    {"workflow run", {"--input", "--request-key", "--wait"}},
    {"workflow list", {"--limit"}}, {"workflow events", {"--after", "--limit"}},
    {"workflow reconcile", {"--cancel"}},
    {"workflow publish", {"--correlation", "--event-id", "--payload", "--ttl"}},
    {"run", {"--wait"}}, {"cancel", {"--task", "--force"}},
    {"list nodes", {"--group", "--all"}}, {"list peers", {"--all"}}, {"list primitives", {"--warm"}},
    {"job history", {"--limit"}}, {"job run", {"--arg"}},
    {"project load", {"--force"}}, {"project reload", {"--force"}},
    {"new primitive", {"--monitor", "--kind", "--request-schema", "--result-channels", "--config-schema", "--lang", "--summary", "--arg", "--enum", "--input", "--output", "--rpc-input", "--rpc-output",
        "--wait", "--emit", "--node-req", "--compatible", "--resident", "--operation", "--service", "--version", "--author", "--official",
        "--cost", "--package", "--environment", "--dir", "--config", "--force"}},
    {"new managed-action", {"--author", "--version", "--dir", "--official", "--force"}},
    {"new task", {"--template", "--from", "--arbiter", "--arbiter-param", "--intent", "--composed-service", "--data-source", "--depends-on", "--bind-input", "--bind-output", "--service-scheduling", "--background", "--request-schema", "--result", "--input", "--id", "--name", "--step", "--service", "--call", "--request", "--param", "--wait", "--operations", "--config", "--primitives-dir", "--out-dir", "--force"}},
    {"new resource", {"--kind", "--version", "--loader", "--option", "--source", "--package-dir", "--dir", "--cost", "--force", "--wizard"}},
    {"build", {"--sdk", "--build-dir", "--jobs", "--cmake"}},
    {"pack", {"--out", "--config", "--dir", "--build-dir"}},
    {"install", {"--dir", "--config", "--force"}},
    {"edit", {"--dir", "--config"}}, {"doctor", {"--config", "--json"}},
    {"lint", {"--config", "--primitives-dir", "--cpp-primitive-dir", "--contracts", "--manifest", "--tasks", "--json"}},
    {"secret", {"--config"}}, {"env", {"--config"}}, {"msg", {"--config", "--json"}},
    {"transfer", {"-r", "--force"}}, {"validate", {"--json"}}
};
const std::set<std::string> paths = {"--config", "--dir", "--out", "--manifest", "--tasks", "--primitives-dir",
    "--sdk", "--build-dir", "--cmake", "--out-dir", "--source", "--package-dir", "--contracts", "--cpp-primitive-dir", "--from"};
Words dynamic(const CompletionQuery& query, const std::string& command, const std::string& array = "",
              const std::string& field = "") {
    if (!query) return {};
    core::DaemonCommand request; request.command = command; request.params = nlohmann::json::object();
    // Catalog listing deliberately does not import or initialize primitives.
    if (command == "list_sessions") request.params["limit"] = 100;
    core::DaemonResponse response;
    try { response = query(request); } catch (...) { return {}; }
    if (!response.success) return {};
    const auto* data = &response.data;
    if (!array.empty()) {
        if (!data->is_object() || !data->contains(array)) return {};
        data = &data->at(array);
    }
    Words result;
    if (!data->is_array()) return result;
    for (const auto& entry : *data) {
        if (entry.is_string()) result.push_back(entry.get<std::string>());
        else if (entry.is_object() && entry.contains(field) && entry[field].is_string())
            result.push_back(command=="list_primitives"?entry.value("reference",entry[field].get<std::string>()):entry[field].get<std::string>());
    }
    return result;
}
}
Completion complete(const std::string& before_word, const std::string& word, const CompletionQuery& query) {
    Words prior; std::istringstream input(before_word); std::string token;
    while (input >> token) prior.push_back(token);
    Completion result;
    auto finish = [&] {
        auto& words = result.words;
        words.erase(std::remove_if(words.begin(), words.end(), [&](const auto& s) {
            return s.compare(0, word.size(), word) != 0;
        }), words.end());
        std::sort(words.begin(), words.end());
        words.erase(std::unique(words.begin(), words.end()), words.end());
        return result;
    };
    if (prior.empty()) { result.words = commands; result.words.push_back("--locale"); return finish(); }
    const auto& cmd = prior.front();
    const auto& previous = prior.back();
    if (paths.count(previous)) { result.kind = CompletionKind::Files; return result; }
    if (cmd == "workflow" && (previous == "--input" || previous == "--payload")) { result.kind = CompletionKind::Files; return result; }
    if((cmd=="arbitration" || cmd=="conversation") && prior.size()==2) {
        result.words=dynamic(query,"list_sessions","sessions","session_id");return finish();
    }
    if(cmd=="device" && prior.size()==3 && prior[1]=="reconcile") {result.kind=CompletionKind::Files;return result;}
    if(cmd=="task_event" && prior.size()==3 && word.rfind("@",0)==0){result.kind=CompletionKind::Files;return result;}
    if (previous == "--locale") { result.words = {"auto", "en", "zh"}; return finish(); }
    if (previous == "--lang") { result.words = {"python", "cpp"}; return finish(); }
    if(cmd=="new" && prior.size()>1 && prior[1]=="primitive" && previous=="--kind") {
        result.words={"auto","execute","handler","stream","arbiter","model-arbiter","replica-stage"};return finish();
    }
    if(cmd=="new" && prior.size()>1 && prior[1]=="task" && previous=="--template") {
        result.words={"dag","service","composed-service","arbitration"};return finish();
    }
    // Flag arguments are values, never root commands or another set of flags.
    const std::set<std::string> values = {"--summary", "--arg", "--enum", "--input", "--output", "--rpc-input", "--rpc-output",
        "--wait", "--emit", "--node-req", "--compatible", "--version", "--author", "--cost", "--environment",
        "--request-key", "--correlation", "--event-id", "--ttl", "--after",
        "--template", "--arbiter", "--arbiter-param", "--intent", "--composed-service", "--data-source", "--depends-on", "--bind-input", "--bind-output", "--service-scheduling", "--background", "--request-schema", "--result-channels", "--config-schema", "--result", "--service",
        "--id", "--step", "--call", "--request", "--param", "--name", "--jobs", "--limit", "--group", "--kind", "--loader", "--option"};
    if (previous == "--task") { result.words = dynamic(query, "list_tasks"); return finish(); }
    if (values.count(previous)) return result;
    auto sub = subcommands.find(cmd);
    if (prior.size() == 1 && sub != subcommands.end()) { result.words = sub->second; return finish(); }
    const auto key = sub != subcommands.end() && prior.size() > 1 ? cmd + " " + prior[1] : cmd;
    auto add_options = [&] {
        auto it = options.find(key);
        if (it == options.end()) it = options.find(cmd);
        if (it != options.end()) for (const auto& flag : it->second)
            if ((key=="new resource" && flag=="--option") ||
                ((key=="new primitive" || key=="new task") && std::set<std::string>{"--arg","--enum","--input","--output","--rpc-input","--rpc-output","--wait","--emit","--node-req","--compatible","--step","--service","--call","--request","--param","--arbiter","--arbiter-param","--intent","--composed-service","--data-source","--depends-on","--bind-input","--bind-output","--service-scheduling","--background"}.count(flag)) ||
                std::find(prior.begin(), prior.end(), flag) == prior.end()) result.words.push_back(flag);
    };
    if (word.rfind("-", 0) == 0) { add_options(); return finish(); }
    if (cmd == "transfer" && prior.size() <= 2) { result.kind = CompletionKind::Transfer; return result; }
    if (prior.size() == 1) {
        if (cmd == "run" || cmd == "execute_task" || cmd == "warmup_task") result.words = dynamic(query, "list_tasks");
        else if (cmd == "describe" || cmd == "probe" || cmd == "edit") result.words = dynamic(query, "list_primitives", "primitives", "id");
        else if (cmd == "session" || cmd == "cancel" || cmd == "task_event") result.words = dynamic(query, "list_sessions", "sessions", "session_id");
        else if (cmd == "build" || cmd == "pack" || cmd == "install" || cmd == "inject_plan" || (cmd == "validate" && word.rfind("@", 0) == 0))
            result.kind = CompletionKind::Files;
    } else if (prior.size() == 2) {
        if (cmd == "session") result.words = {"inspect", "events"};
        else if (cmd == "workflow" && prior[1] == "run") result.words = dynamic(query, "workflow_definitions", "", "id");
        else if (cmd == "workflow" && (prior[1] == "get" || prior[1] == "cancel" || prior[1] == "reconcile" || prior[1] == "events" || prior[1] == "calls"))
            result.words = dynamic(query, "workflow_list", "", "id");
        else if(cmd=="task" && (prior[1]=="get" || prior[1]=="run" || prior[1]=="remove"))result.words=dynamic(query,"list_tasks");
        else if(cmd=="task" && prior[1]=="load")result.kind=CompletionKind::Files;
        else if (cmd == "job" && prior[1] != "list") result.words = dynamic(query, "job_list", "jobs", "id");
        else if (cmd == "project" && (prior[1] == "load" || prior[1] == "import")) result.kind = CompletionKind::Files;
    }
    if (result.kind == CompletionKind::Words) add_options();
    return finish();
}
}
