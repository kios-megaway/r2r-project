#include "r2r/collab/task_journal.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include "r2r/transport/stream_sha256.hpp"

namespace fs = std::filesystem;

namespace r2r::collab {

nlohmann::json SessionSummary::to_json() const {
    nlohmann::json j;
    j["session_id"] = session_id;
    j["task_name"] = task_name;
    j["started_us"] = started_us;
    j["ended_us"] = ended_us;
    j["status"] = status;
    j["total_steps"] = total_steps;
    j["completed_steps"] = completed_steps;
    j["failed_steps"] = failed_steps;
    // Unconditionally output failed fields (empty string / NONE if no failure): missing fields and fields are empty
    // There are two situations in which the model is asked to judge whether the key exists.
    j["first_failed_step"] = first_failed_step;
    j["first_error_class"] = error_class_to_string(first_error_class);
    j["first_error_detail"] = first_error_detail;
    if (!stop_confirmation.empty()) j["stop_confirmation"] = stop_confirmation;
    j["task_description"] = task_description;
    j["context_id"] = context_id;
    if (!flow_ref.is_null()) {
        j["flow_ref"] = flow_ref;
        j["execution_bindings"] = execution_bindings;
    }
    if (ended_us > started_us && started_us > 0) {
        j["duration_ms"] = (ended_us - started_us) / 1000;
    } else {
        j["duration_ms"] = 0;
    }
    return j;
}

void TaskJournal::set_log_dir(const std::string& dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    log_dir_ = dir;
    dir_ready_ = false;
    if (log_dir_.empty()) return;

    std::error_code ec;
    fs::create_directories(log_dir_, ec);
    if (ec) {
        // Can't keep the log going, should not let the task fail -- it's the end upside. It's the net memory.
        spdlog::warn("[Journal] 无法创建日志目录 {}: {}，退化为纯内存模式", log_dir_,
                     ec.message());
        log_dir_.clear();
        return;
    }
    dir_ready_ = true;
    spdlog::info("[Journal] 会话日志目录: {}", log_dir_);
}

std::string TaskJournal::path_for_locked(const std::string& session_id) const {
    // session_id was produced by generate_uuid (sess_xxxxxxxx / sess_dyn_xxxxxxxx).
    // Without a path separator. It can also come from dispatch at a remote node, so it can be purified once:
    // A session_id with a ../ will get the log out of the directory.
    std::string safe;
    safe.reserve(session_id.size());
    for (char c : session_id) {
        safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') ? c : '_';
    }
    return (fs::path(log_dir_) / (safe + ".jsonl")).string();
}

void TaskJournal::write_line_locked(const TaskEvent& e) {
    if (!dir_ready_ || log_dir_.empty()) return;

    // Every time append turns on a file, it looks like it's wasted, but in two ways:
    //   The event that 1) daemon wrote when it was SIGKILL must be on the disk (not relying on a breakdown or flush)
    //   2) does not need to hold a N file handle for a N session
    // The frequency of events is "a few" per step, not a frame -- the cost is negligible.
    std::ofstream f(path_for_locked(e.session_id), std::ios::app);
    if (!f) {
        spdlog::warn("[Journal] 写入失败: {}", path_for_locked(e.session_id));
        return;
    }
    f << e.to_json().dump() << "\n";
}

void TaskJournal::apply_to_summary_locked(SessionRecord& rec, const TaskEvent& e) {
    if (e.status == "COMPILATION_COMPLETED" && e.result.is_array()) {
        rec.business_sources = nlohmann::json::array();
        for (const auto& a : e.result)
            if (a.is_object() && a.contains("business_source")) rec.business_sources.push_back(a["business_source"]);
    }
    auto& s = rec.summary;
    if (s.session_id.empty()) {
        s.session_id = e.session_id;
        s.task_name = e.task_name;
        s.started_us = e.timestamp_us;
    }
    if (!e.task_name.empty()) s.task_name = e.task_name;
    if ((e.status == "SESSION_CANCELLED" || e.status == "SESSION_STOP_CONFIRMATION") && e.result.is_object())
        s.stop_confirmation = e.result.value("stop_confirmation", s.stop_confirmation);
    // Idem mode: only LLM plan paths fill these two fields (COMPILATION_COMPLETED)
    // Events) The remaining incidents are left blank to avoid flushing out the values already obtained.
    if (!e.task_description.empty()) s.task_description = e.task_description;
    if (!e.context_id.empty()) s.context_id = e.context_id;
    if (e.status == "COMPILATION_COMPLETED" && !e.flow_ref.is_null()) s.flow_ref = e.flow_ref;
    if (e.status == "RUNNING" && !e.execution_binding.is_null() && !e.step_id.empty() &&
        e.flow_ref == s.flow_ref && !s.flow_ref.is_null() &&
        (s.execution_bindings.contains(e.step_id) || s.execution_bindings.size() < 256)) {
        s.execution_bindings[e.step_id] = e.execution_binding;
    }

    // RUNNING is the ordinary-mode hot path. Its metadata is handled above;
    // avoid all debug projection/status dispatch for the common transition.
    if(!rec.materialize && e.status=="RUNNING") {
        if(!e.step_id.empty()) {
            auto [it,inserted]=rec.step_states.try_emplace(e.step_id,0);
            if(inserted)++s.total_steps;
            if(it->second==1)--s.completed_steps;else if(it->second==2)--s.failed_steps;
            it->second=0;
        }
        return;
    }
    if(e.status=="SESSION_CREATED")rec.materialize=true;
    if(rec.materialize) {
        if (e.status == "SESSION_CREATED") { rec.definition = e.result; rec.definition_cursor=e.journal_cursor; }
        if (e.status == "DEBUG_STATE" && e.result.is_object() &&
            (!rec.debug.is_object() || e.result.value("revision",uint64_t(0)) >= rec.debug.value("revision",uint64_t(0)))) rec.debug = e.result;
        if (e.status == "COMPILATION_COMPLETED" || e.status == "FLOW_COMPILED")
            rec.structure[e.status + ":" + e.step_id] = e;
        if ((e.status == "COMPILATION_COMPLETED" || e.status == "FLOW_COMPILED") && e.result.is_array())
            for(const auto& item:e.result) {
                const auto id=item.value("step_id",std::string());if(id.empty())continue;
                if(rec.step_states.try_emplace(id,0).second)++s.total_steps;
                if(!rec.steps.count(id)) {
                    TaskEvent pending;pending.session_id=e.session_id;pending.task_name=e.task_name;
                    pending.step_id=id;pending.action=item.value("action",std::string());pending.node_uid=item.value("assigned_node",std::string());
                    pending.status="PENDING";pending.timestamp_us=e.timestamp_us;pending.journal_cursor=e.journal_cursor;
                    rec.steps.emplace(id,std::move(pending));
                }
            }
        if (e.status=="INPUT_RESOLVED" || e.status=="ARTIFACTS" || e.status=="SERVICE_ADMITTED" || e.status=="STREAM_SAMPLE")
            rec.details[e.step_id+":"+e.status]=e;
        if(e.status=="TASK_INPUT")rec.details["source:"+e.action]=e;
    }
    if (!e.step_id.empty()) {
        auto [it,inserted]=rec.step_states.try_emplace(e.step_id,0);
        if(inserted)++s.total_steps;
        const bool completed=e.status=="COMPLETED",failed=e.status=="FAILED" || e.status=="TIMEOUT";
        const bool execution=completed || failed || ((rec.materialize || it->second!=0) &&
            (e.status=="RUNNING" || e.status=="CANCELLED" || e.status=="SKIPPED" || e.status=="RETRYING" ||
             e.status=="KILLED" || e.status.rfind("ACTIVITY_",0)==0));
        if(execution) {
            const uint8_t state=completed?1:failed?2:0;
            if(it->second!=state) {
                if(it->second==1)--s.completed_steps;else if(it->second==2)--s.failed_steps;
                if(state==1)++s.completed_steps;else if(state==2)++s.failed_steps;
                it->second=state;
            }
            if(rec.materialize)rec.steps[e.step_id]=e;
            if(state==2 && s.first_failed_step.empty()) {
                s.first_failed_step=e.step_id;s.first_error_class=e.error_class;s.first_error_detail=e.error_detail;
            }
        }
    }

    // Session level state. SESSION_* is a visible session event for the scheduler;
    // Step events do not change the status of the session - failure of a step does not amount to failure of the session (may try again, but it is not possible to be able to do so).
    // It can also be the normal end of the background step.
    if (e.status == "SESSION_COMPLETED") {
        s.status = "COMPLETED";
        s.ended_us = e.timestamp_us;
    } else if (e.status == "SESSION_FAILED") {
        s.status = "FAILED";
        s.ended_us = e.timestamp_us;
        // Could not close temporary folder: %s
        //
        // The failure of the start-up phase (cannot compile DAG, bid not accepted) did not result in a step-by-step event.
        // So the "first failure by step" branch up there will never be executed --
        // first_error_detail is empty in summary, and list_sessions returns only summary.
        // And the result is that the model sees FAILED without seeing why, and it has to pull session_report again.
        // That's what's happening: detail is complete in the landing event, and list_sessions is empty.
        if (s.first_error_detail.empty()) {
            s.first_error_class = e.error_class;
            s.first_error_detail = e.error_detail;
        }
    } else if (e.status == "SESSION_CANCELLED") {
        s.status = "CANCELLED";
        s.ended_us = e.timestamp_us;
        // Consistency with SESSION_FAILED: error_class/detail is also required for session-level events.
        // If you don't fill it out, list_sessions can only see the CANCELLED state, and you can't see who canceled it.
        // This is the basis for the distinction between "user's initiative to stop" and "step failure leads to suspension".
        if (s.first_error_detail.empty()) {
            s.first_error_class = e.error_class;
            s.first_error_detail = e.error_detail;
        }
    }
    if (s.status != "RUNNING" && rec.debug.is_object()) rec.debug["state"]="CLOSED";
}

void TaskJournal::set_session_end_handler(SessionEndHandler handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    on_session_end_ = std::move(handler);
}

static bool is_terminal_status(const std::string& st) {
    return st == "COMPLETED" || st == "FAILED" || st == "CANCELLED";
}

uint64_t TaskJournal::append(const TaskEvent& incoming) {
    auto e = incoming;
    if (e.session_id.empty()) return 0;

    std::unique_lock<std::mutex> lock(mutex_);

    auto it = sessions_.find(e.session_id);
    if (it == sessions_.end()) {
        // New session: Discontinuation of an extended session to avoid the accumulation of a long-standing process.
        while (session_order_.size() >= kMaxSessionsInMemory && !session_order_.empty()) {
            const std::string& oldest = session_order_.front();
            sessions_.erase(oldest);
            session_order_.pop_front();
        }
        session_order_.push_back(e.session_id);
        it = sessions_.emplace(e.session_id, SessionRecord{}).first;
        live_sessions_.insert(e.session_id);
        // Recover a monotonic cursor even when an active session was evicted.
        if (dir_ready_) {
            std::ifstream input(path_for_locked(e.session_id));
            std::string line;
            while (std::getline(input, line)) {
                try {
                    auto old = TaskEvent::from_json(nlohmann::json::parse(line));
                    if (old.session_id != e.session_id) continue;
                    auto& rec = it->second;
                    apply_to_summary_locked(rec, old);
                    rec.dropped_events = std::max(rec.dropped_events + 1, size_t(old.journal_cursor));
                } catch (const std::exception&) { }
            }
        }
    }

    e.journal_cursor = it->second.dropped_events + it->second.events.size() + 1;
    const bool was_terminal = is_terminal_status(it->second.summary.status);
    apply_to_summary_locked(it->second, e);
    const bool terminal=is_terminal_status(it->second.summary.status);
    if(terminal)live_sessions_.erase(e.session_id);
    // Notify only at the moment of "non-finality"; the late event after the event is no longer triggered
    const bool fire = !was_terminal && terminal && on_session_end_;

    const auto cursor=e.journal_cursor;
    it->second.events.push_back(std::move(e));
    while (it->second.events.size() > kMaxEventsPerSession) {
        it->second.events.pop_front();
        it->second.dropped_events++;
    }

    write_line_locked(it->second.events.back());

    if (fire) {
        SessionSummary snapshot = it->second.summary;
        SessionEndHandler handler = on_session_end_;
        lock.unlock();
        handler(snapshot);
    }
    return cursor;
}

std::vector<SessionSummary> TaskJournal::list_sessions(size_t limit) const {
    std::map<std::string, SessionSummary> found;
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [id, rec] : sessions_) found[id] = rec.summary;
        if (dir_ready_) dir = log_dir_;
    }
    if (!dir.empty()) {
        std::error_code ec;
        for (const auto& file : fs::directory_iterator(dir, ec)) {
            if (file.path().extension() != ".jsonl") continue;
            auto id = file.path().stem().string();
            if (!found.count(id)) if (auto summary = get_session(id)) found[id] = *summary;
        }
    }
    std::vector<SessionSummary> out;
    for (const auto& [_, summary] : found) out.push_back(summary);
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return a.started_us == b.started_us ? a.session_id < b.session_id : a.started_us > b.started_us;
    });
    if (out.size() > limit) out.resize(limit);
    return out;
}

std::optional<SessionSummary> TaskJournal::get_session(const std::string& session_id) const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(session_id);
        if (it != sessions_.end()) return it->second.summary;
    }
    SessionRecord rec;
    for (const auto& e : get_events(session_id))
        apply_to_summary_locked(rec, e);
    if (rec.summary.session_id.empty()) return std::nullopt;
    // Historical execution is never reported as a running process after restart.
    {std::lock_guard<std::mutex> lock(mutex_);
     if (rec.summary.status == "RUNNING" && !live_sessions_.count(session_id)) rec.summary.status = "INTERRUPTED";}
    return rec.summary;
}

std::vector<TaskEvent> TaskJournal::state_events(const std::string& id) const {
    SessionRecord rec;rec.materialize=true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(id);
        if (it != sessions_.end() && it->second.materialize) {
            std::vector<TaskEvent> out;
            for (const auto& [_, e] : it->second.structure) out.push_back(e);
            for (const auto& [_, e] : it->second.steps) out.push_back(e);
            return out;
        }
    }
    for (const auto& e : get_events(id)) apply_to_summary_locked(rec, e);
    std::vector<TaskEvent> out;
    for (const auto& [_, e] : rec.structure) out.push_back(e);
    for (const auto& [_, e] : rec.steps) out.push_back(e);
    return out;
}

nlohmann::json TaskJournal::snapshot(const std::string& id) const {
    auto format = [&](const SessionRecord& rec, size_t cursor, bool live) {
        nlohmann::json steps = nlohmann::json::array(), structure = nlohmann::json::array(), details = nlohmann::json::array();
        for (const auto& [_, e] : rec.steps) steps.push_back(e.to_json());
        for (const auto& [_, e] : rec.structure) structure.push_back(e.to_json());
        for (const auto& [_, e] : rec.details) details.push_back(e.to_json());
        auto summary = rec.summary;
        if (!live && summary.status == "RUNNING") summary.status = "INTERRUPTED";
        return nlohmann::json{{"session_id", id}, {"summary", summary.to_json()}, {"cursor", cursor},
            {"steps", steps}, {"structure", structure}, {"details",details}, {"definition", rec.definition},
            {"definition_cursor",rec.definition_cursor}, {"debug", rec.debug}};
    };
    size_t watermark=0;bool cached=false,live=false;std::optional<SessionSummary> summary;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(id);
        live=live_sessions_.count(id)>0;
        if (it != sessions_.end()) {
            if(it->second.materialize)return format(it->second,it->second.dropped_events+it->second.events.size(),live);
            watermark=it->second.dropped_events+it->second.events.size();cached=true;summary=it->second.summary;
        }
    }
    SessionRecord rec;rec.materialize=true;size_t cursor=0;
    for (const auto& e : get_events(id)) {
        const auto index=std::max(cursor+1,size_t(e.journal_cursor));
        if(cached && index>watermark)break;
        cursor=index;apply_to_summary_locked(rec,e);
    }
    if(summary)rec.summary=*summary;
    return format(rec,cached?watermark:cursor,live);
}

std::vector<TaskEvent> TaskJournal::recent_events(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it=sessions_.find(session_id);
    if(it==sessions_.end())return {};
    return {it->second.events.begin(),it->second.events.end()};
}

std::vector<TaskEvent> TaskJournal::get_events(const std::string& session_id) const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(session_id);
        if (it != sessions_.end() && (!it->second.dropped_events || !dir_ready_)) {
            return std::vector<TaskEvent>(it->second.events.begin(), it->second.events.end());
        }
    }

    std::string path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!dir_ready_ || log_dir_.empty()) return {};
        path = path_for_locked(session_id);
    }

    std::ifstream f(path);
    if (!f) return {};

    std::vector<TaskEvent> out;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        try {
            out.push_back(TaskEvent::from_json(nlohmann::json::parse(line)));
        } catch (const std::exception&) {
            // The single-line damage (which was SIGKILL during writing) should not allow the whole flash drive to fail.
            // The addition of the last line may be incomplete, which is inherent in JSONL.
            continue;
        }
    }
    return out;
}

nlohmann::json TaskJournal::business_sources(const std::string& session_id) const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(session_id);
        if (it != sessions_.end()) return it->second.business_sources;
    }
    auto sources = nlohmann::json::array();
    for (const auto& e : get_events(session_id))
        if (e.status == "COMPILATION_COMPLETED" && e.result.is_array())
            for (const auto& a : e.result)
                if (a.is_object() && a.contains("business_source")) sources.push_back(a["business_source"]);
    return sources;
}

nlohmann::json TaskJournal::events_page(const std::string& session_id, size_t after, size_t limit) const {
    if (limit == 0 || limit > 1000) throw std::invalid_argument("limit must be between 1 and 1000");
    using Json = nlohmann::json;
    Json page = Json::array();
    size_t first = 1, total = 0, next = after, bytes = 0;
    bool memory = false, gap = false, full = false;
    const auto add = [&](const TaskEvent& event, size_t cursor) {
        if (full || cursor <= after || page.size() >= limit) return;
        auto item = event.to_json();
        item["journal_cursor"] = cursor;
        auto size = item.dump().size();
        // Large payloads belong to Blob/Stream. Keep this control response bounded.
        if (size > 1024 * 1024) {
            item = {{"session_id",session_id},{"step_id",event.step_id},{"status",event.status},
                    {"timestamp_us",event.timestamp_us},{"journal_cursor",cursor},
                    {"payload_omitted",true},{"payload_ref",{{"session_id",session_id},{"cursor",cursor}}}};
            size = item.dump().size();
        }
        if (!page.empty() && bytes + size > 2 * 1024 * 1024) { full = true; return; }
        bytes += size;
        page.push_back(std::move(item));
        next = cursor;
    };
    std::string path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(session_id);
        if (it != sessions_.end()) {
            memory = true;
            first = it->second.dropped_events + 1;
            total = it->second.dropped_events + it->second.events.size();
            gap = after < first - 1;
            if (gap && dir_ready_) { memory = false; path = path_for_locked(session_id); first = 1; gap = false; total = 0; }
            if (memory) for (const auto& event : it->second.events) {
                const auto before = page.size();
                add(event, event.journal_cursor);
                if (page.size() == before && event.journal_cursor > after) break;
            }
        } else if (dir_ready_) path = path_for_locked(session_id);
    }
    if (!memory && !path.empty()) {
        // Stream old JSONL instead of allocating the entire historical journal.
        std::ifstream input(path);
        std::string line;
        while (std::getline(input,line)) {
            try {
                auto event = TaskEvent::from_json(Json::parse(line));
                if (event.session_id != session_id) continue;
                total = std::max(total + 1, size_t(event.journal_cursor));
                if (total > after && page.empty() && total > after + 1) { first = total; gap = true; }
                if (!full && page.size() < limit && total > after) {
                    if (total > next + 1) gap = true;
                    add(event,total);
                }
            } catch (const std::exception&) { }
        }
    }
    // Future cursors are invalid, not a reason to rewind and replay old events.
    if (total && after > total) throw std::invalid_argument("after exceeds the session journal cursor");
    return {{"events",page},{"after",after},{"next_cursor",next},{"has_more",next < total},
            {"gap",gap},{"first_cursor",first},{"total",total}};
}

nlohmann::json TaskJournal::event_payload(const std::string& id,size_t cursor,size_t offset,size_t limit) const {
    if(!cursor || !limit || limit>128*1024)throw std::invalid_argument("cursor must be positive; limit must be 1..131072");
    std::optional<TaskEvent> event;std::string path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(auto it=sessions_.find(id);it!=sessions_.end())
            for(const auto& item:it->second.events)if(item.journal_cursor==cursor){event=item;break;}
        if(!event && dir_ready_)path=path_for_locked(id);
    }
    if(!event && !path.empty()) {
        std::ifstream file(path);std::string line;size_t index=0;
        while(std::getline(file,line))try {
            auto item=TaskEvent::from_json(nlohmann::json::parse(line));
            index=std::max(index+1,size_t(item.journal_cursor));
            if(item.session_id==id && index==cursor){event=std::move(item);break;}
        }catch(const std::exception&){}
    }
    if(!event)throw std::invalid_argument("event payload unavailable");
    const auto value=event->to_json().dump();
    if(offset>value.size())throw std::invalid_argument("offset exceeds payload size");
    const auto end=std::min(value.size(),offset+limit);
    static constexpr char hex[]="0123456789abcdef";std::string data;data.reserve((end-offset)*2);
    for(size_t i=offset;i<end;++i){const auto byte=static_cast<unsigned char>(value[i]);data+=hex[byte>>4];data+=hex[byte&15];}
    return {{"session_id",id},{"cursor",cursor},{"offset",offset},{"next_offset",end},
        {"total_bytes",value.size()},{"has_more",end<value.size()},{"encoding","hex"},{"data",data}};
}

nlohmann::json TaskJournal::store_artifact(const std::vector<uint8_t>& data) {
    if(data.size()>128*1024*1024)return {{"available",false},{"reason","capture_limit"},{"size_bytes",data.size()}};
    std::string directory;
    {std::lock_guard<std::mutex> lock(mutex_);if(dir_ready_)directory=log_dir_;}
    if(directory.empty())return {{"available",false},{"reason","persistence_disabled"}};
    r2r::transport::StreamSha256 hash;
    if(!hash.valid())return {{"available",false},{"reason","digest_failed"}};
    hash.update(data.data(),data.size());
    const auto id=hash.finalize();if(id.empty())return {{"available",false},{"reason","digest_failed"}};
    const auto dir=fs::path(directory)/"artifacts";
    std::error_code error;fs::create_directories(dir,error);
    if(error)return {{"available",false},{"reason","storage_unavailable"}};
    const auto target=dir/(id+".bin");
    if(!fs::exists(target)) {
        const auto temporary=dir/(id+"."+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+".tmp");
        std::ofstream file(temporary,std::ios::binary);file.write(reinterpret_cast<const char*>(data.data()),data.size());file.close();
        if(!file){fs::remove(temporary,error);return {{"available",false},{"reason","write_failed"}};}
        fs::rename(temporary,target,error);
        if(error){fs::remove(temporary,error);return {{"available",false},{"reason","write_failed"}};}
    }
    return {{"available",true},{"artifact_id",id},{"sha256",id},{"size_bytes",data.size()}};
}
nlohmann::json TaskJournal::read_artifact(const std::string& id,size_t offset,size_t limit) const {
    if(id.size()!=64 || id.find_first_not_of("0123456789abcdef")!=std::string::npos || !limit || limit>128*1024)
        throw std::invalid_argument("invalid artifact_id or limit (1..131072)");
    std::string directory;{std::lock_guard<std::mutex> lock(mutex_);if(dir_ready_)directory=log_dir_;}
    if(directory.empty())throw std::invalid_argument("artifact persistence is disabled");
    std::ifstream file(fs::path(directory)/"artifacts"/(id+".bin"),std::ios::binary|std::ios::ate);
    if(!file)throw std::invalid_argument("artifact unavailable");
    const auto size=static_cast<size_t>(file.tellg());if(offset>size)throw std::invalid_argument("offset exceeds artifact size");
    const auto count=std::min(limit,size-offset);std::vector<unsigned char> data(count);
    file.seekg(offset);file.read(reinterpret_cast<char*>(data.data()),count);
    if(!file)throw std::runtime_error("artifact read failed");
    static constexpr char hex[]="0123456789abcdef";std::string encoded;encoded.reserve(count*2);
    for(auto byte:data){encoded+=hex[byte>>4];encoded+=hex[byte&15];}
    return {{"artifact_id",id},{"offset",offset},{"next_offset",offset+count},{"total_bytes",size},
        {"has_more",offset+count<size},{"encoding","hex"},{"data",encoded}};
}

nlohmann::json TaskJournal::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t total_events = 0, dropped = 0;
    for (const auto& [_, rec] : sessions_) {
        total_events += rec.events.size();
        dropped += rec.dropped_events;
    }
    nlohmann::json j;
    j["sessions_in_memory"] = sessions_.size();
    j["events_in_memory"] = total_events;
    // Report the number of phase-outs: if you do not report the 2000 Article in the memory, it will be misinterpreted as the 2000 Article in total.
    j["events_dropped"] = dropped;
    j["log_dir"] = log_dir_;
    j["persistent"] = dir_ready_;
    return j;
}

}  // namespace r2r::collab
