"""Build model tools and capability summaries from the daemon catalog."""
from __future__ import annotations

from typing import Any
import copy
import json
from pathlib import Path


def _arg_sig(arg: dict) -> str:
    """Format an argument signature, enclosing optional arguments in brackets."""
    name = arg.get("name", "?")
    atype = arg.get("type", "any")
    piece = f"{name}: {atype}"
    if "default" in arg:
        piece += f"={arg['default']!r}"
    if not arg.get("required", False) and "default" not in arg:
        piece = f"[{piece}]"
    return piece


def compress_primitive(spec: dict) -> str:
    """Summarize a PrimitiveSpec::to_json() contract for the model prompt."""
    pid = spec.get("primitive_reference", spec.get("id", "?"))
    args_sig = ", ".join(_arg_sig(a) for a in spec.get("args", []))
    summary = spec.get("summary", "").strip()
    line = f"{pid}({args_sig})"
    if summary:
        line += f" — {summary}"
    for key in ('request_schema', 'result_channels', 'inputs', 'outputs', 'waits', 'emits', 'execution'):
        value = spec.get(key)
        if value:
            names = ','.join(item.get('name', '?') for item in value) if isinstance(value, list) else 'declared'
            line += f" [{key}={names}]"
    line += " [read full contract with describe_primitive]"
    if spec.get("operation_protocol"):
        line += " [operation_protocol=" + spec["operation_protocol"] + "]"
    return line


def build_capability_prompt(primitives: list[dict]) -> str:
    """List declared capabilities; discovery-only IDs have no usable input contract."""
    lines = []
    for spec in primitives:
        if not spec.get("spec_declared", spec.get("schema_version") == "r2r.capability.v1") or spec.get("id") in {"R2R.VLM.Milestone", "R2R.Core.TaskService"}:
            continue
        lines.append("- " + compress_primitive(spec))
    if not lines:
        return "(当前节点没有任何已声明 spec 的原语可用)"
    return "\n".join(lines)


def build_tools(primitives: list[dict], *, authoring_schema: dict | None = None) -> list[dict]:
    """Expose catalog queries and a complete task draft submission tool.

    submit_plan returns validation feedback through the agent loop. Its default
    mode produces a review bundle; execution follows explicit approval.
    """
    action_ids = [s.get("primitive_reference", s["id"]) for s in primitives if (s.get("spec_declared", False) or s.get("schema_version") == "r2r.capability.v1") and s["id"] not in {"R2R.VLM.Milestone", "R2R.Core.TaskService"}]

    schema = copy.deepcopy(authoring_schema) if authoring_schema is not None else json.loads(
        (Path(__file__).resolve().parents[1] / "schemas/task-plan-v2.schema.json").read_text())
    for key in ("$schema", "$id", "title"):
        schema.pop(key, None)
    schema["properties"]["graph_version"] = {"type": "integer", "enum": [2]}
    schema["properties"]["steps"]["items"] = copy.deepcopy(schema["$defs"]["step"])
    schema["properties"]["steps"]["items"]["properties"]["action"]["enum"] = action_ids
    submit_plan_tool = {
        "type": "function",
        "function": {
            "name": "submit_plan",
            "description": (
                "Submit a complete graph_version: 2 draft for validation and review. "
                "Use action + params, service + request, or steps + context. "
                "Result references create data dependencies; depends_on waits for completion; "
                "waits maps declared signal ports. Independent roots may run in parallel. "
                "Preserve input, services, roles and public contracts. "
                "Select an intent entry with arbiter: <declared name>, including single-arbitrator tasks."
            ),
            "parameters": schema,
        },
    }

    list_nodes_tool = {
        "type": "function",
        "function": {
            "name": "list_nodes",
            "description": "查看当前集群里有哪些节点及其能力，规划前用于判断任务是否可行。",
            "parameters": {"type": "object", "properties": {}},
        },
    }

    # Gate-specific tools follow the deployed capability catalog.
    step = submit_plan_tool["function"]["parameters"]["properties"]["steps"]["items"]["properties"]
    step.pop("milestone", None)
    step.pop("foreach", None)
    item_schema = schema["properties"]["steps"]["items"]
    item_schema["oneOf"] = [{"required": [kind]} for kind in ("action", "service", "steps")]
    binding = {"type": "object", "additionalProperties": {"type": "string"}}
    step.update(inputs=dict(binding), outputs=dict(binding), background={"type": "boolean"},
                waits={"type": "object", "description": 'Signal-port dependencies, e.g. {"start":"camera.ready"}. Use depends_on for completion.'})
    if any(p.get("id") == "R2R.VLM.Milestone" and p.get("spec_declared") and
           any(i.get("name") == "image" and i.get("method", "stream") == "stream" for i in p.get("inputs", [])) for p in primitives):
        step["milestone"] = {
            "type": "object", "additionalProperties": False,
            "description": "Optional post-action gate. Reuse an existing background camera stream; never create Blob outputs. Omit evaluator.profile to use global node configuration; optional named profiles must be supplied by operator, do not invent them. v1 supports fail/continue only.",
            "properties": {
                "enabled": {"type": "boolean"},
                "inputs": {"type": "object", "properties": {"image": {"type": "string", "description": "Existing stream tunnel name, same as camera outputs"}}, "required": ["image"], "additionalProperties": False},
                "context_inputs": {"type": "object", "additionalProperties": False,
                    "properties": {"goal": {"type": "string", "description": "Same goal Stream as action input; requires R2R.FC.Goal.WebSocket single-session producer"}}, "required": ["goal"]},
                "observation": {"type": "object", "additionalProperties": False, "properties": {
                    "selection": {"type": "string", "enum": ["first_after_action"]},
                    "settle_ms": {"type": "integer", "minimum": 0, "maximum": 30000},
                    "timeout_ms": {"type": "integer", "minimum": 1, "maximum": 120000},
                    "max_age_ms": {"type": "integer", "minimum": 1, "maximum": 120000}}},
                "evaluator": {"type": "object", "additionalProperties": False, "properties": {
                    "profile": {"type": "string", "pattern": "^[A-Za-z0-9_-]{1,64}$"},
                    "timeout_ms": {"type": "integer", "minimum": 1, "maximum": 120000}}},
                "criteria": {"type": "array", "minItems": 1, "maxItems": 20, "items": {
                    "type": "object", "additionalProperties": False, "properties": {
                        "id": {"type": "string", "pattern": "^[A-Za-z0-9_-]{1,64}$"},
                        "description": {"type": "string", "minLength": 1, "maxLength": 2000}}, "required": ["id", "description"]}},
                "decision": {"type": "object", "additionalProperties": False, "properties": {
                    "aggregation": {"type": "string", "enum": ["all"]},
                    "min_confidence": {"type": "number", "minimum": 0, "maximum": 1}}},
                **{k: {"type": "string", "enum": ["fail", "continue"]} for k in ("on_fail", "on_uncertain", "on_error")}
            }
        }
    if any(p.get("id") == "R2R.FC.Goal.WebSocket" and p.get("spec_declared") for p in primitives):
        finite = {k: copy.deepcopy(v) for k,v in step.items() if k in ("step_id","action","params","inputs","waits","milestone")}
        step["foreach"] = {"type":"object", "additionalProperties":False,
            "description":"One bounded sequential group. from is the frozen batch goal Stream. Body has 1..8 finite steps: first has no waits, each next waits for previous local step. No nesting. Later top-level step waits for group step_id.",
            "properties": {"from":{"type":"string"}, "steps":{"type":"array","minItems":1,"maxItems":8,
                "items":{"type":"object","properties":finite,"required":["step_id","action"],"additionalProperties":False}}},
            "required":["from","steps"]}
        step["timeout_ms"] = {"type":"integer","minimum":1,"maximum":300000,"description":"foreach group deadline including goal wait"}
        item_schema=submit_plan_tool["function"]["parameters"]["properties"]["steps"]["items"]
        item_schema["required"]=["step_id"]
        item_schema["oneOf"].append({"required": ["foreach"]})

    schema["$defs"]["step"] = copy.deepcopy(schema["properties"]["steps"]["items"])
    describe_tool = {"type": "function", "function": {
        "name": "describe_primitive", "description": "Read the full authoritative declaration before composing a primitive: request/result schemas, ports, signals and execution guarantees.",
        "parameters": {"type": "object", "properties": {"primitive_id": {"type": "string", "enum": action_ids}},
                       "required": ["primitive_id"], "additionalProperties": False}}}
    return [list_nodes_tool, submit_plan_tool, describe_tool]
