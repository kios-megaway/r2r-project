# R2R 0.8.0

Version 0.8.0 extends the 0.7.5 task, resident-service, and Stream interfaces with declared compute scheduling and replica pools. Device I/O can remain fixed while eligible compute services migrate or scale across heterogeneous nodes. Primitives continue to use `execute()`, `serve()`, and the existing Stream APIs.

## Scheduling and replicas

Primitive capability declarations and explicit task opt-in enable replica pools. The runtime uses STSA for device placement, estimated completion time for request routing, and backlog/cycle targets with virtual queues for continuous Stream pool sizing. Partitioned state uses acknowledged snapshot handoff; mergeable state uses delta synchronization. See the [scheduling runtime guide](scheduling-runtime.en.md) for eligibility and state hooks.

Stream processing supports one-to-one, explicit skip, and one-to-many contracts. Internal source identities and sequence numbers let the aggregator preserve output order. Compute routing changes keep existing business channels while older in-flight frames finish under their original generations. Low-load scale-in commits a draining topology and waits for acknowledgement before stopping a redundant member, preserving configured minimums and protected roles.

Automatic scheduling is configured uniformly with `scheduling: {enabled: true}` and supports both whole-primitive replicas and a declared partial compute stage. The runtime discovers that stage from the primitive contract, so Task authors do not need to know internal method names. Candidate devices must have the compatible full primitive package and its weights, configuration, and runtime libraries installed. Primitive authors declare concurrency-safety requirements for the complete instance through `scheduling.replica_safe`, the Stream contract, and the service interface.

## Recovery boundaries

Aggregators maintain a local SQLite frame ledger and replicate it to an acknowledged recovery peer. Initial snapshots use bounded chunks; incremental replication uses a bounded acknowledgement window. Stable peer identities preserve synchronization progress across compute routing changes. `retry_safe` explicitly declares that repeated execution and external effects are safe. Uncertain outcomes produce explicit faults, and coordinator restart marks interrupted sessions as failed for application reconciliation before resubmission.

Output publication and ledger commits are not atomic, so applications must handle duplicates. This version does not provide cross-machine coordinator HA, consensus ownership during network partitions, or end-to-end exactly-once delivery. See the [acceptance report](distributed-stream-acceptance.en.md) for measured results and remaining tests.

## Distribution

Separate Linux x86_64 and aarch64 Runtime ZIPs contain Python 3.9–3.12 interpreters, standard libraries, matching Workers, and offline environment setup dependencies. Python 3.10 is the default. Each package includes English and Chinese documentation. Its `VERSION` records architecture, source identity, and the measured minimum glibc symbol requirement. Follow the packaged `QUICK_START.md` for installation and consult the [platform contract](platform-support.md) for deployment boundaries.

## Authoring and integration

The primitive menuconfig adds a `replica-stage` template, scheduling contract editing, and preservation of scheduling metadata during spec edits. Shared-service task generation retains port bindings and exposes service scheduling. Public Python management clients accept a WebSocket `url` with optional dependencies while keeping single-attempt operations and structured errors. See the [reentrant segmentation example](../../examples/reentrant_segmentation/README.en.md).
