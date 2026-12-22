"""Versioned raw traces -> separate reviews -> decision-level SFT samples.

This is a data contract, NOT a second daemon plan validator. Structural checks here
protect annotation references, tool-message pairing and training provenance only.
"""
from __future__ import annotations

import copy
import hashlib
import json
import math
from typing import Any

RAW_VERSION = "r2r.transcript.v2"
ANNOTATION_VERSION = "r2r.annotation.v1"
SFT_VERSION = "r2r.sft.v1"


def digest(value: Any) -> str:
    payload = json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"), allow_nan=False)
    return "sha256:" + hashlib.sha256(payload.encode()).hexdigest()


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValueError(message)


def text(value: Any) -> bool:
    return isinstance(value, str) and bool(value.strip())


def api_message(message: dict) -> dict:
    return {k: copy.deepcopy(v) for k, v in message.items() if k != "message_id"}


def validate_tools(tools: Any) -> set:
    require(isinstance(tools, list), "tools must be a captured array, not a reconstructed catalog")
    names = set()
    for tool in tools:
        require(isinstance(tool, dict) and tool.get("type") == "function", "invalid function tool schema")
        fn = tool.get("function")
        require(isinstance(fn, dict) and text(fn.get("name")), "tool function name is required")
        require(fn["name"] not in names, "duplicate tool name")
        require(isinstance(fn.get("parameters"), dict), "tool parameters schema is required")
        names.add(fn["name"])
    return names


def validate_messages(messages: Any, *, ids: bool, allow_pending: bool = False) -> None:
    require(isinstance(messages, list) and bool(messages), "messages must be a nonempty array")
    seen_ids, pending = set(), set()
    for index, message in enumerate(messages):
        require(isinstance(message, dict), f"message {index} must be an object")
        role = message.get("role")
        require(isinstance(role, str) and role in {"system", "user", "assistant", "tool"}, f"invalid role at message {index}")
        if ids:
            mid = message.get("message_id")
            require(text(mid) and mid not in seen_ids, "missing or duplicate message_id")
            seen_ids.add(mid)
        require(message.get("content") is None or isinstance(message.get("content"), str),
                "v2 currently supports text/tool messages only, not multimodal content")
        if role == "tool":
            require(text(message.get("tool_call_id")) and message["tool_call_id"] in pending, "orphan/duplicate tool response")
            require(isinstance(message.get("content"), str), "tool content must be a string")
            pending.remove(message["tool_call_id"])
        else:
            require(not pending, "tool call has no response before the next non-tool message")
        calls = message.get("tool_calls", [])
        require(isinstance(calls, list) and (not calls or role == "assistant"), "invalid tool_calls")
        for call in calls:
            require(isinstance(call, dict) and call.get("type") == "function", "invalid tool call")
            require(text(call.get("id")) and call["id"] not in pending, "duplicate/empty tool call id")
            fn = call.get("function")
            require(isinstance(fn, dict) and text(fn.get("name")) and isinstance(fn.get("arguments"), str),
                    "tool function name/serialized arguments missing")
            # Keep malformed JSON arguments in RAW: they are exactly the mistakes we must retain.
            pending.add(call["id"])
    require(allow_pending or not pending, "tool call missing its response")


def validate_record(record: dict) -> None:
    require(isinstance(record, dict), "raw record must be an object")
    require(record.get("schema_version") == RAW_VERSION,
            "SFT/annotation requires r2r.transcript.v2 with captured tools and message IDs; "
            "legacy traces remain readable via --format raw, never fabricate missing tool snapshots")
    for key in ("context_id", "root_context_id"):
        require(text(record.get(key)), f"{key} is required")
    require(isinstance(record.get("parent_context_id"), str), "parent_context_id must be a string")
    require(record["parent_context_id"] != record["context_id"], "attempt cannot be its own parent")
    validate_tools(record.get("tools"))
    require(record.get("tools_snapshot_id") == digest(record["tools"]), "tools snapshot hash mismatch")
    require(isinstance(record.get("capabilities"), list), "capabilities snapshot is required")
    require(record.get("capabilities_snapshot_id") == digest(record["capabilities"]),
            "capabilities snapshot hash mismatch")
    require(isinstance(record.get("model"), dict) and text(record["model"].get("id")), "model.id is required")
    require(isinstance(record.get("outcome"), dict), "outcome is required")
    validate_messages(record.get("messages"), ids=True)
    mids = [m["message_id"] for m in record["messages"] if m["role"] == "assistant"]
    owned = record.get("decision_message_ids")
    require(isinstance(owned, list) and all(text(mid) for mid in owned), "decision_message_ids is required")
    require(len(set(owned)) == len(owned), "duplicate decision_message_id")
    require(not owned or mids[-len(owned):] == owned, "owned decisions must be an ordered suffix of assistant messages")


def index_records(records: list) -> dict:
    indexed, messages, owners, roots = {}, {}, {}, {}
    for record in records:
        validate_record(record)
        context = record["context_id"]
        if context in indexed:
            require(indexed[context] == record, f"conflicting raw records for {context}")
            continue
        indexed[context] = record
        for message in record["messages"]:
            mid = message["message_id"]
            if mid in messages:
                require(roots[mid] == record["root_context_id"], "shared history appears under different roots; split leakage risk")
                require(messages[mid] == message, f"inconsistent historical message {mid}")
            messages[mid] = message
            roots[mid] = record["root_context_id"]
        for mid in record["decision_message_ids"]:
            require(mid not in owners, f"decision {mid} claimed by multiple attempts")
            owners[mid] = context
    # If a parent is present, ensure its history really is a stable prefix, not a substituted trace.
    for record in indexed.values():
        parent = indexed.get(record["parent_context_id"])
        if parent is not None and parent["root_context_id"] == record["root_context_id"]:
            history = parent["messages"]
            require(record["messages"][:len(history)] == history, "replan history differs from parent snapshot")
    return indexed


def decision_id(context: str, message_id: str) -> str:
    return "ann_" + digest([context, message_id]).split(":")[1][:24]


def annotation_templates(records: list) -> list:
    result = []
    for record in index_records(records).values():
        by_id = {m["message_id"]: i for i, m in enumerate(record["messages"])}
        for mid in record["decision_message_ids"]:
            index = by_id[mid]
            result.append({
                "schema_version": ANNOTATION_VERSION,
                "annotation_id": decision_id(record["context_id"], mid),
                "annotation_version": 1,
                "source_context_id": record["context_id"], "target_message_id": mid,
                "source_record_digest": digest(record),
                "source_response": readable_response(record["messages"][index]),
                "source_execution": execution_evidence(record, index),
                "review_status": "pending", "reviewer": "", "plan_quality": "uncertain",
                "goal_satisfied": None, "error_category": None,
                "corrected_response": None, "human_reward": None, "notes": "",
            })
    return result


_ANNOTATION_KEYS = {"schema_version", "annotation_id", "annotation_version", "source_context_id",
                    "target_message_id", "review_status", "reviewer", "plan_quality", "goal_satisfied",
                    "error_category", "corrected_response", "human_reward", "notes",
                    "source_record_digest", "source_response", "source_execution"}
_ERROR_CATEGORIES = {None, "invalid_tool_call", "invalid_plan", "wrong_primitive", "wrong_parameters",
                     "missing_dependency", "goal_mismatch", "environment", "unknown", "other"}


def readable_response(message: dict) -> dict:
    """Annotation preview: decode arguments so reviewers can edit objects, not escaped JSON."""
    response = api_message(message)
    for call in response.get("tool_calls", []):
        try:
            call["function"]["arguments"] = json.loads(call["function"]["arguments"])
        except (ValueError, TypeError):
            pass  # Preserve malformed source arguments, rather than inventing a valid plan.
    return response


def normalized_response(response: dict) -> dict:
    response = copy.deepcopy(response)
    if isinstance(response, dict) and isinstance(response.get("tool_calls", []), list):
        for call in response.get("tool_calls", []):
            if isinstance(call, dict) and isinstance(call.get("function"), dict):
                args = call["function"].get("arguments")
                if isinstance(args, dict):
                    call["function"]["arguments"] = json.dumps(args, ensure_ascii=False, allow_nan=False)
    return response


def _reject_json_constant(value: str) -> None:
    raise ValueError(f"non-finite JSON constant: {value}")


def validate_response(response: Any, tools: list) -> None:
    require(isinstance(response, dict) and response.get("role") == "assistant", "target must be an assistant response")
    require(not (set(response) - {"role", "content", "tool_calls"}), "unsupported field in target response")
    validate_messages([response], ids=False, allow_pending=True)
    calls = response.get("tool_calls", [])
    require(bool(calls) or text(response.get("content")), "empty target response")
    names = validate_tools(tools)
    for call in calls:
        fn = call["function"]
        require(fn["name"] in names, f"target uses unknown tool: {fn['name']}")
        try:
            args = json.loads(fn["arguments"], parse_constant=_reject_json_constant)
        except (ValueError, TypeError) as error:
            raise ValueError("target tool arguments must be valid JSON") from error
        require(isinstance(args, dict), "target tool arguments must be a JSON object")
    # No daemon semantic validation or execution is implied by this structural check.


def latest_annotations(annotations: list, records: dict) -> dict:
    versions, latest = {}, {}
    for annotation in annotations:
        require(isinstance(annotation, dict), "annotation must be an object")
        require(not (set(annotation) - _ANNOTATION_KEYS), "unsupported annotation field (no inherited execution evidence allowed)")
        require(annotation.get("schema_version") == ANNOTATION_VERSION, "unsupported annotation schema")
        context, mid = annotation.get("source_context_id"), annotation.get("target_message_id")
        require(text(context) and text(mid), "annotation source/target IDs must be strings")
        require(context in records, "annotation references missing source_context_id")
        record = records[context]
        require(annotation.get("source_record_digest") == digest(record), "source record changed since annotation was created")
        require(mid in record["decision_message_ids"], "annotation target is not owned by the referenced attempt")
        index = next(i for i, m in enumerate(record["messages"]) if m["message_id"] == mid)
        require(annotation.get("source_response") == readable_response(record["messages"][index]),
                "source_response is a read-only preview; put edits in corrected_response")
        require(annotation.get("source_execution") == execution_evidence(record, index),
                "source_execution must match original evidence")
        require(annotation.get("annotation_id") == decision_id(context, mid), "annotation_id does not match source/target")
        version = annotation.get("annotation_version")
        require(type(version) is int and version >= 1, "annotation_version must be a positive integer")
        require(isinstance(annotation.get("review_status"), str) and annotation["review_status"] in {"pending", "approved", "rejected", "excluded"}, "invalid review_status")
        require(isinstance(annotation.get("plan_quality"), str) and annotation["plan_quality"] in {"correct", "incorrect", "uncertain"}, "invalid plan_quality")
        require(annotation.get("goal_satisfied") is None or type(annotation["goal_satisfied"]) is bool,
                "goal_satisfied must be bool/null")
        require(annotation.get("error_category") is None or isinstance(annotation["error_category"], str),
                "error_category must be a string/null")
        require(annotation.get("error_category") in _ERROR_CATEGORIES, "invalid error_category")
        require(isinstance(annotation.get("reviewer"), str) and isinstance(annotation.get("notes"), str),
                "reviewer/notes must be strings")
        reward = annotation.get("human_reward")
        require(reward is None or (type(reward) in {int, float} and math.isfinite(reward) and -1 <= reward <= 1),
                "human_reward must be a finite number in [-1,1] or null")
        if annotation["review_status"] == "approved":
            require(text(annotation["reviewer"]), "approved annotation requires reviewer")
            require(annotation["plan_quality"] == "correct", "approved target must have plan_quality=correct")
            require(reward is None or reward > 0, "approved target cannot have a nonpositive human_reward")
        corrected = annotation.get("corrected_response")
        if corrected is not None:
            validate_response(normalized_response(corrected), record["tools"])
        elif annotation["review_status"] == "approved":
            validate_response(api_message(record["messages"][index]), record["tools"])
        key = (context, mid)
        revision = (*key, version)
        if revision in versions:
            require(versions[revision] == annotation, "conflicting annotation content at same revision")
        versions[revision] = annotation
        if key not in latest or latest[key]["annotation_version"] < version:
            latest[key] = annotation
    return latest


def tool_results(record: dict, index: int) -> dict:
    results = {}
    for message in record["messages"][index + 1:]:
        if message["role"] != "tool":
            break
        try:
            payload = json.loads(message["content"])
        except (ValueError, TypeError):
            continue
        if isinstance(payload, dict):
            results[message["tool_call_id"]] = (message["message_id"], payload)
    return results


def execution_evidence(record: dict, index: int) -> dict:
    message = record["messages"][index]
    results = tool_results(record, index)
    if len(message.get("tool_calls", [])) > 1:
        return {"status": "MULTI_TOOL", "session_id": None,
                "evidence_message_ids": [value[0] for value in results.values()]}
    for call in message.get("tool_calls", []):
        if call["function"]["name"] != "submit_plan" or call["id"] not in results:
            continue
        mid, payload = results[call["id"]]
        if payload.get("session_id"):
            return {"status": payload.get("status", "UNKNOWN"), "session_id": payload["session_id"],
                    "evidence_message_ids": [mid]}
        if payload.get("validated") is False or payload.get("dispatched") is False:
            return {"status": "NOT_DISPATCHED", "session_id": None, "evidence_message_ids": [mid]}
    return {"status": "NOT_OBSERVED", "session_id": None, "evidence_message_ids": []}


def auto_candidate(record: dict, index: int) -> bool:
    """Explicit opt-in only: completed execution is a weak label, not proof of goal satisfaction."""
    if record["outcome"].get("status") != "COMPLETED":
        return False
    calls = record["messages"][index].get("tool_calls", [])
    # Conservative: don't supervise a batch containing skipped calls or extra unrelated decisions.
    if len(calls) != 1 or calls[0]["function"]["name"] != "submit_plan":
        return False
    evidence = execution_evidence(record, index)
    if evidence["status"] != "COMPLETED" or evidence["session_id"] != record.get("session_id"):
        return False
    reward = record["outcome"].get("human_reward")
    if reward is None:
        reward = record["outcome"].get("auto_reward")
    return type(reward) in {float, int} and math.isfinite(reward) and reward > 0


def build_sft_samples(records: list, annotations: list, *, include_auto_completed: bool = False) -> list:
    indexed = index_records(records)
    reviews = latest_annotations(annotations, indexed)
    samples = []
    for record in indexed.values():
        if record["outcome"].get("exclude", False):
            continue
        for index, message in enumerate(record["messages"]):
            mid = message["message_id"]
            if mid not in record["decision_message_ids"]:
                continue
            review = reviews.get((record["context_id"], mid))
            if review is not None:
                # A pending/rejected/excluded review always overrides automatic selection.
                if review["review_status"] != "approved":
                    continue
                corrected = review.get("corrected_response") is not None
                response = normalized_response(review["corrected_response"]) if corrected else api_message(message)
                provenance = "human_corrected" if corrected else "human_approved"
            else:
                if not include_auto_completed or not auto_candidate(record, index):
                    continue
                corrected = False
                response = api_message(message)
                provenance = "auto_completed_unreviewed"
            validate_response(response, record["tools"])
            prompt = [api_message(m) for m in record["messages"][:index]]
            require(bool(prompt), "SFT target must have a nonempty prompt")
            validate_messages(prompt, ids=False)
            execution = ({"status": "UNVERIFIED", "session_id": None, "evidence_message_ids": []}
                         if corrected else execution_evidence(record, index))
            samples.append({
                "schema_version": SFT_VERSION,
                "sample_id": "sft_" + digest([record["context_id"], mid, response]).split(":")[1][:24],
                "context_id": record["context_id"], "root_context_id": record["root_context_id"],
                "parent_context_id": record["parent_context_id"],
                "prompt": prompt, "completion": [response], "tools": copy.deepcopy(record["tools"]),
                "metadata": {
                    "source_context_id": record["context_id"], "target_message_id": mid,
                    "provenance": provenance, "annotation_id": review["annotation_id"] if review else None,
                    "annotation_version": review["annotation_version"] if review else None,
                    "model": copy.deepcopy(record["model"]), "tools_snapshot_id": record["tools_snapshot_id"],
                    "capabilities_snapshot_id": record["capabilities_snapshot_id"],
                    "target_execution": execution, "source_goal_satisfied": review.get("goal_satisfied") if review else None,
                    "loss_scope": "completion_only",
                },
            })
    return samples
