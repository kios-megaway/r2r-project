# Stream Communication

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/stream-communication.md)

Stream ports carry continuous typed messages between primitives. Declare `method: stream` and explicit compatible types on both endpoints, bind them in the task, and keep the producer alive for the consumer's required lifetime.

Use bounded reads/writes and cooperative cancellation. Define queue/backpressure behavior for the workload rather than assuming every consumer can process an unlimited production rate. Test slow consumers, missing input, disconnections, and stopping while I/O is active.

## Inspect the selected transport

Use session inspection and data I/O metadata to confirm the actual stream endpoints and transport. Same-node single-producer/single-consumer workloads can use shared-memory optimization; cross-node or fan-out paths use the supported Zenoh transport. Placement and topology determine which path is available.

Do not reopen a camera inside a downstream validator when an existing camera service already owns the stream. Bind that consumer to the same declared source and verify the stream's message contract.

Continue with [transport layers](transport-layers.md), [task bindings](task-configuration.md), and [a stream development example](examples/simple-stream.md).
