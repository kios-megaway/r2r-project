#include "r2r/collab/session_debugger.hpp"
#include <stdexcept>
#include <algorithm>
#include <cctype>

namespace r2r::collab {
using Json = nlohmann::json;
void redact_debug_value(Json& value) {
    static const std::set<std::string> credentials={"__token","api_key","apikey","password","passwd","access_token","refresh_token","authorization","secret","cluster_secret"};
    if(value.is_object())for(auto& item:value.items()) {
        auto key=item.key();std::transform(key.begin(),key.end(),key.begin(),[](unsigned char c){return c=='-'?'_':std::tolower(c);});
        if(credentials.count(key))item.value()="[REDACTED]";else redact_debug_value(item.value());
    } else if(value.is_array())for(auto& child:value)redact_debug_value(child);
}
void SessionDebugger::validate(const Json& p) {
    if (!p.is_object()) throw std::invalid_argument("debug must be an object");
    for (const auto& item : p.items())
        if (item.key() != "start_paused" && item.key() != "breakpoints" && item.key() != "capture_inputs" && item.key() != "capture_blobs")
            throw std::invalid_argument("unknown debug option: " + item.key());
    for (const auto* key : {"start_paused", "capture_inputs", "capture_blobs"})
        if (p.contains(key) && !p[key].is_boolean()) throw std::invalid_argument(std::string(key) + " must be boolean");
    if (p.contains("breakpoints")) {
        if (!p["breakpoints"].is_array() || p["breakpoints"].size() > 1024)
            throw std::invalid_argument("breakpoints must be an array of at most 1024 step IDs");
        for (const auto& id : p["breakpoints"])
            if (!id.is_string() || id.get<std::string>().empty() || id.get<std::string>().size() > 256)
                throw std::invalid_argument("invalid breakpoint step ID");
    }
}
SessionDebugger::SessionDebugger(const Json& p) {
    validate(p); paused_ = p.value("start_paused", false);
    for (const auto& id : p.value("breakpoints", Json::array())) breakpoints_.insert(id.get<std::string>());
}
Json SessionDebugger::snapshot_locked() const {
    Json ready = Json::array();
    for (const auto& [id, p] : pending_) ready.push_back({{"step_id", id}, {"structural", p.structural}, {"definition_id", p.definition}});
    return {{"enabled", true}, {"revision", revision_},
            {"state", closed_ ? "CLOSED" : stepping_ ? "STEPPING" : paused_ ? (active_.empty() ? "PAUSED" : "PAUSING") : "RUNNING"},
            {"breakpoints", breakpoints_}, {"breakpoint_hit", hit_}, {"active_steps", active_}, {"ready", ready}};
}
void SessionDebugger::update_clock_locked() const {
    const auto now=std::chrono::steady_clock::now();
    if(paused_ && !stepping_)suspended_+=now-last_clock_;
    last_clock_=now;
}
std::chrono::steady_clock::time_point SessionDebugger::clock() const {
    std::lock_guard<std::mutex> lock(mutex_);update_clock_locked();return last_clock_-suspended_;
}
Json SessionDebugger::snapshot() const { std::lock_guard<std::mutex> lock(mutex_); return snapshot_locked(); }
bool SessionDebugger::admit(const std::string& id, bool structural, Launch launch, const std::string& definition) {
    std::lock_guard<std::mutex> lock(mutex_);
    update_clock_locked();
    if (closed_) return false;
    if (active_.count(id) || pending_.count(id)) return false;
    const bool breakpoint = breakpoints_.count(id) || (!definition.empty() && breakpoints_.count(definition));
    if (breakpoint && !paused_) { paused_ = true; hit_ = id; ++revision_; }
    // Structural expansion never consumes the single executable-node credit.
    const bool can_step = stepping_ && credits_ && (selected_.empty() || selected_ == id);
    if ((!paused_ && !breakpoint) || (structural && !breakpoint) || (can_step && (!structural || !breakpoint))) {
        if (!structural) { active_.insert(id); if (can_step) --credits_; }
        ++revision_; return true;
    }
    if (stepping_ && credits_ && structural && breakpoint) { stepping_=false;credits_=0;hit_=id; }
    pending_.emplace(id, Pending{structural, std::move(launch), definition}); ++revision_; return false;
}
void SessionDebugger::settled(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    update_clock_locked();
    if (!active_.erase(id)) return;
    if (stepping_ && !credits_ && active_.empty()) stepping_ = false;
    ++revision_;
}
void SessionDebugger::interrupt(const std::vector<std::string>& ids) {
    std::vector<Launch> cancelled;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for(const auto& id:ids)if(auto it=pending_.find(id);it!=pending_.end()) {
            cancelled.push_back(std::move(it->second.launch));pending_.erase(it);
        }
        ++revision_;
    }
    for(auto& launch:cancelled)launch();
}
Json SessionDebugger::control(const std::string& action, const Json& p) {
    std::vector<Launch> launches;
    Json result;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        update_clock_locked();
        if (closed_) throw std::runtime_error("debug session is closed");
        const auto request=p.value("request_id",std::string());
        if(request.size()>128 || request.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos)
            throw std::invalid_argument("invalid debug request_id");
        auto identity=p;identity.erase("__token");identity["action"]=action;
        const auto encoded=identity.dump();
        if(!request.empty())if(auto it=receipts_.find(request);it!=receipts_.end()) {
            if(it->second.first!=encoded)throw std::runtime_error("DEBUG_REQUEST_CONFLICT");
            auto receipt=it->second.second;receipt["duplicate"]=true;return receipt;
        }
        if (p.contains("expected_revision") && p.at("expected_revision") != revision_)
            throw std::runtime_error("DEBUG_REVISION_CONFLICT");
        if (action == "pause") { paused_ = true; stepping_ = false; credits_ = 0; }
        else if (action == "breakpoints") {
            validate(Json{{"breakpoints", p.at("breakpoints")}});
            breakpoints_.clear(); for (const auto& id : p.at("breakpoints")) breakpoints_.insert(id.get<std::string>());
        } else if (action == "continue" || action == "step") {
            if (action == "step" && (!paused_ || !active_.empty() || stepping_))
                throw std::runtime_error("single step requires PAUSED with no in-flight executable steps");
            const auto selected=p.value("step_id",std::string());
            if (!selected.empty() && !pending_.count(selected)) throw std::invalid_argument("step_id is not ready");
            paused_ = action == "step"; stepping_ = paused_; credits_ = paused_ ? 1 : 0;
            selected_ = selected; const auto crossed=hit_; hit_.clear();
            auto release = [&](auto it) {
                if (!it->second.structural) { active_.insert(it->first); if (action=="step") --credits_; }
                else if(action=="step") selected_.clear();
                launches.push_back(std::move(it->second.launch)); return pending_.erase(it);
            };
            if(action=="continue" && !crossed.empty()) {
                if(auto it=pending_.find(crossed);it!=pending_.end())release(it);
            }
            for (auto it = pending_.begin(); it != pending_.end();) {
                const bool breakpoint=breakpoints_.count(it->first) || breakpoints_.count(it->second.definition);
                if(action=="continue" && breakpoint && it->first!=crossed) {
                    paused_=true;hit_=it->first;break;
                }
                if (paused_ && (!selected_.empty() && selected_ != it->first)) { ++it; continue; }
                if (paused_ && !it->second.structural && !credits_) { ++it; continue; }
                it = release(it);
            }
        } else throw std::invalid_argument("unknown debug action");
        ++revision_; result = snapshot_locked();
        if(!request.empty()) {
            receipts_[request]={encoded,result};receipt_order_.push_back(request);
            if(receipt_order_.size()>128){receipts_.erase(receipt_order_.front());receipt_order_.pop_front();}
        }
    }
    for (auto& launch : launches) launch();
    return result;
}
void SessionDebugger::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true; pending_.clear(); active_.clear(); ++revision_;
}
}
