# Primitive Spec Reference

[Handbook](../README.md) · [简体中文](../../../developer-guide/primitives/primitive-spec.md)

The spec describes a capability's arguments, typed ports, signals, request contract, and result channels. Python declarations come from the decorator; a native SDK package declares its contract in `r2r_package.yaml`. Both use the same public identity and validation rules.

## Required declarations

Every primitive requires nonempty string `version` and `author` metadata and these six base fields:

```python
spec = {
    "summary": "Count text characters",  # Human-readable capability description.
    "args": [],                         # Ordinary or initialization arguments.
    "inputs": [], "outputs": [],        # Typed data ports.
    "waits": [], "emits": [],            # Incoming/outgoing signal declarations.
}
```

`summary` is a string; the other five fields are lists. Empty lists are valid. Python's decorator supplies `id`, `lang`, and related metadata. See [identity and lifecycle](primitive-basics.md) for naming and author suffixes.

## Arguments and ports

An argument declares its `name`, `type`, and optional `required`, `default`, `enum`, and `summary`. Argument types include `string`, `int`, `float`, `bool`, `array`, `object`, and `any`. Validate defaults against the declared type.

Every actual input/output port declares its type explicitly. Missing `type` is a spec validation error; an empty port list needs no type. The scaffold supplies `r2r_msgs/msg/Bytes` when its port option omits a type, so the generated spec still contains an explicit type. `method: stream` selects continuous messages; `method: rpc` selects Blob/RPC routing by port.

## Robot model compatibility

Declare supported robot models with the decorator's `compatible` argument or the spec's `compatible` field:

```python
# This hardware implementation supports the G1 product from Unitree.
compatible = [{"vendor": "Unitree", "product": "G1"}]
# A portable implementation can explicitly support any model.
portable_compatible = []
```

Entries accept `"Vendor/Product"`, `"Vendor"`, or objects with required nonempty string `vendor` and optional string `product`. A single entry or a list is accepted. An omitted or empty product in an object covers every product from the vendor. Matching is case-sensitive, identifiers have no surrounding whitespace, and a slash in the string form requires a product. Unknown fields, `null`, empty strings, `[{}]`, and product-only objects are declaration errors. Use `[]` to migrate an old null/empty-object declaration intended to mean any model. Omitting `compatible` retains unrestricted compatibility.

The scheduler intersects the primitive's supported models with task `requirements.robot`. For example, a G1 primitive plus a `Unitree` task requirement still requires G1. A `Unitree/Go2` task requirement produces `robot-model-conflict` during validation. An empty task list preserves the primitive restriction. The executor's Manifest must satisfy the effective constraint; restricted primitives require a declared matching model.

The coordinator validates its catalog contract. Each receiving node checks its own resolved primitive and Manifest during bidding and before execution. Installation applies the same model rule, including the already-installed path. These checks cover ordinary actions, services, dynamically activated steps, and automatic distribution. Compatibility is included in the primitive contract digest.

`validate --strict --review` exposes `model_binding` with the primitive list, task list, effective intersection, and target selector. Inspect `review.execution_steps` for expanded service owners. Verification uses deployment metadata from the executor's Manifest; device drivers and primitive implementations handle physical hardware identity and peripheral compatibility. See [robot identity](../system/security-and-grouping.md#robot-models-and-names) and [automatic distribution](../system/primitive-distribution.md).

## Request schemas

New public request primitives should declare complete `request_schema` and `result_channels` contracts. Existing primitives may omit the schema for runtime compatibility. Close fixed objects with `additionalProperties: False` at each level. See [AI primitive authoring](ai-authoring.md) for field ownership, call identity, and a tested continuous policy reference.

```python
request_schema = {
    "type": "object",
    "required": ["text"],
    "additionalProperties": False,
    "properties": {
        "text": {"type": "string", "description": "Text to normalize"},
        "limit": {"type": "integer", "minimum": 1, "default": 100},
    },
}
```

R2R copies the input, supplies declared defaults, then validates it before calling the handler. `required` applies after defaults. To require an explicit caller value, declare it required without a default. Defaults fill omitted fields and preserve existing values. Nested defaults require the parent object to exist, or a default for that parent.

Validation preserves types: a numeric string stays a string; booleans and floating-point values are not integers. Optional fields may be omitted; an explicit null must satisfy the declared type. `additionalProperties` defaults to allowed and applies at the object where it is declared. Set it explicitly for each closed object.

The supported schema subset includes object properties, required fields, additionalProperties, enums, scalar types, numeric bounds, array item/length constraints, and nested validation. Use the runtime's validator as the authority for supported constructs. Top-level business fields use identifier names and avoid reserved `__` prefixes, `channel`, and `profile`; initialization arguments and request fields must have disjoint top-level names. Use `default_max_steps` for an initialization default and `max_steps` for a per-call override, selecting `request.get("max_steps", self.default_max_steps)`. Alternatively, declare the default in the request schema and omit the corresponding initialization setting.

Describe units, coordinate frames, time bases, and enum meaning in `description`. Cross-field rules, live device state, and authority checks belong in implementation logic.

## Results and arbitration

`result_channels` declares the names and types available in returned business data. A downstream step reads `${steps.STEP.result.NAME}`. Stream/Blob data uses declared ports instead of a small result field.

A plain handler dictionary is business data wrapped as a successful result. `return {"status": "failed"}` therefore still produces `success=True`. Use `context.result({"code": "INVALID_INPUT"}, success=False, message="Invalid input")` when a request cannot complete. Business keys named `status`, `success`, or `data` do not set the outer outcome. Successful data must satisfy declared result channels; failure data may use a separate error structure.

A completed decision such as `rejected` or `no_match` can remain successful business data for an explicit task branch. Document that behavior. If a stream request fails after submitting some actions, report the actual submitted count. See [business status and runtime outcome](ai-authoring.md#business-status-and-runtime-outcome).

An arbiter declares `arbitration_protocol: r2r.arbitration.v2`. For graph version 2 direct service intent entries, omitting explicit slots/request mappings lets the task expose the handler's request schema to the arbiter. Keep explicit mappings when the task changes field names or data sources.

Test valid input, defaults, missing fields, unknown fields, wrong types, enum bounds, nested objects, and array boundaries before testing the same contract in a Worker. Continue with [testing](testing-and-debugging.md) and [data formats](../data-communication/port-types.md).
