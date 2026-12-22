#include "r2r/collab/operation_observation.hpp"
#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

namespace r2r::collab {
namespace {
using json = nlohmann::json;
constexpr size_t kRecord = 128 * 1024, kSource = 32 * 1024 * 1024, kPage = 2 * 1024 * 1024;
void check(bool ok, const char* msg) { if (!ok) throw std::invalid_argument(msg); }
bool identifier(const json& value) {
    if (!value.is_string()) return false;
    const auto s = value.get<std::string>();
    return !s.empty() && s.size() <= 128 && std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}
struct Fd {
    int value = -1;
    explicit Fd(int n = -1) : value(n) {}
    ~Fd() { if (value >= 0) close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    void reset(int n) { if (value >= 0) close(value); value = n; }
};
int directory(const std::filesystem::path& path) {
    if (!path.is_absolute()) return -1;
    Fd fd(open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (const auto& part : path.relative_path()) {
        if (part == "." || part == "..") return -1;
        int next = openat(fd.value, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) return -1;
        fd.reset(next);
    }
    int out = fd.value; fd.value = -1; return out;
}
json strict_json(const std::string& raw) {
    std::vector<std::set<std::string>> keys;
    return json::parse(raw, [&](int, json::parse_event_t event, json& value) {
        if (event == json::parse_event_t::object_start) keys.emplace_back();
        if (event == json::parse_event_t::key)
            check(keys.back().insert(value.get<std::string>()).second, "duplicate observation key");
        if (event == json::parse_event_t::object_end) keys.pop_back();
        return true;
    });
}
std::string line_at(int fd, size_t offset, size_t end) {
    std::string out;
    char buffer[4096];
    while (offset + out.size() < end && out.size() <= kRecord) {
        const auto n = pread(fd, buffer, std::min(sizeof(buffer), end - offset - out.size()), offset + out.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        auto newline = std::find(buffer, buffer + n, '\n');
        out.append(buffer, newline == buffer + n ? n : newline - buffer + 1);
        if (newline != buffer + n) break;
    }
    return out;
}
void validate_record(const json& e, const std::string& sid, const json& source) {
    check(e.is_object() && e.size() == 8 && e.value("schema_version", "") == "r2r.observation.v1",
          "invalid observation envelope");
    check(e.value("session_id", "") == sid && e.at("coordinator_step_id") == source.at("coordinator_step_id")
          && e.at("channel") == source.at("channel") && identifier(e.at("reporter_instance_id")), "observation identity mismatch");
    check(e.at("source_seq").is_number_unsigned() && e.at("source_seq").get<uint64_t>() > 0 &&
          e.at("source_timestamp_ms").is_number_unsigned(), "invalid observation sequence/time");
    const auto& p = e.at("payload");
    check(p.is_object() && p.contains("status") && p["status"].is_string(), "invalid observation payload");
    if (p.value("scope", "") == "source") {
        check(e["source_seq"] == 1 && p.value("status", "") == "SOURCE_REGISTERED" &&
              p.at("steps") == source.at("steps") && p.value("operation_protocol", "") == "r2r.operation.v1",
              "observation registration mismatch");
    } else {
        check(p.value("schema_version", "") == "r2r.operation.v1" && p.value("session_id", "") == sid,
              "operation session mismatch");
        const auto scope = p.value("scope", "");
        check(scope == "resource" || scope == "request" || scope == "operation" || scope == "step", "invalid operation scope");
        check(p.contains("event_id") && p["event_id"].is_string() &&
              std::regex_match(p["event_id"].get<std::string>(), std::regex("[0-9a-f]{64}")), "invalid result identity");
    }
}
}

nlohmann::json managed_operation_sources(const json& original, const OperationProtocolLookup& lookup,
                                         const json& runtime_params) {
    auto plan = original;
    if (!runtime_params.empty() && plan.is_object() && plan.contains("steps") && plan["steps"].is_array())
        for (auto& step : plan["steps"]) if (step.is_object() && step.value("action", json()) != "R2R.VLM.Milestone") {
            auto params = step.value("params", json::object());
            params.merge_patch(runtime_params);
            step["params"] = params;
        }
    auto sources = json::array();
    if (!plan.is_object() || !plan.contains("steps") || !plan["steps"].is_array()) return sources;
    std::map<std::string, json> steps;
    for (const auto& step : plan["steps"])
        if (step.is_object() && step.contains("step_id") && step["step_id"].is_string()) {
            // Duplicate managed references are rejected below rather than silently overwritten.
            const std::string sid = step["step_id"];
            if (steps.count(sid)) steps[sid] = nullptr; else steps[sid] = step;
        }
    std::set<std::string> channels, services;
    for (const auto& s : plan["steps"]) {
        if (!s.is_object() || (s.value("action", json()) != "R2R.Core.OperationPipeline" && s.value("action", json()) != "R2R.Core.TaskService")) continue;
        const auto p = s.value("params", json::object());
        if (!p.is_object() || !p.contains("record_business")) continue;
        check(p["record_business"].is_boolean(), "record_business must be boolean");
        if (!p["record_business"].get<bool>()) continue;
        check(identifier(s.value("step_id", json())), "managed coordinator requires explicit safe step_id");
        const std::string coordinator = s["step_id"];
        check(!steps[coordinator].is_null() && s.value("background", json()) == true, "managed coordinator must be unique and background");
        check(!plan.contains("reinject") || plan["reinject"] == false, "managed observations do not support reinject");
        for (const auto* k : {"loop", "race", "milestone"}) check(!s.contains(k), "managed coordinator cannot repeat or be milestone-wrapped");
        check(identifier(p.value("channel", json())), "managed coordinator requires safe channel");
        const std::string channel = p["channel"];
        check(channels.insert(channel).second, "managed coordinator channels must be unique");
        check(p.contains("steps") && p["steps"].is_array() && !p["steps"].empty() && p["steps"].size() <= 64,
              "managed pipeline requires 1..64 steps");
        auto pipeline = json::array(); std::set<std::string> local;
        for (auto item : p["steps"]) {
            if (item.is_string()) item = {{"step_id", item}};
            check(item.is_object() && item.size() >= 1 && item.size() <= 2 && identifier(item.value("step_id", json())), "invalid managed pipeline step");
            for (auto it = item.begin(); it != item.end(); ++it)
                check(it.key() == "step_id" || it.key() == "milestone", "unknown managed step field");
            for (const auto* field : {"step_id", "milestone"}) {
                if (!item.contains(field)) continue;
                check(identifier(item[field]), "invalid operation service id");
                const std::string service = item[field];
                check(service != coordinator && steps.count(service) && !steps[service].is_null(), "operation service missing or ambiguous");
                const auto& target = steps[service];
                check(target.value("background", json()) == true, "operation service must be background");
                check(target.contains("params") && target["params"].is_object() && target["params"].value("channel", json()) == channel,
                      "operation service channel mismatch");
                check(target.contains("action") && target["action"].is_string() && lookup && lookup(target["action"]) == "r2r.operation.v1",
                      "operation service must explicitly declare r2r.operation.v1");
                for (const auto* k : {"loop", "race", "milestone"}) check(!target.contains(k), "managed service cannot repeat or be milestone-wrapped");
                // One service per chain phase in v1 avoids ambiguous verifier mapping.
                check(local.insert(service).second && services.insert(service).second, "managed services cannot be shared between phases/coordinators");
            }
            pipeline.push_back(item);
        }
        sources.push_back({{"coordinator_step_id", coordinator}, {"channel", channel}, {"steps", pipeline}});
        if (s.value("action",json())=="R2R.Core.TaskService") sources.back()["goal_service"]=true;
    }
    // An unmanaged chain on the same channel could send commands to the managed actors.
    for (const auto& s : plan["steps"]) {
        if (!s.is_object() || (s.value("action", json()) != "R2R.Core.OperationPipeline" && s.value("action", json()) != "R2R.Core.TaskService")) continue;
        const auto p = s.value("params", json::object());
        if (p.is_object() && p.value("record_business", json()) != true && p.contains("channel") && p["channel"].is_string())
            check(!channels.count(p["channel"].get<std::string>()), "unmanaged coordinator shares a managed channel");
    }
    return sources;
}

nlohmann::json read_business_page(const std::string& root, const std::string& sid,
                                  const json& sources, const json& options) {
    check(identifier(sid) && sources.is_array(), "invalid business source registration");
    json out = {{"schema_version", "r2r.business-page.v1"}, {"sources", sources},
                {"observations", json::array()}, {"next_cursor", nullptr},
                {"integrity", "unknown"}, {"issues", json::array()}, {"read_only", true}};
    if (sources.empty()) { out["issues"].push_back("not_recorded"); return out; }
    std::string coordinator;
    if (options.contains("business_coordinator_step_id")) {
        check(identifier(options["business_coordinator_step_id"]), "invalid business coordinator");
        coordinator = options["business_coordinator_step_id"];
    } else if (sources.size() == 1) coordinator = sources[0].at("coordinator_step_id");
    else { out["issues"].push_back("select_coordinator"); return out; }
    json source;
    for (const auto& s : sources) if (s.at("coordinator_step_id") == coordinator) source = s;
    check(!source.is_null(), "business coordinator is not registered");
    check(!options.contains("business_request_id"), "request filtering belongs to episode projection; do not omit causal events");
    size_t limit = 50;
    if (options.contains("business_limit")) {
        check(options["business_limit"].is_number_integer(), "business_limit must be integer");
        auto n = options["business_limit"].get<int64_t>();
        check(n >= 1 && n <= 200, "business_limit must be 1..200"); limit = n;
    }
    Fd dir(directory(std::filesystem::path(root) / sid));
    if (root.empty() || dir.value < 0) { out["issues"].push_back("source_unavailable"); return out; }
    Fd fd(openat(dir.value, (coordinator + ".observations.jsonl").c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat st{};
    if (fd.value < 0 || fstat(fd.value, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077)) {
        out["issues"].push_back("source_unavailable_or_unsafe"); return out;
    }
    if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > kSource) {
        out["issues"].push_back("source_quota_exceeded"); return out;
    }
    size_t offset = 0, end = static_cast<size_t>(st.st_size);
    if (options.contains("business_cursor")) {
        check(options["business_cursor"].is_string() && options["business_cursor"].get<std::string>().size() <= 1024, "invalid business cursor");
        auto c = strict_json(options["business_cursor"]);
        check(c.is_object() && c.value("session", "") == sid && c.value("coordinator", "") == coordinator &&
              c.value("inode", uint64_t(0)) == static_cast<uint64_t>(st.st_ino) &&
              c.value("device", uint64_t(0)) == static_cast<uint64_t>(st.st_dev) &&
              c.at("offset").is_number_unsigned() && c.at("end").is_number_unsigned(), "stale or invalid business cursor");
        offset = c["offset"].get<size_t>(); end = c["end"].get<size_t>();
        check(offset <= end && end <= static_cast<size_t>(st.st_size), "truncated business snapshot");
        if (offset) { char prev; check(pread(fd.value, &prev, 1, offset-1) == 1 && prev == '\n', "unaligned business cursor"); }
    }
    out["from_start"] = (offset == 0);
    out["snapshot_bytes"] = end;
    size_t page_bytes = 0;
    while (offset < end && out["observations"].size() < limit && page_bytes < kPage) {
        auto raw = line_at(fd.value, offset, end);
        if (raw.empty() || raw.back() != '\n' || raw.size() > kRecord) {
            out["issues"].push_back(raw.size() > kRecord ? "record_quota_exceeded" : "partial_record"); break;
        }
        try {
            auto e = strict_json(raw); validate_record(e, sid, source);
            out["observations"].push_back(e);
        } catch (...) { out["issues"].push_back("invalid_record"); break; }
        offset += raw.size(); page_bytes += raw.size();
    }
    if (!out["issues"].empty()) out["integrity"] = "incomplete";
    else if (offset < end) {
        out["next_cursor"] = json({{"session", sid}, {"coordinator", coordinator}, {"inode", st.st_ino},
                                    {"device", st.st_dev}, {"offset", offset}, {"end", end}}).dump();
    }
    // Even a complete byte prefix isn't a complete business execution; projection
    // must verify acceptance, dispatch/result correlation, terminal and evidence.
    out["snapshot_complete"] = offset == end && out["issues"].empty();
    return out;
}
}
