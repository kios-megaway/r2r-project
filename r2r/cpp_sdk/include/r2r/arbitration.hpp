#pragma once
#include <nlohmann/json.hpp>
#include <regex>
#include <cmath>
#include <functional>
#include <set>
#include <stdexcept>

namespace r2r::arbitration {
using Json=nlohmann::json;
inline void require(bool ok,const std::string& message) {if(!ok)throw std::invalid_argument(message);}
inline void fields(const Json& value,const std::set<std::string>& allowed) {
    require(value.is_object(),"arbitration value must be an object");
    for(const auto& item:value.items())require(allowed.count(item.key()),"unknown arbitration field: "+item.key());
}
inline bool identifier(const Json& value) {
    static const std::regex id("[A-Za-z0-9_-]{1,80}");
    return value.is_string() && std::regex_match(value.get<std::string>(),id);
}
inline void evidence(const Json& value) {
    require(value.is_array() && value.size()<=64,"evidence_ids must be a bounded array");
    std::set<std::string> seen;
    for(const auto& id:value)require(identifier(id) && seen.insert(id.get<std::string>()).second,"invalid or duplicate evidence id");
}
inline void validate_draft(const Json& value) {
    std::function<void(const Json&,int)> finite=[&](const Json& node,int depth) {
        require(depth<64,"arbitration draft exceeds nesting limit");
        if(node.is_number_float())require(std::isfinite(node.get<double>()),"nonfinite arbitration value");
        if(node.is_structured())for(const auto& child:node)finite(child,depth+1);
    };
    finite(value,0);require(value.dump(-1,' ',true).size()<=60000,"arbitration draft exceeds 60000 bytes");
    fields(value,{"decision","draft","interaction"});
    require(value.contains("decision"),"decision required");
    const auto& d=value["decision"];require(d.is_object(),"decision must be object");
    auto kind=d.value("kind",std::string());
    if(kind=="intent") {fields(d,{"kind","intent","slots","new_instance"});require(identifier(d.value("intent",Json())),"invalid Intent");}
    else if(kind=="update") {fields(d,{"kind","target","slots"});require(d.contains("slots"),"update requires slots");}
    else if(kind=="cancel")fields(d,{"kind","target","reason"});
    else if(kind=="unhandled")fields(d,{"kind","reason"});
    else if(kind=="observe") {
        fields(d,{"kind","observation"});require(identifier(d.value("observation",Json())),"invalid observation");
        require(value.size()==1,"observation cannot include draft or interaction");
    }
    else if(kind=="wait") {
        fields(d,{"kind","reason"});require(d.contains("reason") && d["reason"].is_string(),"wait requires reason");
        require(std::set<std::string>{"clarification","dependency","stop_confirmation","no_change"}.count(d["reason"].get<std::string>()),"invalid wait reason");
    } else require(false,"invalid arbitration decision kind");
    if(d.contains("slots"))require(d["slots"].is_object(),"slots must be object");
    if(d.contains("target"))require(identifier(d["target"]),"invalid activity target");
    if(d.contains("new_instance"))require(d["new_instance"].is_boolean(),"new_instance must be boolean");
    if(d.contains("reason"))require(d["reason"].is_string() && d["reason"].get<std::string>().size()<=2048,"invalid reason");
    if(value.contains("draft")) {
        require(kind=="wait" && d["reason"]=="clarification","draft requires clarification wait");
        const auto& draft=value["draft"];fields(draft,{"intent","partial_slots","evidence_ids"});
        require(identifier(draft.value("intent",Json())) && draft.contains("partial_slots") && draft["partial_slots"].is_object(),"invalid clarification draft");
        require(draft.contains("evidence_ids"),"draft requires evidence_ids");evidence(draft["evidence_ids"]);
    }
    if(value.contains("interaction")) {
        require(kind!="unhandled","unhandled cannot emit interaction");
        const auto& interaction=value["interaction"];auto type=interaction.value("kind",std::string());
        if(type=="answer") {
            fields(interaction,{"kind","text","evidence_ids"});
            require(kind=="wait" && d["reason"]=="no_change","answer requires non-executing wait");
            require(interaction.contains("text") && interaction["text"].is_string() && !interaction["text"].get<std::string>().empty() && interaction["text"].get<std::string>().size()<=4096,"invalid answer text");
            size_t characters=0;for(unsigned char c:interaction["text"].get_ref<const std::string&>())if((c&0xc0)!=0x80)++characters;
            require(characters<=2048,"answer exceeds 2048 characters");
        } else if(type=="question") {
            fields(interaction,{"kind","text","slot_targets","evidence_ids"});
            require(kind=="wait" && d["reason"]=="clarification","question requires clarification wait");
            require(interaction.contains("text") && interaction["text"].is_string() && !interaction["text"].get<std::string>().empty() && interaction["text"].get<std::string>().size()<=4096,"invalid question text");
            const auto& text=interaction["text"].get_ref<const std::string&>();size_t characters=0;for(unsigned char c:text)if((c&0xc0)!=0x80)++characters;
            require(characters<=2048,"question exceeds 2048 characters");
            require(interaction.contains("slot_targets") && interaction["slot_targets"].is_array() && interaction["slot_targets"].size()<=64,"question requires slot_targets");
            for(const auto& target:interaction["slot_targets"])require(identifier(target),"invalid slot target");
        } else if(type=="inform") {
            fields(interaction,{"kind","template","evidence_ids"});
            require(interaction.contains("template") && interaction["template"].is_string() && std::set<std::string>{"accepted","waiting","started","completed","stopped","unavailable","clarification_expired"}.count(interaction["template"].get<std::string>()),"invalid inform template");
        } else require(false,"invalid interaction kind");
        require(interaction.contains("evidence_ids"),"interaction requires evidence_ids");evidence(interaction["evidence_ids"]);
    }
    if(kind=="wait" && d["reason"]=="clarification")require(value.contains("interaction") && value["interaction"]["kind"]=="question","clarification requires question");
}
inline Json response(const Json& draft,const Json& frozen_context) {
    validate_draft(draft);
    require(frozen_context.value("schema_version",std::string())=="r2r.arbitration.context.v2" && frozen_context.contains("base") && frozen_context["base"].is_object(),"v2 requires frozen context");
    auto result=draft;result["schema_version"]="r2r.arbitration.response.v2";result["base"]=frozen_context["base"];return result;
}
inline Json admit(const Json& wire,const Json& frozen_base) {
    fields(wire,{"schema_version","base","decision","draft","interaction"});
    require(wire.value("schema_version",std::string())=="r2r.arbitration.response.v2" && wire.contains("base") && wire["base"]==frozen_base,"arbitration response identity mismatch");
    auto value=wire;value.erase("schema_version");value.erase("base");validate_draft(value);return value;
}
inline Json intent(const std::string& name,Json slots=Json::object()) {return {{"decision",{{"kind","intent"},{"intent",name},{"slots",std::move(slots)}}}};}
inline Json wait(const std::string& reason="no_change") {return {{"decision",{{"kind","wait"},{"reason",reason}}}};}
inline Json clarify(const std::string& name,Json partial,const std::string& question,Json targets,Json ids) {
    auto value=wait("clarification");value["draft"]={{"intent",name},{"partial_slots",std::move(partial)},{"evidence_ids",ids}};
    value["interaction"]={{"kind","question"},{"text",question},{"slot_targets",std::move(targets)},{"evidence_ids",std::move(ids)}};return value;
}
}
