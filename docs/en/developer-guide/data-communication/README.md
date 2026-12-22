# Data Communication

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/README.md)

Choose the mechanism from the business data lifetime and access pattern, then declare compatible producer/consumer contracts.

| Need | Mechanism | Next reference |
| --- | --- | --- |
| Small finite output | Named step/service result | [Overview](overview.md) |
| Continuous ordered messages | Stream ports | [Stream communication](stream-communication.md) |
| Finite binary payload | Blob/RPC ports | [Blob transfer](blob-transfer.md) |
| Shared event or snapshot input | Declared data source | [Task configuration](task-configuration.md) |
| Notification or condition | Signals | [Signal overview](../signals/signal-overview.md) |
| External application input | Task interaction endpoint | [External input](../tasks/interaction-endpoint.md) |

Read [port types](port-types.md), implement [primitive I/O](primitive-guide.md), bind it in [task configuration](task-configuration.md), and then inspect the selected [transport](transport-layers.md). Use [large-data transfer](large-data-transfer.md), [Pub/Sub](pubsub.md), or [ROS 2 integration](ros2-bridge.md) when needed.

The [stream example](examples/simple-stream.md) provides a development sequence. The format references collect [content formats](data-content-formats.md), [format analysis](data-format-analysis.md), [support status](data-format-implementation-status.md), [testing](data-format-testing-guide.md), and [primitive format usage](using-data-formats-in-primitives.md).
