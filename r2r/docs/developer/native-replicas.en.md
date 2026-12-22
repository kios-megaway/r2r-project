# Automatic replicas and state synchronization for C++ primitives

C++ and Python automatic replicas share the scheduler, request lifecycle, Stream frame ledger, and state synchronization implementation. Both languages declare eligibility in the primitive contract. A Task enables scheduling with `scheduling: {enabled: true}`, references only primitive IDs and ports, and distributes complete primitive packages.

Ordinary C++ tasks still execute directly in Native Worker. When automatic replicas are enabled, the bundled Python Worker loads the C ABI plugin and supplies the shared routing, completion, ordering, scaling, and recovery runtime. Business computation remains compiled C++ code, and plugin calls release the GIL. Deployments using automatic replicas must retain the distribution's Python runtime.

Read [eligibility](#eligibility), [continuous processing](#continuous-processing), [Task configuration](#task-configuration), [stateful services](#stateful-services), and [building and testing](#building-and-testing) in order. See the [scheduling runtime](scheduling-runtime.en.md) for routing and failure semantics.

## Eligibility

This stateless one-input/one-output declaration uses the same contract as Python:

```yaml
id: R2R.Example.CppInference
lang: cpp
version: 1.0.0
author: R2R
summary: Process observations and publish inference results
args: []
waits: []
emits: []
inputs:
  - {name: frames, method: stream, type: r2r_msgs/msg/Json}
outputs:
  - {name: actions, method: stream, type: r2r_msgs/msg/Json}
request_schema: {type: object, properties: {}, additionalProperties: false}
execution: {side_effects: []}
scheduling:
  replica_safe: true
  ram_mb: 256
  min_replicas: 1
  max_replicas: 2
  idle_timeout_ms: 30000
  stream:
    processing: one_to_one
    input_mode: partitioned
    output_mode: ordered
    partition_key: json.sample_id
    retry_safe: true
    queue_capacity: 64
    frame_timeout_ms: 5000
```

For video streams, set `output_pacing: adaptive` in `stream` to smooth delivery. See [Smooth delivery of ordered video frames](scheduling-runtime.en.md#smooth-delivery-of-ordered-video-frames) for requirements and window sizing.

Declare `replica_safe` only after confirming that each instance can initialize independently and compute concurrently. Include model weights, working memory, and runtime overhead in the memory budget. `side_effects: []` excludes direct device commands and writes to shared external state. Set `retry_safe: true` only when repeating an input computation is safe. Port processing requires one declared input Stream and one declared output Stream, both with explicit message types.

The common runtime behavior maps to these C++ entry points:

| Runtime operation | Python | C++ |
| --- | --- | --- |
| Finite or continuous business execution | `execute(self)` | `Json execute(Context&)` |
| One service request | `serve(self, request, context)` | `Result serve(const Json&, InvocationContext&)` |
| Per-instance resource lifecycle | `configure()`, `setup()`, `teardown()` | The corresponding virtual methods |
| Explicitly filtered input | Input Stream `skip(reason)` | `ctx.skip(reason)` |
| Complete a multi-output batch | Output Stream `complete()` | `ctx.complete()` |
| Partition snapshot and restore | `export_state()`, `import_state()` | Methods with `const StateContext&` |
| Mergeable state updates | `export_delta()`, `merge_state()` | Methods with `const StateContext&` |

## Continuous processing

Continue to use `execute()` for a persistent Stream loop and `serve()` for one request. Here `serve()` acknowledges service activation; observations and inference results travel through Stream rather than the request channel.

```cpp
#include <r2r/primitive.hpp>

class Inference final : public r2r::Primitive {
public:
    void setup() override {
        // Initialize this instance's model weights and compute resources here.
    }
    r2r::Result serve(const r2r::Json&, r2r::InvocationContext& ctx) override {
        return ctx.result();
    }
    r2r::Json execute(r2r::Context& ctx) override {
        while (!ctx.cancelled()) {
            auto frame = ctx.read("frames", 100);
            if (!frame) continue;  // Poll cancellation while waiting for inputs.
            auto observation = r2r::Json::parse(frame->at("json").get<std::string>());
            auto result = observation;  // Replace with inference; retain sample_id.
            result["inference_done"] = true;
            ctx.write("actions", {{"json", result.dump()}});
        }
        return r2r::Json::object();
    }
    void teardown() override {
        // Release model resources; handle partially completed setup as well.
    }
};
R2R_EXPORT_PRIMITIVE(Inference)
```

`ctx.read()` returns a typed message's field mapping: the body of `r2r_msgs/msg/Json` is its `json` field. An explicit `json` field in `ctx.write()` produces a typed R2RM frame. Arbitrary business dictionaries retain the legacy raw-JSON representation. `read_raw()` and `write_raw()` preserve wire bytes for custom codecs.

For image, Tensor, and other `uint8[]` fields, use `ctx.read_packed()` to keep the field as a contiguous byte buffer. The default `ctx.read()` preserves JSON-compatible integer arrays and can create many integer elements for large payloads. The current `Json` value owns the buffer; do not retain a reference to its storage after that value is destroyed. You can write the message back directly or place new bytes in `Json::binary()`:

```cpp
auto frame = ctx.read_packed("images");
if (frame) {
    const auto& data = frame->at("data");
    if (data.is_binary()) {
        const auto& pixels = data.get_binary();
        // consume_pixels(pixels.data(), pixels.size());
    } else {
        const auto pixels = data.get<r2r::Bytes>();  // Older host: integer array.
        // consume_pixels(pixels.data(), pixels.size());
    }
    ctx.write("images_out", *frame);
}
```

The interface keeps the declared message type and field semantics. The current Worker and C++ SDK negotiate packed-byte support; older Workers fall back to the existing JSON-array path, so handle both field representations as shown above. Contiguous buffers require nlohmann/json 3.8 or later; builds with older JSON headers retain integer arrays. The adapter still copies byte buffers, so this reduces integer-object creation and JSON conversion without promising zero-copy transfer.


The runtime maintains input identity, source namespaces, and routing generations. A successful write completes the current one-to-one frame. Other cardinalities use explicit completion:

| `stream.processing` | C++ operation | Effect |
| --- | --- | --- |
| `one_to_one` | Read, then write once | Acknowledge input and submit one output |
| `zero_or_one` | Write once or call `ctx.skip("reason")` | Submit output or explicitly acknowledge filtering |
| `one_to_many` | Write zero or more times, then call `ctx.complete()` | Commit the complete output batch for this input |

These operations belong to one business thread. Failures and cancellation cross the C ABI back to the shared runtime, preserving `StreamStopped` semantics. Do not swallow port errors and subsequently submit results for the same input.

When a primitive implements only `serve()`, each external request invokes that handler once. It may read a Stream frame and write its result during the call; the request ID and the frame ID remain separate. Incoming frames alone do not create service requests. Use the persistent `execute()` loop above when Stream arrival should drive inference continuously.

### Legacy Stream handlers and broadcast aggregation

Existing packages that omit `stream.processing` can implement the same compatibility hooks as Python. These hooks are optional; the standard partitioned processing path above uses `execute()` or `serve()`.

```cpp
r2r::Json process_stream(const std::string& input_port,
                         const r2r::Json& message,
                         r2r::StreamContext& ctx) override {
    // Return a map from declared output port names to message field maps.
    return {{"actions", {{"json", message.at("json")}}}};
}

r2r::Json aggregate_stream_results(const r2r::Json& results,
                                   r2r::StreamContext& ctx) override {
    // Each element has member and outputs fields. Choose or combine results.
    return results.at(0).at("outputs");
}
```

`StreamContext` carries `input_id`, `partition_key`, `sequence`, `generation`, and the invocation identity. Its `affinity_key` equals the partition key. Input messages and result messages use field maps; byte-array fields are integer arrays in C++, including when the plugin runs through the scheduled adapter. The runtime converts returned maps to the declared port types.

Broadcast mode requires `aggregate_stream_results()` and the legacy Stream contract without `processing`. Ordinary port processing uses `input_mode: partitioned`. The package probe rejects a missing hook or an incompatible port declaration before the package is accepted.

## Task configuration

Bind the service between application-provided source and sink primitives:

```yaml
services:
  inference:
    primitive: R2R.Example.CppInference@1.0.0
    scheduling: {enabled: true}
    inputs: {frames: observations}
    outputs: {actions: actions}
steps:
  - step_id: activate
    service: inference
    request: {}
  - step_id: camera
    action: R2R.Example.ObservationSource
    depends_on: [activate]
    outputs: {frames: observations}
  - step_id: consumer
    action: R2R.Example.ActionSink
    inputs: {actions: actions}
```

Keep device constraints on acquisition and device-control steps. Candidate compute nodes need a compatible complete C++ primitive package, including weights and dependencies. Package architecture, version, and contract checks still apply. Matching IDs alone do not make arbitrary Python and C++ implementations interchangeable: replicas must satisfy the same complete contract.

## Stateful services

Request handlers obtain their partition from `InvocationContext::affinity_key` and their instance identity from `replica_id`. Declare `stateful_handoff`, `state_format`, and `state_model`, then implement the corresponding hooks. Package probing and runtime loading both check the implementation.

```cpp
#include <r2r/primitive.hpp>
#include <map>

class Counter final : public r2r::Primitive {
    std::map<std::string, int> counts;
public:
    r2r::Result serve(const r2r::Json&, r2r::InvocationContext& ctx) override {
        return ctx.result({{"count", ++counts[ctx.affinity_key]}});
    }
    r2r::Json export_state(const r2r::StateContext& ctx) override {
        // Export only the requested partition, not another caller's state.
        return {{"count", counts[ctx.affinity_key]}};
    }
    void import_state(const r2r::Json& state, const r2r::StateContext& ctx) override {
        counts[ctx.affinity_key] = state.at("count").get<int>();
    }
};
R2R_EXPORT_PRIMITIVE(Counter)
```

Use `routing_mode: affinity`, `state_model: partitioned`, and an application-defined `state_format` for this example. Migration waits for the current request to finish and switches ownership after the target acknowledges state import. Independent partitions can run concurrently. `StateContext` exposes `affinity_key/version/epoch/state_format/request_id/replica_id/update_id`, with the same meanings as Python.

Mergeable state additionally implements `Json export_delta(const StateContext&)` and `void merge_state(const Json&, const StateContext&)`. Merges must be commutative, associative, and idempotent; application results are eventually consistent. Hooks run at request boundaries on the instance's business thread. Failed migration or uncertain state does not trigger automatic replay of a possibly mutating request.

A primitive that also implements arbitration retains `arbitrate()` in the scheduled adapter. Both v1 and v2 preserve the current invocation identity and cancellation; v2 responses are checked against the frozen context before admission.

Rebuild plugins with the current SDK to opt into state-transfer or Stream compatibility hooks. The ABI adds optional tails guarded by `struct_size` and capability bits. Existing v1 execution plugins and state-capable plugins without the newer Stream tail remain loadable for their implemented capabilities.

## Stream I/O performance

Primitives rebuilt with the current C++ SDK negotiate a structured C ABI path for `Context::read()`, `Context::write()`, and `Context::cancelled()`. When both the plugin and Worker support it, the runtime converts directly between C++ values and Python message fields, removing per-frame JSON text encoding, parsing, and ctypes callbacks. Primitive interfaces and Task declarations stay the same. Existing plugins and hosts without this capability automatically use the original JSON path, allowing devices to be upgraded incrementally.

The optimization covers value conversion between a C++ plugin and the shared runtime. Port operations, frame completion, ordering, and replica scheduling still use the shared Python runtime. Python operations acquire the GIL; C++ business computation and structured value reception release it. Raw byte interfaces keep their existing transport path. Structured messages still allocate field objects and copy data where required, so application gains depend on payload shape and size, model computation, and network transfer.

Run the comparison below from the source directory. It alternates the legacy and structured paths through the same C++ plugin, verifies output values and processing counts, and reports microseconds per read/write iteration using the median of five runs by default. The measurement includes adapter conversion and mock in-process ports; it excludes network transport, distributed frame accounting, and model inference. Validate complete Task throughput with real Daemons and application workloads.

```bash
/usr/bin/python3 tests/performance/native_stream_benchmark.py --build build-e2e
```

## Building and testing

Continue to use `r2r build`, `r2r pack`, and `r2r install` for the entire package. Rebuilding synchronizes the current `assets/` tree: deleted weights and configuration files disappear from the staged package and subsequent archives, including when the source assets directory is removed entirely.

`r2r::testing::PrimitiveTest<T>::execute()` supports local finite calls, while `invoke()` tests request handlers. They share configuration, initialization, setup, and release. Supply a mock host for transport-dependent tests. Validate package declarations, request schemas, result channels, and distributed behavior through real Daemon/Worker integration tests.

From the R2R source directory:

```bash
/usr/bin/ctest --test-dir build-e2e --output-on-failure \
  -R 'native_adapter|native_replica_e2e|native_message_codec|native_handlers_e2e|native_primitive_e2e|replica_e2e'
```

`native_adapter` exercises the C ABI boundary, identity, cancellation, state hooks, and explicit frame completion. `native_replica_e2e` replaces compute primitives in the Python acceptance scenarios with compiled C++ packages, using multiple real local Daemons to verify cross-node migration, discovery, scaling, measured aggregator routing, and ordered output. Hardware and inference are mocked; ARM hardware acceptance is a separate run.
