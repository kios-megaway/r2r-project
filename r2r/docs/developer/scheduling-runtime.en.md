# Scheduling, replicas, and state synchronization

C++ primitives join the same automatic replica runtime through the C ABI adapter. See [Automatic C++ replicas and state synchronization](native-replicas.en.md).
This guide describes the runtime paths, primitive declarations, and state interfaces implemented on the `V0.8.0` branch. Start with the [developer quick reference](../../../docs/en/developer-guide/quick-reference.md), then choose a replica model according to the state your service keeps between requests.

## 1. Execution model and scope

Finite steps use STSA auctions to select an execution node. Primitive identity, version, author, device model, physical capabilities, and authorization constrain eligibility. Declaring `spec.scheduling` enables execution timing for finite Python and Native Worker calls. The runtime maintains separate RLS profiles for each resolved contract and environment; after at least three valid samples, a profile may reduce subsequent bids.

Automatic replicas require both `scheduling.replica_safe: true` in the primitive and `scheduling.enabled: true` in the task service binding. The coordinator tracks members, starts instances to maintain the minimum or serve waiting concurrent requests, and dispatches only to members with a recent READY receipt. Each instance executes `serve()` serially on its Worker owner thread, while separate instances can run concurrently. Placement first attempts another eligible node and falls back to local Workers when appropriate. Both the initial instance and additional replicas reserve their declared RAM/VRAM before loading and retain the reservation until execution exits. Additional replicas leave one idle Worker slot in their environment for finite steps; insufficient Worker capacity delays or rejects expansion. Additional instances rejected before execution are recorded as `SKIPPED` with their admission reason, preserving business-step results.

| Application model | Primitive declaration | Call convention | State behavior |
| --- | --- | --- | --- |
| Stateless request pool | `routing_mode: pool`, `stateful_handoff: false` | Each request carries all required inputs | Instances calculate independently |
| Partitioned session state | `routing_mode: affinity`, `stateful_handoff: true`, `state_model: partitioned` | Every call supplies a stable `affinity_key` | One writer per key, parallel execution across keys, snapshot handoff |
| Mergeable shared state | `routing_mode: pool`, `stateful_handoff: true`, `state_model: mergeable` | The primitive defines a mergeable data structure | Concurrent local updates converge through ordered delta delivery and idempotent merging |

A stateful service can therefore have several active instances. Partition ownership serializes writes for one key while other sessions run elsewhere. Shared state additionally supports concurrent writers when the author provides a commutative, associative, and idempotent merge. For example, a growing counter can maintain one component per replica and merge each component by maximum. A read-modify-write operation that overwrites one total needs partition ownership or an application transaction store.

## 2. Admission requirements

Automatic replication supports Python request services implementing `serve(request, context)` and scheduled Stream services using `execute()`, `serve()`, or both. The primitive must explicitly declare `execution.side_effects: []`, a positive `ram_mb`, and at most eight replicas, and satisfy existing contract, model, and resource checks. Device-write-authorized steps and arbiters do not use automatic replicas. Stream ports can use the data-plane contract below; signal ports retain a single owner.

A task service binding opts into replica management, and its call steps supply requests and partition keys. Finite `execute()` steps continue to represent individual invocations: replica metadata alone does not expand them into a service pool.

| Field | Default | Validation and behavior |
| --- | --- | --- |
| `replica_safe` | `false` | Author declares independent instances safe |
| `routing_mode` | `pool` | `pool` or `affinity` |
| `ram_mb` / `vram_mb` | `0` / `0` | Finite nonnegative numbers; automatic replicas require positive RAM, and requested VRAM requires measured node capacity |
| `min_replicas` / `max_replicas` | `1` / `3` | Contract range 1–1,000,000, maximum at least minimum; runtime replicas currently cap the maximum at 8 |
| `idle_timeout_ms` | `30000` | Integer 100–3,600,000; idle redundant members without partition ownership may retire |
| `stateful_handoff` | `false` | Enables state hook validation and synchronization for replicas |
| `state_model` | `partitioned` | `partitioned` requires affinity routing; `mergeable` uses delta merging |
| `state_format` | Absent | Required for stateful replicas; nonempty string, at most 128 characters; change it when the format changes |
| `priority_class` / `preemptible` | `normal` / `true` | Priority/preemption metadata; cross-service priority preemption still awaits integration |
| `deadline_ms` / `target_miss_rate` | `100` / `0.02` | Finite positive number / finite number in [0,1]; request deadlines and policy parameters; task `cycle_targets` separately declare Stream cycle quality |
| `handoff_fallback` | `pause_resume` | `none` or `pause_resume`; stopping a source to make room before target loading still awaits full integration |

Omitting `scheduling` preserves existing behavior. Contract validation rejects unknown fields and incorrect types; capability discovery also checks that synchronous state hooks exist and accept the supported signatures. The primitive author supplies and tests state contents, partition isolation, and merge properties.

## 3. Task cycle targets and scale-out

Use top-level `cycle_targets` to declare an input-to-output latency budget for one step or a group of steps. `period_ms` is the budget for each input and its corresponding output. `target_miss_rate` is the permitted fraction of samples exceeding that budget and defaults to `0.02`. This example asks the runtime to complete the path from camera publication to VLA action publication within 200 ms for at least 98% of input samples.

```json
{
  "id": "vla_loop",
  "graph_version": 2,
  "cycle_targets": [
    {
      "id": "control_loop",
      "steps": ["camera", "vla"],
      "input": "camera.frames",
      "output": "vla.actions",
      "correlation_key": "json.sample_id",
      "period_ms": 200,
      "target_miss_rate": 0.02
    }
  ],
  "services": {
    "vla": {
      "primitive": "R2R.Example.VLA",
      "scheduling": {"enabled": true},
      "inputs": {"frames": "observation_bus"},
      "outputs": {"actions": "action_bus"}
    }
  },
  "steps": [
    {"step_id": "activate", "service": "vla", "request": {}},
    {
      "step_id": "camera", "action": "R2R.Example.Camera",
      "background": true, "outputs": {"frames": "observation_bus"}
    },
    {
      "step_id": "joints", "action": "R2R.Example.Joints",
      "background": true, "inputs": {"actions": "action_bus"}
    },
    {"step_id": "run", "action": "R2R.Example.Wait", "params": {"duration_s": 30}}
  ]
}
```

Replace the example primitive names and wait parameters with your project implementations. The camera and VLA use `r2r_msgs/msg/Json` messages and preserve the same `sample_id` inside the `json` string: for example, input `{"sample_id":"42","positions":[0.1]}` and output `{"sample_id":"42","targets":[0.15]}`. `correlation_key: "json.sample_id"` parses the `json` field before reading `sample_id`. The key must be a nonempty string or integer whose encoded representation fits within 256 bytes. Give each input a unique ID and preserve it in the output to support correlation and duplicate detection.

`steps` must reference existing steps or service owners and include at least one Stream service with replicas enabled. A multi-step target also requires `input`, `output`, and `correlation_key`. Both boundaries name connected Stream **output ports** as `step_id.port`, so `input: "camera.frames"` starts timing at camera publication. Each boundary must belong to a listed step and be bound to a business channel. To include camera acquisition time, move the boundary upstream to the output carrying the acquisition request or trigger. A single-step target can use `{"id":"infer","steps":["vla"],"period_ms":200}`; this measures the VLA aggregator's input acceptance through result publication.

The service's aggregator Worker subscribes directly to explicit boundaries and correlates their arrivals using one monotonic clock. Business payloads remain on the data plane; the coordinator receives statistics and topology state. Measurements include the effect of boundary transport to the observer. Each target retains at most 256 pending IDs and the latest 128 timing samples. An input without output after `max(1000 ms, 4 × period_ms)` counts as a miss, as does an unfinished input evicted at capacity. Late and duplicate messages are ignored within the bounded deduplication window. Reversed cross-topic arrival order and invalid correlation fields increment `invalid`.

Scale-out considers both backlog and cycle quality. Backlog at or above `max(4, queue_capacity / 2)` is the fast trigger. A cycle target can also request growth after at least three samples when its `miss_rate` exceeds `target_miss_rate` and backlog exceeds the number of live instances. After a growth request, at least three additional successful outputs, committed topology, and READY status from all live members are required before further growth. `replica_safe`, resource budgets, node admission, and `max_replicas` constrain actual launches.

Run `./bin/r2r_cli --url ws://127.0.0.1:9000 scheduler status --json` and inspect `replica_pools[].members[].stream_cycle_targets`. `latency_ms` is the mean correlated completion latency in the window (`null` when no timed completions remain), `miss_rate` includes expired or evicted inputs, and `output_interval_ms` is a smoothed interval between deduplicated outputs, including late outputs whose correlated inputs have expired. The report also includes `samples`, `pending`, `expired`, `evicted`, and `invalid`. Output interval describes cadence separately from per-input latency; it is diagnostic, while current scaling uses backlog and miss rate. For shorthand single-step targets, use the member's `stream_output_interval_ms`.

The period is a scheduling objective. Fixed-step costs, intrinsic inference latency, network transport, input rate, and available resources determine actual performance. Replication increases throughput for independent samples, while meeting a latency budget depends on those other costs as well. Continuous Stream pools can scale in after load remains below capacity for `idle_timeout_ms`. Cycle violations prevent scale-in while work is queued; once both the queue and in-flight set are empty, historical violations no longer prevent retirement. The runtime first commits a draining generation, stops new assignments to the selected member, and waits for acknowledgement of work from earlier generations and replication of the current journal revision before stopping the instance. The aggregator, original service, fixed compute target, and members owning request-state shards are protected. The effective minimum therefore also depends on whether these roles share an instance.

When the aggregator loses its heartbeat, the coordinator marks the pool with `stream_fault` and stops publishing topology updates. Workers pause dispatch when their local two-second topology lease expires. This bounds continued operation after loss of contact; confirming a stop across a network partition still requires an independent mechanism. Aggregator takeover requires a confirmed stop and an online recovery peer with the latest acknowledged ledger. A session already marked with `stream_fault` requires callers to reconcile business outcomes and create a new session. A coordinator restart ends unfinished sessions that cannot be reconstructed as `SESSION_FAILED`, avoiding automatic replay of external side effects.

## 4. Replicate a continuous Stream service

A scheduled Stream service uses `get_input_stream()` and `get_output_stream()` in either entry point. Implement `execute()` to consume frames continuously, or implement `serve(request, context)` when the caller decides how many frames to process. A service request invokes `serve()`. Its payload supplies parameters such as `count`, and each successful port read supplies one sensor frame. A request may process several frames by completing each one before reading the next.

The declaration below requires one bound upstream source, one input, and one output. Replicated port processing currently uses `input_mode: "partitioned"`; choose a key that represents the unit of business processing. For parallel VLA frames, use a frame ID. A camera ID instead keeps frames from the same camera serialized.

```python
import json
import r2r
from r2r.msg import message_class

JsonMessage = message_class("r2r_msgs/msg/Json")

@r2r.primitive(name="R2R.VLA.Policy", version="1.0.0", author="acme", spec={
    "args": [], "emits": [], "waits": [], "execution": {"side_effects": []},
    "inputs": [{"method": "stream", "name": "frames", "type": "r2r_msgs/msg/Json"}],
    "outputs": [{"method": "stream", "name": "actions", "type": "r2r_msgs/msg/Json"}],
    "request_schema": {"type": "object", "properties": {"count": {"type": "integer", "minimum": 0}}},
    "scheduling": {
        "replica_safe": True, "min_replicas": 1, "max_replicas": 4, "ram_mb": 2048,
        "stream": {"input_mode": "partitioned", "partition_key": "json.sample_id",
                   "output_mode": "ordered", "processing": "one_to_one",
                   "queue_capacity": 64, "frame_timeout_ms": 5000}
    }
})
class VLA(r2r.R2RPrimitiveBase):
    def setup(self):
        self.model = load_policy()
        self.frames = self.get_input_stream("frames")
        self.actions = self.get_output_stream("actions")

    def infer_frame(self, frame):
        value = json.loads(frame.json)
        action = {"sample_id": value["sample_id"], "targets": self.model.predict(value)}
        if not self.actions.write(JsonMessage(json=json.dumps(action))):
            raise RuntimeError("could not queue the action")

    def execute(self):
        while not r2r.is_cancelled():
            frame = self.frames.read(timeout_ms=100)
            if frame is not None:
                self.infer_frame(frame)

    def serve(self, request, context):
        # Return the number of frames completed before timeout or cancellation.
        done = 0
        while done < request.get("count", 1) and not context.cancelled():
            frame = self.frames.read(timeout_ms=10000)
            if frame is None:
                break
            self.infer_frame(frame)
            done += 1
        return context.result({"count": done})
```

Bind the service with `scheduling.enabled` and connect its input and output to the producer and consumer channels. The example implements both entry points. The worker can run a waiting request when the continuous loop reads its next frame. Both handlers run on the same business thread, and `serve()` must finish its active frame before returning. For request-only consumption, omit the `execute()` override. In that mode each `read()` during a real request advertises capacity for one frame.

`one_to_one` requires exactly one successful write after each successful read. With `zero_or_one`, call the input handle's `skip(reason)` when a frame intentionally has no output. With `one_to_many`, write one or more outputs and call the output handle's `complete()` to commit them as one frame result. A read timeout returns `None`; it does not mark a frame as skipped or failed. Queues are bounded by `queue_capacity`. Uncertain frames are not retried by default. Setting `retry_safe: true` allows retries for eligible partitioned inputs and state models; the declaration requires repeated execution and all external effects to be safe. `replica_safe` alone does not provide that guarantee. End-to-end loss recovery still requires application-level sequence checks, persistence, acknowledgements, and deduplication.

The aggregator receives business inputs, dispatches independent frames to READY replicas, and publishes results to the existing output channel according to `ordered` or `latest`. Topology changes are prepared before they are committed; frames already dispatched are settled against their original instance and generation. Use `scheduler_route_stream(session_id=..., service_id=..., target_replica=...)` to pin future compute to a replica `step_id` shown in status, or pass `None` to restore pool routing. The returned generation identifies the requested route generation. Check `topology_committed` and the aggregator's `stream_drained_generation` to observe application and settlement of old in-flight work. This operation does not move the aggregator or guarantee immediate physical instance reclamation; removing a failed compute member and recovering an aggregator are separate membership and recovery operations.

Query scheduling through the management WebSocket `scheduler_status` command or `DaemonClient.scheduler_status()`. The `stream_compute_target`, `aggregator_instance`, `topology_generation`, `topology_committed`, and `stream_drained_generation` fields expose the compute target, aggregator, and topology transition. A drained generation means old in-flight computation completed or was settled by timeout; it does not prove that business output was persisted or acknowledged by downstream consumers.

### Replica granularity and primitive package distribution

Task authors enable automatic scheduling with `"scheduling": {"enabled": true}`, while primitive authors declare the compute boundary inside the primitive. Each candidate needs the compatible full package, including weights, configuration, and runtime libraries. Package deployment therefore remains a whole-package operation. Runtime replicas can execute either the complete Stream processing path or a declared compute method; both use the same Task configuration.

For a Python segmentation primitive that retains source images at its aggregator, mark inference with `@r2r.replica_stage` and consume its `.map(...)` completions. The runtime selects the single stage declared in the primitive contract. Stage distribution currently requires stateless computation, explicit input/output port names, and a `correlation_key` matching `scheduling.stream.partition_key`. This fragment illustrates the connections inside the primitive class; the application implements `load_model`, `unload_model`, `predict_mask`, and `render`:

```python
@r2r.replica_stage(
    setup="load_model", teardown="unload_model",
    inputs=("frames",), outputs=("mask",),
    correlation_key="json.sample_id",
)
def infer(self, frames):
    # Receive the frames port message; return results keyed by output port.
    return {"mask": self.predict_mask(frames)}

def setup(self):
    self.load_model({})  # The aggregator also loads a model for local inference.
    self.frames = self.get_input_stream("frames")
    self.segmented = self.get_output_stream("segmented")
    self.completions = self.infer.map(frames=self.frames)

def serve(self, request, context):
    for _ in range(request["count"]):
        completion = next(self.completions)
        original = completion.sources["frames"]  # Retained input for this frame.
        mask = completion.results["mask"]       # Matching local or remote result.
        self.segmented.write(self.render(original, mask))
    return context.result({})

def teardown(self):
    self.completions.close()
    self.unload_model({})
```

Each remote replica calls the declared `load_model(context)` before becoming ready and receiving inference frames, and calls `unload_model(context)` when reclaimed. The aggregator runs its complete `setup()`, `serve()`, and `teardown()` lifecycle, retaining source images and rendering overlays there. Remote replicas return only their declared compute results. Frame identity joins each result with the exact original messages in `completion.sources`, and completions are delivered in input order. Multiple inputs and outputs are accessed by their port names.

By default, when remote replicas are present, the runtime fills a bounded remote work window before running local compute on the original business thread, allowing devices to work concurrently. `queue_capacity` bounds that window. The partial-stage protocol uses nonblocking sends and small admission acknowledgements, limiting each remote to two unacknowledged large messages so a slow link does not block the aggregator business thread. Partial compute replicas use one instance per device; the aggregator discovers new devices and reports them to the coordinator before admission. With a local instance alone, `.map(...)` executes locally without remote encoding or transport. A direct `self.infer(frame)` call always stays local. Continue using the preceding `stream.processing` mode when the complete primitive should process distributed frames. A service request covering an entire video should set `request_timeout_ms` on its Task call step to cover that duration; the default request timeout is 30 seconds.

### Smooth delivery of ordered video frames

> **0.8.0 backport:** Before using these options, update the coordinator, participating Workers, SDK, and primitive packages together. Earlier 0.8.0 builds may not recognize the new fields. Omitting them retains `output_pacing: none` and `input_policy="fifo"`.

If video playback stalls despite high average FPS, measure the gaps between consecutive frames. While the aggregator runs a slow local inference, several remote frames may finish. Delivering them all at once after the local call returns creates a visible burst.

Set `output_pacing: adaptive` in the **primitive spec** under `scheduling.stream` to pace delivery using observed replica speeds. The Task still only enables scheduling. This example configures the stage above. For whole-primitive Stream processing, keep the existing `processing` declaration as well.

```yaml
scheduling:
  replica_safe: true
  stream:
    input_mode: partitioned
    partition_key: json.sample_id
    output_mode: ordered
    output_pacing: adaptive
    queue_capacity: 24
```

`adaptive` requires `partitioned` input and `ordered` output. The aggregator estimates the combined rate from healthy replicas’ moving average compute times, then adjusts the interval based on how many consecutive frames are ready at the head of the queue. For example, devices taking 200 ms and 100 ms per frame together produce about 15 FPS, for a target interval of about 67 ms. With only one measured replica, ready results are delivered immediately. Later frames still wait for earlier work; pacing never skips a frame to catch up.

For Python `.map(...)`, the aggregator starts one in-process compute thread when it first needs concurrent local work. It calls local `infer()` serially while the business thread can collect earlier frames and render masks. The model is loaded only once. Enable this mode only if rendering and inference can overlap and the compute thread can use resources created in `setup()`. Keep the default `output_pacing: none` for thread-bound model contexts or when rendering mutates inference buffers.

`queue_capacity` bounds prefetch. A producer that replaces each consumed frame also benefits from smoother delivery, whereas an independent camera keeps its own capture clock. A larger window absorbs more jitter at the cost of queueing delay. Measure FPS, P95/P99 inter-frame gaps and per-frame end-to-end latency together.

#### Live video: keep the capture clock and discard stale inputs

For live video, send frames according to the camera clock or original video PTS. A 25 FPS source advances its frame ID every 40 ms independently of inference. A device processing one frame per second should therefore see source IDs around 0, 25, 50, and so on. Keep the default `fifo` policy with upstream backpressure for offline processing of every frame.

For a single-input Python stage, use:

```python
@r2r.replica_stage(
    setup="load_model", teardown="unload_model",
    inputs=("frames",), outputs=("mask",),
    correlation_key="json.sample_id", input_policy="latest",
)
def infer(self, frames):
    return {"mask": self.predict_mask(frames)}
```

When capacity becomes available, `.map()` selects the newest message from a snapshot of the input queue, discarding older messages before dispatch. Already admitted frames retain ordered delivery. `completion.frame_id` preserves the original source ID, which may skip, while `completion.sequence` counts admissions. `self.completions.dropped_inputs` counts messages deliberately discarded by this iterator; account for capture and transport losses separately. Align multiple sensors into one message before applying this policy.

`input_policy="latest"` controls **which frame to compute**. Combine it with `output_mode: ordered` and `output_pacing: adaptive` to adjust prefetch based on active members’ compute and transfer times, up to `queue_capacity`.

**Why can an online device stop receiving new frames?** With ordered delivery, a slow member can delay a whole group of results. Once each measured device has at least three samples, the aggregator compares candidate groups. It can place slower members on standby if the faster group retains at least 90% of estimated processing capacity and cuts the slowest compute-plus-transfer time by at least 25%. An existing selection can retain as little as 88% before it is reconsidered. These are estimates rather than guarantees about observed FPS.

Check `replica_pools[].stream_routing_members[]` in `scheduler_status`. A member with `freshness_standby: true` remains online with its model loaded, while other members receive new work. Admitted frames still finish in order. An aggregator on standby continues to receive inputs, render and publish results. Membership changes, active member slowdowns and failures can restore dispatch. A standby device keeps its last speed estimate; the runtime sends no extra probe images to refresh it.

For a finite video, use a terminal frame ID or explicit end protocol instead of waiting for as many results as source frames.

Record actual arrival times on a monotonic clock. At each display tick, hold the most recent result until the next one arrives. Measure source FPS, discarded inputs, output update intervals and capture-to-receipt latency separately. Concatenating results at a fixed FPS would change the timing.

### Partial compute replicas during disconnection and network degradation

A partial compute stage must permit repeated computation of the same input after failure. Keep external side effects outside the stage, and perform overlays, device control, or external writes in the aggregator's completion handler. The runtime retains the original inputs and fences each remote attempt by instance identity and `attempt`. Once a frame is reassigned, results from an earlier attempt are ignored; `.map(...)` continues to deliver completions in input order.

The aggregator learns processing time and round-trip overhead from completed work. When a previously measured replica has outstanding work but stops returning results, the runtime suspends bulk dispatch to it, returns its outstanding frames to the dispatch queue, and selects healthy remote capacity. If no healthy remote is available, the business thread computes those frames locally. The no-progress window is `max(1 second, 4 × (processing EWMA + round-trip overhead EWMA))`, capped by `frame_timeout_ms`. Each completion refreshes progress for the serial replica queue, so healthy queued work can continue. Every individual attempt also retains the `frame_timeout_ms` hard deadline; an unmeasured cold replica uses that deadline.

On receipt, a replica acknowledges admission before executing work serially on its business thread. At most once per second per replica, the aggregator retries unacknowledged delivery under the same attempt identity or sends a small cached-result query for acknowledged work. Queries avoid retransmitting admitted images. Replica deduplication re-acknowledges repeated delivery without reexecuting the same attempt, and completed results remain queryable in a bounded cache. These messages use the existing data channels without per-frame coordinator calls; local-only execution still calls the method directly. Participating devices must use a consistent runtime version.

After a no-progress event or timeout, the replica backs off for 5 seconds. Recovery uses actual work with at most one outstanding probe frame; a successful result clears the backoff and updates the performance estimate. If topology membership removes a replica or replaces its incarnation, outstanding work is reassigned on the next poll. A surviving replica can relearn its performance after network recovery. A replica already removed by the coordinator must be discovered again, load its resources, and join a committed topology. Measure failure detection separately from recovery to the original throughput, since model loading and queueing affect the latter.

The coordinator removes an initialized remote compute instance after six seconds without a Stream heartbeat, allowing recovery when the node remains online but its replica has stopped. A remote session containing only replica-safe partial compute instances may be readmitted after it exits because of coordinator loss. Ordinary business sessions retain terminal tombstones. Readmission initializes the model again and commits a new instance identity and topology.

Transport cleanup also matters during a network partition. `network.zenoh.link_lease_ms` controls how long Zenoh tolerates a silent peer; the default is 3000 ms and the accepted range is 1000–60000 ms. The runtime wakes and closes the disconnected link's transmission queues before cleaning up its routes, releasing control publications that would otherwise retain the routing lock. This lease and the replica progress detector operate at different layers. Ordered output still waits for missing frames to finish on healthy replicas, so the lease is not an application recovery deadline. Deployments with sustained high latency or packet loss can increase it and measure the resulting balance between false disconnects and recovery time.

```yaml
network:
  zenoh:
    link_lease_ms: 3000
```

A three-device DINO run on December 11, 2026 exercised remote disconnections, delay and loss, process crashes, simultaneous loss of both remotes, and repeated link flaps. All 6000 frames eventually arrived in order. Abrupt single-node loss and process crashes produced dispatch fault observations in about 1–2 seconds, while two jitter scenarios took about 18 seconds and the longest continuous output pause reached 27.69 seconds. An unaffected remote also lost its replica and reloaded its model. These results validate frame completion for that run while leaving jitter detection and fault isolation as performance gaps. The aggregator stayed on the same device; aggregator failure takeover and statistical recovery bounds from repeated identical runs were not tested.

Acceptance should timestamp failure detection, reassignment, compute completion, downstream reception, and throughput recovery separately. Processing time and round-trip overhead in `stream_routing_members` describe the replica compute channel. The time at which the aggregator calls output `write()` describes local publication progress. Measure user-visible pauses at the actual consuming primitive, using a shared monotonic clock on one device or calibrated clocks across devices. Transport recovery, topology commit, the input window, and model reload also affect recovery time and require disconnection tests in the target deployment.

This fast recovery policy applies to stateless partial compute stages. Whole-primitive `stream.processing` retains its `retry_safe`, retry-count, and state contracts. Stateful workloads require their state synchronization mechanism. Ordered delivery may pause while missing frames are recomputed. Aggregator loss additionally requires input retention and business lifecycle recovery and needs separate validation.

### Automatic discovery and replica admission

While a replicated Stream service is active, its current aggregator periodically checks for newly READY cluster nodes. It queries each node's capability catalog by primitive ID, then verifies the version, author, full primitive contract, and dynamic task protocol. The aggregator reports a match to the task coordinator. The coordinator queries the candidate again, validates the reporter against the current aggregator instance and topology generation, and uses a node-pinned auction to apply task constraints. The candidate then loads the primitive and passes resource admission. It receives frames only after its READY receipt and the new topology generation are committed.

Inspect `replica_pools[].stream_discoveries` in `scheduler_status`. Each row contains `node_uid`, `executor_incarnation`, `reporter`, `generation`, and `status`. `ready` means the replica loaded and joined the committed topology. `rejected` means placement or readiness failed; check the candidate's primitive contract, task device constraints, resource capacity, and replica load logs. Candidate scanning runs about once per second, and a continuously READY node is rechecked at most every 5 seconds while replica capacity remains available. Observing a node leave READY clears its scan cache, so a returning READY node can be checked again. Discovery exchanges capability and control metadata only; images and inference results continue over Stream data channels.

Discovery follows `max_replicas`, device and model requirements, primitive version and author contract, node resource admission, and the existing topology transition. The coordinator remains authoritative for membership; an aggregator report alone cannot change topology. Candidate nodes must already have a primitive matching the service contract. Automatic primitive file distribution is separate from replica discovery.

## 5. Partitioned state example

Save the following primitive as `R2R_Example_SessionCounter__acme.py` in your project primitive directory and install it through the [primitive development workflow](../../../docs/en/developer-guide/primitives/primitive-basics.md). Candidate nodes should have the same version, author, and complete contract.

```python
import r2r
from r2r import StateContext

@r2r.primitive(
    name="R2R.Example.SessionCounter__acme", version="1.0.0", author="acme",
    spec={
        "summary": "Count requests per session",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        "execution": {"side_effects": []},
        "request_schema": {
            "type": "object", "properties": {}, "additionalProperties": False
        },
        "scheduling": {
            "replica_safe": True, "ram_mb": 32, "vram_mb": 0,
            "routing_mode": "affinity", "min_replicas": 1, "max_replicas": 3,
            "stateful_handoff": True, "state_model": "partitioned",
            "state_format": "session-counter.v1"
        }
    }
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        # Each instance owns separate partitions. Load model weights here too.
        self.counts = {}

    def serve(self, request, context):
        key = context.affinity_key
        self.counts[key] = self.counts.get(key, 0) + 1
        return context.result({"count": self.counts[key]})

    def export_state(self, context: StateContext) -> dict:
        # Export just this partition, preserving other sessions during handoff.
        return {"count": self.counts.get(context.affinity_key, 0)}

    def import_state(self, state: dict, context: StateContext):
        # Validate first, then replace this partition in one assignment.
        count = state["count"]
        if type(count) is not int or count < 0:
            raise ValueError("invalid counter snapshot")
        self.counts[context.affinity_key] = count
```

The request context exposes `affinity_key`, `replica_id`, request identity, cancellation, and result construction. State hooks receive immutable `StateContext` fields: `affinity_key`, `version`, `epoch`, `state_format`, `request_id`, `replica_id`, and `update_id`. Delta export receives the completed request ID; delta merging receives its update ID. Those fields may be empty for other state commands. Hooks run synchronously between requests on the Worker owner thread and export JSON objects. Load weights through resources and recreate device handles on the target.

The task opts into replication and uses stable keys:

```json
{
  "id": "parallel_sessions",
  "graph_version": 2,
  "services": {
    "counter": {
      "primitive": "R2R.Example.SessionCounter__acme@1.0.0",
      "scheduling": {"enabled": true}
    }
  },
  "steps": [
    {"step_id": "a1", "service": "counter", "affinity_key": "arm-a", "request": {}},
    {"step_id": "b1", "service": "counter", "affinity_key": "arm-b", "request": {}},
    {"step_id": "a2", "service": "counter", "affinity_key": "arm-a", "request": {}, "depends_on": ["a1"]}
  ]
}
```

`a1` and `b1` can run concurrently, each returning `count: 1`; `a2` runs after `a1` and returns `count: 2`. Short calls may finish on the original instance before another replica becomes READY. Calls for a key preserve admission order, while unrelated keys can pass a waiting partition and use other idle instances.

After a successful request the coordinator exports the key's next snapshot, records its increasing version, and transfers it to other ready members. Migration blocks admission for that key, imports the confirmed snapshot on the target, waits for acknowledgement, and then changes ownership and route `epoch`. A rejected import preserves the original route and isolates the uncertain target. If an idle owner is lost, a subsequent call can restore the confirmed snapshot before executing under a new epoch. Calls with uncertain execution or state outcomes retain their original identity for application recovery.

## 6. Mergeable shared state

Use the same service interface and task opt-in, set `routing_mode: pool` and `state_model: mergeable`, and implement `export_delta(context)` and `merge_state(delta, context)` alongside snapshot hooks. The following growing-counter implementation illustrates the required methods. Keep the surrounding declaration from the previous example and add an optional boolean `increment` property to the request schema.

```python
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.counts = {}

    def serve(self, request, context):
        # Each replica increases only its own component.
        if request.get("increment", True):
            key = context.replica_id
            self.counts[key] = self.counts.get(key, 0) + 1
        return context.result({"total": sum(self.counts.values())})

    def export_state(self, context):
        return {"counts": dict(self.counts)}

    def import_state(self, state, context):
        self.counts = dict(state["counts"])

    def export_delta(self, context):
        # Repeating a component is safe; this example supports increments only.
        return {"counts": {context.replica_id: self.counts.get(context.replica_id, 0)}}

    def merge_state(self, delta, context):
        for key, count in delta["counts"].items():
            self.counts[key] = max(self.counts.get(key, 0), count)
```

Before admission the coordinator synchronizes missing deltas to the selected member. After a successful request it exports a delta, assigns an increasing log version, and delivers it to ready members. Workers acknowledge consecutive versions and reuse progress for duplicates; a version gap requires a snapshot. At a boundary without other active writers the coordinator checkpoints the log, allowing new members to import the baseline and catch up.

The consistency model is eventual. Concurrent requests can return different local views, and later calls observe the converged state after synchronization. Test the application's merge under concurrent, repeated, and reordered updates. Applications requiring globally serial transactions can use one logical partition or an existing transactional store.

## 7. Inspection and explicit migration

Run commands inside the installed SDK directory, using your node's management WebSocket port:

```bash
./bin/r2r_cli --url ws://127.0.0.1:9000 scheduler status --json

# Optional: move an acknowledged partition to another idle, ready member.
./bin/r2r_cli --url ws://127.0.0.1:9000 scheduler migrate sess_example counter arm-a replica_example_1 --json
```

`scheduler_status` retains profiles and adds `replica_pools`. Each pool includes member identity, READY/busy/retiring status, execution timing, and synchronization cursor, plus each partition's owner, version, epoch, busy, and faulted fields. `automatic_replication` applies to explicitly enabled services; `replication_scope` identifies that scope. `automatic_handoff` covers recovery between acknowledged requests, and `replica_state_sync` is `partitioned_snapshots_and_mergeable_deltas`. Global RLS profiles still cover finite invocations; resident request timings appear as member `execution_ms`.

External applications send authenticated `scheduler_migrate` commands with `session_id`, `service_id`, `affinity_key`, and `target_replica`. Authentication follows the [public API](api.md). The Python SDK exposes `DaemonClient.scheduler_status()` and `DaemonClient.scheduler_migrate(...)` using the client's existing management connection. Successful migration returns acknowledged owner, version, and epoch; busy partitions and unavailable targets return errors.

## 8. Failure boundaries and remaining integration

The coordinator can save pool, state and routing checkpoints under the configured task journal directory. Stream aggregators also maintain a local frame ledger and wait for an available recovery peer to acknowledge replication. Recovery depends on access to the relevant storage and does not by itself solve network partitions, simultaneous failures, or coordinator takeover on another machine. Publishing a result and committing its ledger entry are not atomic, so applications must handle duplicates. Validate recovery against the deployment and its failure scenarios. A state message is limited to 60,000 bytes; use application resource references for larger caches. A pool supports at most 1,024 keys, 4 MiB of snapshots, 4 MiB of deltas, and 64 waiting requests. Additional instance launches are capped at 128 attempts per pool, preserving diagnostics during persistent startup failure. Members without READY after 60 seconds enter retirement; capacity is released after actual Worker exit.

If execution has occurred but state export, merging, or acknowledgement fails, the runtime isolates the affected instance. An uncertain partition is marked `faulted`, and further calls return an explicit error; application recovery can start a new task session. Device control retains its authorization and stop-confirmation protocols. This service synchronization covers compute state.

Replica launches use STSA to choose a device, request routing selects available instances by estimated completion time (ECT), and a virtual-queue controller uses backlog and cycle targets to adjust continuous Stream pool size. Both modes maintain the configured minimum. Status retains `placement_policy: "stsa"` and exposes `replica_placement_policy: "virtual_queues"` for replica sizing. Network-topology-aware ECT, cross-service priority preemption, starvation queues, and the full resource-constrained pause/resume flow still require integration. `network status`, `status`, and `resource_snapshot` expose actual telemetry; unknown/stale measurements remain null, process CPU uses clock differences, and throughput represents observed goodput.

## 9. Runtime verification

See the [distributed scheduling acceptance report](distributed-stream-acceptance.en.md) for this release’s Stream recovery, scale-in, and heterogeneous-cluster results.

After building the source, run the following selection. `replica_e2e` uses real Daemons and Workers to exercise automatic concurrency, partition migration, merge convergence, and handoff between authenticated nodes. `scheduling_runtime` additionally checks import failure rollback, idle owner recovery, cancellation isolation, and uncertain-state fencing.

```bash
ctest --test-dir build-e2e --output-on-failure \
  -R '^(replica_stage_python_runtime|replica_stage_sdk|replica_stage_e2e|replica_stream_python|replica_e2e|scheduling_runtime|scheduling_e2e|primitive_spec_contract|resident_service_python|invocation_python|invocation_sdk|collaboration_manager|plan_validator)$'
```

Validate real model memory declarations, warmup times, state formats, and application merge rules separately on the intended hardware and workloads.
