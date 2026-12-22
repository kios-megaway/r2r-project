# AI-authored primitives and human review

[简体中文](../../../developer-guide/primitives/ai-authoring.md)

Use this guide to turn business requirements into a verifiable primitive. Define initialization, per-call requests, synchronous results, and continuous data contracts first. Then implement lifecycle and failure handling, test locally, and verify deployment with a real Worker. For task dependencies and wiring, see [AI task authoring](../tasks/ai-authoring.md); for supported declaration fields, see the [spec contract](primitive-spec.md).

## Start with the contract

New request primitives should declare `args`, `request_schema`, and `result_channels`. `args` may be empty. For a fixed request object, set `additionalProperties: False` and explicitly define allowed fields in each nested object. Existing primitives may omit `request_schema` for compatibility. That runtime compatibility allows existing implementations to keep working; new public primitives should still publish complete contracts for task authors, Studio, and AI tools.

Assign fields by lifetime before writing the handler:

| Data | Declaration | Example and purpose |
| --- | --- | --- |
| Instance initialization | `args` | Weight identity, device address, `default_max_steps`; set when creating an instance |
| Mutable instance configuration | `config_schema` | Options updated live or through a safe restart; see [instance management](../api/instances.md) |
| Per-call input | `request_schema` | `instruction`, `max_steps`; independently supplied on each call |
| Synchronous result | `result_channels` | `emitted_steps`, plans, statistics, and data references |
| Continuous data | `inputs` / `outputs` | Stream or Blob ports with full message types |

Top-level names in `args` and `request_schema.properties` must be disjoint. For example, use initialization field `default_max_steps` and request field `max_steps`, then select `request.get("max_steps", self.default_max_steps)` in the handler. If all calls should share a fixed default, declare `max_steps.default` in the request schema and omit the corresponding initialization setting. Choose one source for that default so configuration remains unambiguous.

R2R implements a subset of JSON Schema for `request_schema`. The framework can check types, enums, numeric bounds, and array lengths. Business code must check cross-field relationships, finite numbers, freshness, and device permissions. See the [request_schema authoring rules](primitive-spec.md#request-schemas) for supported keywords.

## A minimal request primitive

Save the following as `R2R_Example_CheckedText__demo.py`. It defines complete request and result contracts and uses the same handler for ordinary and shared-instance calls.

```python
import r2r


@r2r.primitive(
    name="R2R.Example.CheckedText__demo", version="0.1.0", author="demo",
    spec={
        "summary": "Return text with leading and trailing whitespace removed",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        "request_schema": {
            "type": "object", "additionalProperties": False,
            "required": ["text"],
            "properties": {
                "text": {"type": "string", "minLength": 1, "maxLength": 128},
            },
        },
        "result_channels": [{"name": "text", "type": "string"}],
    },
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        # The schema checks structure; the handler checks business validity.
        if context.cancelled():
            return context.result(success=False, message="Request cancelled")
        text = request["text"].strip()
        if not text:
            return context.result(
                {"code": "EMPTY_TEXT"}, success=False, message="Text contains only whitespace"
            )
        return {"text": text}
```

The base `execute()` handles an ordinary request call, so this example only needs `serve()`. Continuous acquisition, loops, and custom execution use `execute()`; see the full [quick reference](../quick-reference.md). For model reuse, load instance resources in `setup()`, keep per-call counters and intermediate results local to `serve()`, and release resources in `teardown()`. Subsequent calls can then reuse the model with independent request state.

## Business status and runtime outcome

A plain dictionary returned by a handler is entirely business data. For example, `return {"status": "failed"}` is still wrapped with `success=True`: the framework does not infer a runtime outcome from business strings. When a request cannot complete, return an explicit outcome:

```python
return context.result(
    {"code": "INVALID_OBSERVATION", "emitted_steps": emitted},
    success=False,
    message="Observation is stale",
)
```

Successful data is checked against `result_channels`; failure data may use a separate error structure. Business classifications may include `rejected`, `no_match`, or `status: failed` when the task is expected to branch on that conclusion. Document that distinction. For example, a rejected plan in the reception mock is a completed decision, while a device-driver error should enter the runtime report through an explicit failure or exception. Review each failure branch for its intended task behavior instead of checking only for a `status` field.

If a request has already submitted some actions, include the actual submitted count in failure data so callers can decide how to recover or retry. A successful Stream write means the transport accepted a submission; controller acknowledgments must establish physical completion.

## Correlate calls and messages

A shared service may receive calls from different steps, rounds, or sessions. Each stream message should identify its originating call using the current context:

| Source | Meaning | Recommended use |
| --- | --- | --- |
| `context.session_id` | Current task session | Correlate with session reports |
| `context.request_id` | Current request | Distinguish calls to the same service |
| `context.invocation_id` | Current invocation | Locate execution within nested calls |
| `context.parent_id` / `batch_id` | Parent invocation and batch | Trace nested flows and rounds |
| `context.activation` | Step, scope, round, and other activation fields | Correlate task steps and authorization |
| `context.device_grants` | Device grants for this call | Validate in the controller adapter and correlate stop receipts |

```python
message = {
    "schema": "com.example.r2r.action.v1",  # Application-defined protocol identity.
    "session_id": context.session_id,
    "request_id": context.request_id,
    "invocation_id": context.invocation_id,
    "seq": emitted,  # Starts at zero for this request; increments after a successful write.
    "sample_id": observation["sample_id"],
    "positions": positions,
}
```

Runtime context supplies identities such as `session_id`; business requests describe the requested operation. Local tests can inject `InvocationContext(session_id="test", request_id="call-1")`. A real Worker creates the context. `context.stopped()` formats controller evidence already obtained by the adapter; the adapter performs the actual stop. See [signals and cancellation](signals-and-sync.md).

## Continuous inference and action replay

The runnable [stream policy example](../../../../r2r/examples/stream_policy/README.en.md) uses only the standard library to simulate a model and streams. It treats each request as a finite operation: `max_steps` limits the entire request, `chunk_size` limits one inference chunk, and the final chunk uses the remaining budget. A budget of 6 with chunk size 4 therefore produces chunks of 4 and 2 actions.

Before publishing the first action of a chunk, the code checks the full chunk's count, six-joint shape, finite values, and position limits. It then waits for each monotonic deadline before writing. The first publication may occur immediately; subsequent submissions are separated by at least one control period. A late inference chunk starts subsequent deadlines from its actual submission time. Reads and waits periodically check cancellation, and replay checks observation freshness again.

Each chunk requires a new synchronized observation. The producer packages image and joint state together with one sample identity and capture time. Real acquisition adapters must check sensor timestamp skew before publishing that packet. `local.monotonic` is comparable only on the same host and clock basis; cross-device acquisition needs a defined clock domain, synchronization error, and freshness policy.

| Area | Required constraints |
| --- | --- |
| Binary image | Packet/header length, encoding, dimensions, offset origin, and bounds within the binary payload |
| Image and state | Shared sample identity, time basis, freshness, and acquisition-layer synchronization tolerance |
| Model output | Action count, joint order, allowed action group, shape, finite values, and device limits |
| Timing and cancellation | Wait before writing, bounded reads, cancellation polling, and partial-output counts |
| Instance state | Model reuse scope, plus independent budgets, sequences, and sample sets for each request |
| Configuration | Every public option has an implementation and verification; expose prefetch or smoothing after implementing it |

R2R types `r2r_msgs/msg/Bytes` and `r2r_msgs/msg/Json` specify the transport payload form. The internal identifiers `com.example.r2r.observation.v1` and `com.example.r2r.action.v1` are application protocols defined by this example and implemented by both ends. The repository also provides structured message `r2r_msgs/msg/ActionChunk`, with its own fields and validation rules. See [port types](../data-communication/port-types.md).

## Verify before submission

Run this test in a Python environment that can import the text example and SDK:

```python
from R2R_Example_CheckedText__demo import UserPrimitive
from r2r import InvocationContext
from r2r.testing import invoke, PrimitiveTest

assert invoke(UserPrimitive, {"text": " hello "})["data"] == {"text": "hello"}
assert not invoke(UserPrimitive, {"text": " "})["success"]
with PrimitiveTest(UserPrimitive) as service:
    for request_id in ("call-1", "call-2"):
        report = service.call(
            {"text": request_id},
            context=InvocationContext(session_id="test", request_id=request_id),
        )
        assert report["success"]
        assert report["data"]["text"] == request_id
```

Run the complete stream policy tests from the runtime source root:

```bash
python3 examples/stream_policy/test_stream_policy.py
```

These tests exercise actual SDK validation, outcome normalization, and lifecycle, substituting only the model, clock, and transport. They cover total budget, pacing across chunk boundaries, call isolation, invalid requests, stale data, invalid actions, interrupted input, cancellation, and write failures. Use [testing and debugging](testing-and-debugging.md) to verify routing, codecs, model dependencies, hardware execution, and stop evidence in real Workers and on target devices.

Install model dependencies into the Worker environment that actually runs the primitive. An `environment` declaration must match the node's named-environment configuration. Changing `sys.path` changes module lookup; the selected Worker environment still determines the interpreter version and native-extension ABI. See [named environments](../system/environments.md).

## Instructions to include in an AI request

Provide the following requirements together with business inputs and outputs, the exact repository version, and the reference files above. Review both the code and executable evidence:

```text
Implement a primitive using the current R2R SDK. Define field ownership and a complete literal spec first.
Keep initialization args disjoint from request_schema properties; reject unknown keys in fixed objects.
Match successful data to result_channels; use context.result(success=False) when a request cannot complete.
Implement every public option; use current public SDK interfaces and list external model dependencies.
Include context identities, a per-request sequence, and observation identity in stream messages.
For continuous inference, enforce a request-wide budget, validate entire chunks, and wait before publication.
Bound reads and waits, and check cancellation throughout.
Use r2r.testing to verify valid/invalid input, failures, cancellation, isolation across two calls,
setup reuse, and teardown. Report local results and remaining real-Worker/model/hardware verification.
```
