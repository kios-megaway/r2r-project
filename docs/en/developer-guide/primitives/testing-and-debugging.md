# Primitive Testing and Debugging

[Handbook](../README.md) · [简体中文](../../../developer-guide/primitives/testing-and-debugging.md)

Start with local behavior and contract checks, then verify the same capability in a real Worker. The [quick reference local checks](../quick-reference.md#44-check-business-behavior-and-contracts-locally) provide an executable test script for execute and request primitives.

## Local request and lifecycle checks

Save the complete `CheckedText` primitive from [AI primitive authoring](ai-authoring.md#a-minimal-request-primitive) as `R2R_Example_CheckedText__demo.py`, then run these checks where the module and SDK can be imported:

```python
from R2R_Example_CheckedText__demo import UserPrimitive
from r2r.testing import invoke, PrimitiveTest

# One ordinary request includes initialization and teardown.
result = invoke(UserPrimitive, {"text": " hello "})
assert result["success"]
assert result["data"] == {"text": "hello"}

# A shared instance runs setup once and releases resources on context exit.
with PrimitiveTest(UserPrimitive) as service:
    assert service.call({"text": "first"})["data"]["text"] == "first"
    assert service.call({"text": "second"})["data"]["text"] == "second"
```

Both helpers accept a primitive class, instance, or a decorated request-handler function. Initialization uses `params={...}` and mutable configuration uses `config={...}`; the request is a separate argument. Reports are dictionaries with `success`, `message`, and `data`. Contract, setup, and handler exceptions propagate for assertions such as `pytest.raises`.

Check valid requests, defaults, invalid types, unknown fields, and cleanup after partial initialization. Supply a cancellation callback through `PrimitiveTest(..., cancelled=callback)` or inject call identity with `service.call(..., context=InvocationContext(...))`. Verify repeated calls and fresh instances so cached state does not hide errors.

## Continuous policy boundary tests

The [stream policy reference](../../../../r2r/examples/stream_policy/README.en.md) uses actual SDK validation, outcome normalization, and lifecycle with substituted clocks and streams. From the runtime source root, run `python3 examples/stream_policy/test_stream_policy.py`. It checks a total budget of 6 with chunk size 4, intervals across chunk boundaries, identity and counter isolation across calls, cancellation, input timeout, stale observations, invalid actions, and write failures.

These assertions verify application policy behavior. Continue with real-Worker routing and codec tests, then verify model deadlines, authorization, and controller stop evidence on target devices. See [AI primitive authoring](ai-authoring.md) for the full implementation and review requirements.

## Worker integration

Start the project node, run the task, and inspect session events and named results. Export current capability contracts for offline `lint`; refresh the snapshot when declarations change. A local import check does not establish that the deployment selected the correct Worker, Python ABI, environment, or device.

After editing Python source, restart the project to create Workers that load the changed code. After task YAML changes, use `task reload` and start a new session. Keep logs associated with the returned session and step identities.

## C++ testing and debugging

Build native packages against the release's C++ SDK, inspect their manifest, then run them through a Native Worker. Check resource ownership, cancellation, ABI compatibility, and failure receipts. Use the same task contract and result assertions as the Python implementation.

## Device and continuous workloads

Cover device-open failures, interrupted streams, concurrent access, cancellation during I/O, and resource release. Bounded I/O lets the primitive observe cancellation. For physical actions, inspect controller stop acknowledgement and runtime `stop_confirmation` before allowing dependent actions.

Continue with [delivery checks](../deployment.md) and [runtime troubleshooting](../system/troubleshooting.md).
