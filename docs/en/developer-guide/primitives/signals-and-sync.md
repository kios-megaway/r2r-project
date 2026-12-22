# Signals and Cooperative Synchronization

[Handbook](../README.md) · [简体中文](../../../developer-guide/primitives/signals-and-sync.md)

Declare outgoing signals in `emits` and incoming signal names in `waits`. Task signal conditions connect the declared names to upstream steps. A signal is a control event; returning a business field with the same name does not emit it automatically.

Use result references for values, completion dependencies for ordering, and signals for the declared business condition. Keep readiness and termination observations separate from per-request results.

For continuous implementations, bound I/O and check `r2r.is_cancelled()` in the loop. Request handlers check `context.cancelled()`. Release owned resources on every exit path and obtain device stop acknowledgement where physical actions are involved.

Continue with [signal concepts](../signals/signal-overview.md), [dependency patterns](../signals/signal-patterns.md), and [port mapping](../signals/port-mapping.md).
