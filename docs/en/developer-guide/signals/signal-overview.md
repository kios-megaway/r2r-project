# Signal Concepts

[Handbook](../README.md) · [简体中文](../../../developer-guide/signals/signal-overview.md)

Signals express declared control conditions between steps. A primitive lists incoming names in `waits` and outgoing names in `emits`; task bindings connect them to upstream events.

Use a result reference to transfer data and `depends_on` to wait for completion. A field in a returned dictionary is business data, even if its name matches a signal. Wait only for signals that the producer or framework actually emits.

Start with [primitive synchronization](../primitives/signals-and-sync.md), then [dependency patterns](signal-patterns.md) and [port mapping](port-mapping.md).
