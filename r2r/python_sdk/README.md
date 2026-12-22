# R2R Python SDK

[English](README.md) · [简体中文](README.zh.md)

The SDK provides primitive implementation interfaces, contracts, local testing, and management clients. It supports Python 3.9–3.12. Install the matching release wheel in an existing application environment, or use the Runtime ZIP's `setup.sh` for the bundled SDK environment.

```python
from r2r import TaskClient, SessionClient, CapabilityClient, ResourceClient, StepClient
```

The management clients use a local Unix socket by default. Install `r2r-sdk[websocket]` and pass `url="ws://host:port"` to any management client for remote access through the same API. Each call has one transport attempt; notifications and intermediate responses are correlated before returning the final result. Clients authenticate against the selected node. Retain task-start receipts, session identities, and event cursors; inspect business completion separately from command acceptance. Use the management WebSocket protocol for browsers and remote/language-neutral applications.

Implement primitives with `@r2r.primitive` and `R2RPrimitiveBase`. `execute()` handles finite/custom execution; `serve(request, context)` handles validated requests; `arbitrate(event, context)` supplies scheduling decisions. Declare explicit author/version metadata, base spec fields, typed ports, and request/result contracts.

The [Developer Quick Reference](../../docs/en/developer-guide/quick-reference.md) contains complete implementations, local checks, SDK calls, and package/reinstall verification. See [application interfaces](../../docs/en/developer-guide/api/README.md) and [primitive lifecycle](../../docs/en/developer-guide/primitives/primitive-basics.md) for reference.

Keep this SDK and `r2r_core/python_runtime/r2r/` synchronized when changing shared implementation. Worker ABI selection and environment dependencies belong to the runtime deployment.

From the repository root, install the source with `python -m pip install ./r2r/python_sdk`. Use `python -m pip install './r2r/python_sdk[websocket]'` for remote access. The wheel does not bundle native programs or start Daemon or Workers. See [replica stage scaffolding](../../docs/en/developer-guide/primitives/scaffolding.md#replica-stage-scaffolding) for replica-specific lifecycle hooks.

## Local management credentials

Management authentication defaults to enabled in the current source. A same-user
client automatically reads the token for its `socket_path` from
`$XDG_CONFIG_HOME/r2r/` (or `~/.config/r2r/`). Credential files must be regular,
owned by the current user, and inaccessible to group and other users. The SDK
reads the file on each call, including after a Daemon restart rotates the token.
An explicit `token` argument takes precedence over `R2R_LOCAL_TOKEN`, then
`R2R_LOCAL_TOKEN_FILE`, then the inferred file. Set `token=""` to intentionally
send a request without credentials. Remote WebSocket clients explicitly provide
credentials; the management listener defaults to `127.0.0.1:30928`.

## Shared LLM Memory

Daemon-owned history is available to any primitive without extra Task YAML:

```python
def serve(self, request, context):
    history = self.memory(shared='dialogue')
    reply = history.run(request['text'], self.complete,
                        request_id=context.invocation_id, cancelled=context.cancelled)
    return {'text': reply['content']}
```

`self.complete(messages)` adapts your model client and returns assistant text or
an assistant message. Omit `shared` for private session/step history. Explicit
cross-task histories use `MemoryClient().conversation(namespace, key)`.
Python and C++ share the same persistent turns, revision checks and mutation
receipts. Concurrent changes raise `MemoryConflict` from `run()`; lost write
receipts raise `MemoryCommitUnknown`, whose `retry()` replays only the retained
write. No model or physical action is automatically retried.

Use `snapshot/append/replace/clear/delete` for custom tool rounds and compaction.
Storage and prompt projection have explicit limits. The default authority is the
local Daemon; authenticated clusters can select one node with `R2R_MEMORY_NODE`.
Memory is lazy and does not start polling or a database for unused primitives.
See [LLM Memory](../../docs/en/developer-guide/primitives/memory.md) and the
[runnable mock example](../examples/shared_llm_memory/README.md).

## Primitive Authoring

Primitive authors normally implement `serve(request, context)` on
`R2RPrimitiveBase`; the base class handles finite calls and shared service loops.
Use `config_schema`/`self.config` for instance settings, `request_schema` for each
request, and `result_channels` for named outputs. All six declaration fields
(`summary`, `args`, `inputs`, `outputs`, `waits`, `emits`) remain required, including
explicit empty lists. Acquire resources in `setup()` and release them in
`teardown()`, which also handles partially initialized state.

Return business dictionaries or `context.result(...)`. `Result` and
`PrimitiveResult` are aliases for one explicit outcome type, with
`Result.success(data=...)` and `Result.failure(message, data=...)` factories.
Functions opt into the same request/result contracts and service lifecycle with
`request_handler=True` plus an explicit `request_schema`; their signatures are
bound once when declared. Existing functions keep their finite execution path,
including those already declaring `request_schema`.

Local tests can import helpers explicitly; production imports do not load them:

```python
from r2r.testing import invoke, PrimitiveTest
from my_primitive import Echo

assert invoke(Echo, {"text": "hello"})["data"]["text"] == "hello"
with PrimitiveTest(Echo) as service:
    assert service.call({"text": "one"})["success"]
    assert service.call({"text": "two"})["success"]
```

The helpers validate real SDK contracts and run setup/teardown, without starting a
Daemon or providing transport/hardware. Worker integration tests remain necessary
for scheduling, streams and Worker-level `init`/`cleanup` reuse.

Connect to the running multi-task example:

```python
from r2r import CapabilityClient, TaskClient, SessionClient, DaemonError

connection = {"socket_path": "/tmp/r2r_multitask.sock"}
capabilities = CapabilityClient(**connection)
tasks = TaskClient(**connection)
sessions = SessionClient(**connection)

print(capabilities.primitives())  # lazy: does not import every model
plan = tasks.get("policy_once")["task"]["plan"]
validation = tasks.validate(plan)
if not validation["valid"]:
    raise ValueError(validation["issues"])
started = tasks.run("policy_once")
report = sessions.wait(started["session_id"], timeout=30)
print(report["summary"]["status"])
print(sessions.events(started["session_id"], limit=100))
```

When local authentication is enabled, supply `token` in the connection options
from your deployment's credential provider. Do not put tokens in task files or
source control. Inspect `DaemonError.code`, `.details`, and `.response` on rejection.
`StepManagementError` remains an alias for compatibility.

Task registration is runtime-only. Store permanent tasks in the configured tasks
directory and call `TaskClient.reload()`. No client automatically retries task
execution, resource updates or cancellation. A timeout does not imply that a
physical action stopped. Consult session state and controller receipts before
issuing another action. `SessionClient.wait()` returns COMPLETED, FAILED or
CANCELLED reports; inspect `summary.status` to determine the outcome.

The runtime source directory contains `docs/developer/api.md`, the runnable
`examples/developer_api` client and mock Daemon examples. R2R original code is licensed under Apache-2.0. See the included
LICENSE, NOTICE and THIRD_PARTY_NOTICES.md. Native dependencies and models are
installed separately under their respective licenses.

## Offline contracts and observation

`SessionClient.capture_channels()` lists streams; the `capture_*` calls manage bounded captures. `r2r.capture.align_records()` uses a common clock and `capture_export()` verifies downloaded segments. `DaemonClient.network_status()` reports cached cross-network link and transfer metrics.

Export the Daemon's capability contracts and message definitions for offline checks without importing primitive code. The snapshot excludes models, implementations and environments. Execution nodes recheck versions and contracts.

```bash
python -m r2r.contracts export --output developer-context.json
r2r_cli lint --contracts developer-context.json --tasks tasks.yaml --json
python -m r2r.contracts export --task reception --output plan.locked.json
```

## ROS 2 and external interactions

Use `self.ros_bridge(endpoint="default")` to call services, send goals, manage publishers and subscribers, or transform coordinates at acquisition time. `RosProvider` exposes primitive handlers. See [ROS 2 integration](../../docs/en/developer-guide/data-communication/ros2-bridge.md).

Use `arbitration_protocol: r2r.arbitration.v2` for [conversational arbitration](../../docs/en/developer-guide/tasks/conversational-arbitration.md). `SessionClient.arbitration_describe()` and `conversation_*()` expose the contract, inputs and output receipts.

### HTTP interaction client

`InteractionClient` connects to a deployment-defined `/v1/agents/<name>` endpoint.
It exposes `send()`, non-blocking `status()`/`poll()`, an SSE `events()` iterator,
`receipt()`, and `cancel()` without exposing internal Task session IDs. The optional
`python -m r2r.interaction_gateway --config ...` process owns session routing and
requires per-client bearer credentials. Unix sockets remain an internal local
management transport. See the workspace interaction-endpoint guide for configuration,
provisional text/commit/revoke handling, persistence and capacity limits.


Arbitrator connection settings now live in Task YAML under `arbitration.model`
(endpoint, model, `api_key_env`, budgets, streaming and optional image root).
Legacy named profiles remain compatible. The API key itself stays in the Worker environment.
The gateway can generate persistent client tokens from `clients: [app]`; retrieve the
active/last-started credential locally with
`r2r_cli interaction token app --config /etc/r2r/interaction.json`.
`R2R.Perception.CameraStream` publishes ordinary `sensor_msgs/msg/CompressedImage`
messages using R2R pub/sub and the shared `r2r.msg` codec. `R2R.Perception.CameraObservation` subscribes using a bounded latest-frame
queue and persists only requested visual evidence. `r2r.camera.camera_topic()` and
`r2r.msg` support other consumers such as previews and detectors.
The source camera Worker requires the optional `camera` extra (OpenCV).
The observer also requires it when converting raw Image messages; compressed
JPEG/PNG observation does not.
The old `CameraSnapshot` direct-capture service remains compatible.

### Arbitrators remain ordinary primitives

`r2r.Arbitrator` retains the base primitive APIs. A custom arbitrator can declare
normal inputs/outputs, signals, configuration, request and result contracts.
Bind its ports under `services.<name>` exactly as for any other resident primitive,
and use `arbitration: {service: <name>, ...}` to add arbitration to that instance.
Read trigger payloads from `event.data` and runtime state from `context`.
Legacy `arbitration.inputs/steps` keep their preparation behavior but produce
`legacy-arbitration-preparation` validation warnings; new tasks do not need them. Business `serve()` results and arbitration decisions have separate
validation. Stream connections stay bound across dynamic Task activations;
RPC/Blob retains its original per-execution semantics.

### Compact task configuration

Standard model arbitration needs no custom Python primitive. Configure
`arbitration.model` in Task YAML; its location stays the same when using
`arbitration.service` with a custom model-capable primitive.
`event_sources: {speech: {}}` defaults to an event binding named `speech`.
A single root v2 arbitrator can infer its event routing from the Task's declared
event-delivery sources; explicit empty lists, multiple arbiters and v1 retain
explicit routing. `on_intent: true` uses the group's `step_id` as its intent name.
Keep `graph_version: 2` explicit and set `model.stream: true` for text streaming.
See [compact.yaml](../examples/reception_arbitration/compact.yaml) for a complete
mock task. A subclass only adding `setup()` or `monitor()` inherits model
arbitration without a forwarding method or a required `super().setup()` call.

### Peer arbitrators in one scope

Graph version 2 supports named `arbitrators` in a task or workflow scope. Bind
models under `arbitrators.<name>.model`, or reuse normal `primitive` / `service`
bindings. Each intent group selects its owner with `arbiter: <name>`. The existing
single `arbitration` form is unchanged; do not combine both forms in one scope.

Each peer receives its own intent contract, allowed intents and activity-control
view. Cross-owner intent selection, update and cancellation are rejected.
Declare event subscriptions explicitly. Peers sharing a source need distinct
integer `priority` values (-1000..1000, default 0): highest first, continuing only
on `unhandled`. Lifecycle events go to the owning peer. This uses shared scope
scheduling and sequential decision admission, not simultaneous model calls;
conversation history and task data remain shared.

Use `sessions.arbitration_describe(session_id,
scope_path="/task/arbitrators/reception")` for a peer contract. `/task` retains the
aggregate contract and an `arbitrators` mapping to peer contract paths. Workflow
paths remain `/task/steps/<step_id>` without wrapper groups. See
[peers.yaml](../examples/reception_arbitration/peers.yaml).

### Detection inside the arbitrator

Subclass `r2r.Arbitrator` and override `monitor(sample, context)` to run local
sensor rules or a detector inside the same primitive. Return
`r2r.Detection("visitor", present, {"count": count})`, a list/tuple of detections,
or `None` for unknown. Configure typed inputs, condition descriptions, sampling,
stability and cooldown in Task YAML under `arbitration.monitor`. R2R owns the
latest-only subscriptions, event generation and cleanup; `arbitrate(event,
context)` keeps its existing Task decision contract.

`r2r.MonitorSample` includes the standard typed message and source/receipt times.
`r2r.MonitorContext` provides `conditions`, `remaining_ms`, and `cancelled()`.
Blocking detector calls must use bounded I/O and cooperative cancellation;
`monitor()` can run concurrently with `arbitrate()`. A timeout discards a late
result rather than forcibly terminating Python code. `monitor_status()` returns
local counters and condition freshness; step health exposes the same snapshot.
No monitor thread or subscription is started without `arbitration.monitor`.

The built-in `R2R.Core.ConversationalArbiter` supports an independent
`monitor.model` for throttled image-condition evaluation. Its main
`arbitration.model` still selects authorized Task intents. External clients keep
using text, non-blocking status and SSE, without submitting detector results or
runtime event identifiers. See the
[integrated monitoring example](../../docs/en/developer-guide/tasks/interaction-endpoint.md).

`R2R.Perception.PresenceEvents` remains compatible with existing tasks that use
separate detection event sources. Set an agent's `autostart_client` to its
application principal for autonomous operation before any text input. Existing
routes are reused; uncertain submissions are not replayed.

## External data and trace inspection

Declare `data_sources` with a registered `type` and `external: input|output|duplex`. Use `InteractionClient.ports()/write()/read()` for external applications or `SessionClient.io()` for local management. See [interaction endpoints](../../docs/en/developer-guide/tasks/interaction-endpoint.md).

`CapabilityClient.catalog()` returns `r2r.capability.v1` contracts. Use `export_trace()` for paged session journals; gaps, ongoing sessions and unconfirmed stops keep `complete` false. Offline evaluation checks evidence and does not replay actions.

```python
from r2r import CapabilityClient, SessionClient
from r2r.harness import export_catalog, export_trace, evaluate_trace

catalog = export_catalog(CapabilityClient())
trace = export_trace(SessionClient(), session_id)  # metadata at a fixed journal boundary
assessment = evaluate_trace(trace, expected_status='COMPLETED')
```

### Topic backpressure

The default `drop` policy suits replaceable frames. Before the first publish, call `self.advertise("robot/command", "block")` to wait for local queue space instead. A publisher cannot change its policy after registration. A successful send confirms local submission, not device completion. Use a receipt or Service/Action to confirm execution.
