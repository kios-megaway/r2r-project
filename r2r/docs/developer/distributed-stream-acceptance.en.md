# Distributed scheduling P0/P1 acceptance report

## Scope and behavior

This change follows the committed replica Stream baseline `16dfcba`. P0 covers durable frame ledgers, acknowledged recovery peers, continuity of replication during compute migration, and explicit fault handling. P1 adds automatic scale-in for continuous Streams. The changes leave `scheduler_sim/` untouched.

An aggregator records source epochs, sequence numbers, admitted inputs, terminal results, and publication progress in a local SQLite ledger. When a recovery peer is configured, dispatch and publication wait for the corresponding peer acknowledgement. Initial synchronization uses validated 512 KiB snapshot chunks and an atomic installation. Incremental replication keeps at most `min(8, queue_capacity)` unacknowledged records in flight and retries the outstanding window every 250 ms. Compute routing changes preserve synchronization progress when the aggregator and recovery peer retain their identities.

A lost heartbeat cannot establish that the old aggregator has stopped. The runtime therefore faults the pool, stops publishing topology updates, and lets the Worker topology lease expire before dispatch pauses. Takeover requires confirmed termination and a ready peer that has acknowledged the latest ledger. Coordinator restart checkpoints preserve pool/state diagnostics, but cannot reconstruct pending graph activations or external effects; interrupted sessions are explicitly recorded as `SESSION_FAILED` and require application reconciliation before resubmission. Output publication and ledger commits are not atomic, so applications must handle duplicate outputs.

After low load persists for `idle_timeout_ms`, a continuous Stream pool can shrink toward `min_replicas`. Candidates first enter draining and are excluded from new dispatch. The coordinator stops the Worker only after topology commitment, drain acknowledgement, and completion of in-flight work. Old cycle misses alone do not prevent a fully idle pool from shrinking. Aggregators, fixed compute targets, and members that still own request partitions are protected, so the effective minimum may exceed the configured minimum.

## Automated verification

- `scheduling_runtime`: 25 C++ cases and 213 assertions passed.
- `replica_stream_python`: 45 Python tests passed on both PC and Orange Pi ARM64.
- Stream contract checks: 9 tests passed, validating 705 shared declarations.
- Final runtime selection `replica_e2e|stream_processing_python|replica_stream_python`: 3/3 passed, including real Worker scale-out/scale-in and interrupted-session handling.
- Broader distributed selection `advanced_distributed_e2e|scheduling_runtime|scheduling_e2e|replica_e2e|stream_processing_python|replica_stream_python`: 6/6 passed.
- Full CTest run: 131/132 passed initially. `advanced_distributed_e2e` encountered a node socket/status timeout during startup before the relevant scenario assertions. Its standalone rerun passed all 10 scenarios. The initial startup failure remains part of the record.
- The existing release checker passed with `source_checks_passed: true` and `public_release_ready: true`. These flags describe the checker's scope, not a certification of distributed HA or real-model performance.

After building, run the checks below from the source directory, replacing `build-e2e` with the actual build directory. Distributed tests require local node discovery, loopback connectivity, and communication through test ports.

```bash
ctest --test-dir build-e2e --output-on-failure

# Optional: focus on distributed Stream and replica scheduling regressions.
ctest --test-dir build-e2e --output-on-failure \
  -R '^(advanced_distributed_e2e|scheduling_runtime|scheduling_e2e|replica_e2e|stream_processing_python|replica_stream_python)$'

# Optional: run the Python proxy and ledger tests independently.
python3 r2r_core/tests/test_replica_stream.py
```

## Heterogeneous cluster results

Tests used real Daemons, Workers, management WebSockets, and Stream primitives on an x86_64 PC and an Orange Pi ARM64. Joint and camera sources stayed on the PC. The VLA compute stage used simulated model loading and randomized inference delays with seed `20261209`; ARM delays were twice the PC delays, representing half the inference capacity.

| Scenario | Workload | Observed result |
| --- | --- | --- |
| `execute()`: PC versus PC+ARM | 48 frames per trial | Both trials preserved order with no duplicates. Steady throughput rose from 5.201 to 8.532 frames/s, approximately 1.64×. |
| `serve()`: PC versus PC+ARM | 48 frames per trial, processed through real requests | Both trials passed order and uniqueness checks. Steady throughput rose from 2.966 to 6.266 frames/s, approximately 2.11×. This includes request coordination and communication effects rather than pure inference scaling. |
| PC→ARM→pooled routing | 240 frames | All outputs arrived once and in order. Execution moved through PC-only, ARM-only, and PC+ARM phases while aggregator identity remained unchanged. Batch throughput was approximately 5.399 frames/s. |
| Automatic scale-in | 48-frame burst, idle interval, 8-frame tail | The pool expanded 1→2 and drained before shrinking 2→1. All 56 outputs arrived once and in order, without pool faults. Later demand could expand the pool again. |

These are MOCK workload measurements. They do not predict production VLA performance or performance on other networks. Durable writes and peer replication add storage, network, and dispatch costs that should be measured with the deployment's actual model and image sizes.

## High-backlog regression and remaining boundaries

Earlier 240-frame migration runs stalled. Replication could restart its snapshot across topology changes and continually append unacknowledged incremental traffic. Preserving synchronization progress for stable peer identities and bounding the acknowledgement window resolved the reproduced case; the final 240-frame run passed. Failed runs remain in local test artifacts and are excluded from the release package.

The change does not provide cross-machine coordinator HA, consensus fencing during network partitions, end-to-end exactly-once delivery, or transactional rollback of external effects. Applications must honor `retry_safe` and reconcile faulted sessions. Python/C++ tests cover aggregator recovery and takeover conditions; this acceptance did not inject an aggregator crash on the ARM cluster.

Deployment acceptance still needs power loss, disk corruption, simultaneous node failures, extended partitions, crashes between publication and ledger commit, realistic image loads, and long-running ledger growth/cleanup tests.

## Partial-stage replica acceptance (December 10, 2026)


The Python Runtime and SDK each pass 106 related tests covering declarations and inheritance, failed setup cleanup, configuration restart, multi-input correlation, named outputs, optional and batched results, out-of-order inputs, timeout retries, duplicate and stale-attempt replies, capacity, request cancellation, and iterator reuse. Tests also verify that fully joined frames survive time spent waiting for earlier computation, and that local fallback avoids remote encoding when no remote capacity is available or the queue is full. The complete examples extracted from both language guides run through full-service and stage-only lifecycles within the same test suite.

Three real dual-Daemon/Worker scenarios use two authenticated nodes on the local host: `serve()`, continuous `execute()`, and a remote timeout/retry. Each sends 12 image/depth pairs with out-of-order arrivals and checks original-image/mask association, two named outputs, final frame order, output uniqueness, and execution-node identity. The retry scenario delays the first remote call beyond its 500 ms timeout and confirms repeat execution while the aggregator delivers one final output for that input. Lifecycle traces confirm that the remote instance executes only stage setup and teardown, while the full service lifecycle stays on the aggregator.

C++ regression covers stage contracts, topology commit, service calls remaining on the full-service owner, admission while that owner is busy, and `STAGE_AGGREGATOR_LOST` fencing after owner loss. This stage acceptance ran on local x86_64 nodes. The earlier Orange Pi measurements concern whole-primitive replicas and do not certify stage replicas on ARM64 hardware. Stage methods must tolerate repeat execution; the feature provides neither exactly-once execution nor automatic takeover of retained images and post-processing state.

The final related CTest selection passes 17/17, covering task contracts, plan validation, collaboration, scheduling runtime, resident services, invocation, configuration lifecycle, whole-primitive replicas. All eight shared SDK/Runtime modules match byte for byte, and local link targets in this report and its companion guides exist.

After building the runtime and installing its test dependencies, reproduce the checks from the Runtime source directory:

```bash
PYTHONPATH=r2r_core/python_runtime python3 -m pytest -q \
  r2r_core/tests/test_replica_stage.py \
  r2r_core/tests/test_replica_stage_protocol.py \
  r2r_core/tests/test_replica_stream.py

ctest --test-dir build-e2e --output-on-failure \
```

## Replica scheduling contract

Task-level automatic scheduling is configured with `scheduling: {enabled: true}` and applies to the complete primitive instance. Task definitions do not select internal method names. Candidate devices must have the compatible primitive package and its weights, configuration, and runtime dependencies installed. Orange Pi testing was not run as part of this change.
