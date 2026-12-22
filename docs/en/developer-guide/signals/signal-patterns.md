# Signal Dependency Patterns

[Handbook](../README.md) · [简体中文](../../../developer-guide/signals/signal-patterns.md)

A single upstream condition waits for one declared event. AND combines conditions that must all be observed; OR permits an alternative. Keep business event lifetime and the task scope explicit so a stale event cannot accidentally satisfy a later activation.

Use result references when the downstream step consumes a returned value. Use completion dependencies for simple sequencing. Reserve signal conditions for actual business/control events rather than duplicating every data dependency.

Inspect task validation and session events when a condition remains pending. Confirm the upstream identity, emitted name, and downstream binding before changing the implementation. See [step graphs](../tasks/step-graphs.md) and [signal concepts](signal-overview.md).
