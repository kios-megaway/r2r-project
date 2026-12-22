# Data Transport Selection

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/transport-layers.md)

The public task/port contract describes producer, consumer, type, and lifetime. The runtime selects a supported transport according to placement and topology. Same-node single-producer/single-consumer streams can use shared memory; cross-node or fan-out communication uses Zenoh paths.

A transport optimization does not change the declared business type. Validate the actual binary/message representation in each implementation language and preserve result/request identity when several calls share an owner.

Inspect live [stream metadata](stream-communication.md#inspect-the-selected-transport) before diagnosing a performance issue. Measure payload size, production rate, consumer delay, queue behavior, copy count where observable, and CPU/memory on the target machine.

Moving an activation between nodes also changes transport requirements. Keep re-auction and race combinations within the validator's supported semantics and test data continuity and stop confirmation. See [task execution](../tasks/step-graphs.md).
