#pragma once

#include <nlohmann/json.hpp>
#include <cmath>
#include <stdexcept>
#include <set>
#include <string>
#include <vector>

namespace r2r::core {

// Keep this validator in sync with r2r/spec_validation.py. Absence of the whole
// object preserves the existing scheduler; an explicit object opts into metadata.
inline std::vector<std::string> validate_scheduling_contract(const nlohmann::json& value) {
    std::vector<std::string> errors;
    auto fail = [&](const std::string& field, const std::string& message) {
        errors.push_back("scheduling" + (field.empty() ? "" : "." + field) + ": " + message);
    };
    if (!value.is_object()) {
        fail("", "must be an object");
        return errors;
    }
    const std::set<std::string> fields = {"routing_mode", "priority_class", "preemptible",
        "stateful_handoff", "handoff_fallback", "min_replicas", "max_replicas", "deadline_ms", "target_miss_rate", "replica_safe", "state_format", "ram_mb", "vram_mb", "idle_timeout_ms", "state_model", "stream"};
    for (auto it = value.begin(); it != value.end(); ++it)
        if (!fields.count(it.key())) fail(it.key(), "unknown scheduling field");
    auto choice = [&](const char* key, const std::set<std::string>& allowed) {
        if (value.contains(key) && (!value[key].is_string() || !allowed.count(value[key].get<std::string>())))
            fail(key, "invalid scheduling value");
    };
    choice("routing_mode", {"affinity", "pool"});
    choice("priority_class", {"critical", "high", "normal", "low"});
    choice("handoff_fallback", {"none", "pause_resume"});
    choice("state_model", {"partitioned", "mergeable"});
    for (const char* key : {"preemptible", "stateful_handoff", "replica_safe"})
        if (value.contains(key) && !value[key].is_boolean()) fail(key, "must be a boolean");
    if(value.contains("stream")) {
        const auto& stream=value["stream"];
        if(!stream.is_object()) fail("stream","must be an object");
        else {
            const std::set<std::string> allowed={"input_mode","output_mode","partition_key","processing","queue_capacity","frame_timeout_ms","retry_safe","output_pacing"};
            for(const auto& field:stream.items())if(!allowed.count(field.key()))fail("stream."+field.key(),"unknown stream field");
            for(const auto& field: {std::string("input_mode"),std::string("output_mode")}) {
                const auto v=stream.value(field,nlohmann::json());
                const auto choices=field=="input_mode"?std::set<std::string>{"partitioned","broadcast"}:std::set<std::string>{"latest","ordered"};
                if(!v.is_string() || !choices.count(v.get<std::string>()))fail("stream."+field,"invalid stream policy");
            }
            if(stream.contains("output_pacing")) {
                const auto& pacing=stream["output_pacing"];
                if(pacing!="none" && pacing!="adaptive")fail("stream.output_pacing","must be none or adaptive");
                if(pacing=="adaptive" && stream.value("output_mode",nlohmann::json())!="ordered")
                    fail("stream.output_pacing","adaptive pacing requires ordered output");
                if(pacing=="adaptive" && stream.value("input_mode",nlohmann::json())!="partitioned")
                    fail("stream.output_pacing","adaptive pacing requires partitioned input");
            }
            if(stream.contains("processing")) {
                const auto& model=stream["processing"];
                if(model!="one_to_one" && model!="zero_or_one" && model!="one_to_many") fail("stream.processing","invalid processing contract");
                if(stream.value("input_mode",nlohmann::json())!="partitioned") fail("stream.input_mode","port processing requires partitioned input");
            }
            if(stream.contains("retry_safe") && !stream["retry_safe"].is_boolean())fail("stream.retry_safe","must be a boolean");
            if(stream.contains("partition_key") && (!stream["partition_key"].is_string() || stream["partition_key"].get_ref<const std::string&>().empty()))
                fail("stream.partition_key","must be a nonempty JSON field path");
            if(stream.value("input_mode",nlohmann::json())=="partitioned" && !stream.contains("partition_key"))fail("stream.partition_key","is required for partitioned streams");
            for(const auto* field:{"queue_capacity","frame_timeout_ms"})if(stream.contains(field)) {
                const auto& n=stream[field];
                if(!n.is_number_integer() || n.get<double>()<1 || n.get<double>()>(std::string(field)=="queue_capacity"?4096:3600000))
                    fail(std::string("stream.")+field,"must be an integer in range");
            }
        }
        if(value.value("replica_safe",nlohmann::json(false))!=true)fail("stream","requires replica_safe=true");
    }
    auto replicas = [&](const char* key) {
        if (!value.contains(key)) return true;
        const auto& count = value[key];
        const bool valid = count.is_number_integer() &&
            (count.is_number_unsigned() ? count.get<uint64_t>() <= 1000000 : count.get<int64_t>() <= 1000000) &&
            (count.is_number_unsigned() ? count.get<uint64_t>() >= 1 : count.get<int64_t>() >= 1);
        if (!valid) fail(key, "must be an integer between 1 and 1000000");
        return valid;
    };
    const bool min_valid = replicas("min_replicas"), max_valid = replicas("max_replicas");
    if (min_valid && max_valid && value.value("min_replicas", 1) > value.value("max_replicas", 3))
        fail("max_replicas", "must be at least min_replicas");
    for (const char* key : {"deadline_ms", "target_miss_rate"}) {
        if (!value.contains(key)) continue;
        const auto& number = value[key];
        if (!number.is_number() || !std::isfinite(number.get<double>())) {
            fail(key, "must be a finite number");
            continue;
        }
        const double n = number.get<double>();
        if (std::string(key) == "deadline_ms" ? n <= 0 : n < 0 || n > 1)
            fail(key, std::string(key) == "deadline_ms" ? "must be positive" : "must be between 0 and 1");
    }
    for(const char* key:{"ram_mb","vram_mb"}) if(value.contains(key)) {
        const auto& n=value[key];
        if(!n.is_number() || !std::isfinite(n.get<double>()) || n.get<double>()<0 || n.get<double>()>1e9)
            fail(key,"must be a finite number between 0 and 1000000000");
    }
    if(value.contains("state_format") && (!value["state_format"].is_string() ||
        value["state_format"].get_ref<const std::string&>().empty() || value["state_format"].get_ref<const std::string&>().size()>128))
        fail("state_format","must be a nonempty string of at most 128 characters");
    if(value.contains("idle_timeout_ms") && (!value["idle_timeout_ms"].is_number_integer() ||
        value["idle_timeout_ms"].get<double>()<100 || value["idle_timeout_ms"].get<double>()>3600000))
        fail("idle_timeout_ms","must be an integer between 100 and 3600000");
    if(value.value("replica_safe",nlohmann::json(false))==true &&
        value.value("stateful_handoff",nlohmann::json(false))==true && !value.contains("state_format"))
        fail("state_format","is required for stateful replicas");
    if (value.value("routing_mode", nlohmann::json("pool")) == "pool" &&
        value.value("stateful_handoff", nlohmann::json(false)) == true &&
        value.value("state_model",nlohmann::json("partitioned"))!="mergeable")
        fail("stateful_handoff", "requires affinity routing");
    return errors;
}

struct SchedulingContract {
    std::string routing_mode = "pool";
    std::string priority_class = "normal";
    bool preemptible = true;
    bool stateful_handoff = false;
    std::string handoff_fallback = "pause_resume";
    int min_replicas = 1;
    int max_replicas = 3;
    double deadline_ms = 100;
    double target_miss_rate = .02;
    bool replica_safe = false;
    std::string state_format;
    std::string state_model="partitioned";
    double ram_mb = 0, vram_mb = 0;
    int idle_timeout_ms = 30000;

    static SchedulingContract from_json(const nlohmann::json& value) {
        const auto errors = validate_scheduling_contract(value);
        if (!errors.empty()) throw std::invalid_argument(errors.front());
        SchedulingContract contract;
        contract.routing_mode = value.value("routing_mode", contract.routing_mode);
        contract.priority_class = value.value("priority_class", contract.priority_class);
        contract.preemptible = value.value("preemptible", contract.preemptible);
        contract.stateful_handoff = value.value("stateful_handoff", contract.stateful_handoff);
        contract.handoff_fallback = value.value("handoff_fallback", contract.handoff_fallback);
        contract.min_replicas = value.value("min_replicas", contract.min_replicas);
        contract.max_replicas = value.value("max_replicas", contract.max_replicas);
        contract.deadline_ms = value.value("deadline_ms", contract.deadline_ms);
        contract.target_miss_rate = value.value("target_miss_rate", contract.target_miss_rate);
        contract.replica_safe=value.value("replica_safe",false);
        contract.state_format=value.value("state_format",std::string());
        contract.state_model=value.value("state_model",std::string("partitioned"));
        contract.ram_mb=value.value("ram_mb",0.0);contract.vram_mb=value.value("vram_mb",0.0);
        contract.idle_timeout_ms=value.value("idle_timeout_ms",30000);
        return contract;
    }
    double weight() const {
        return priority_class == "critical" ? 10 : priority_class == "high" ? 5 : priority_class == "low" ? 1 : 2;
    }
};
}  // namespace r2r::core
