# Step and Service Lifecycle

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/step-lifecycle.md)

A step progresses from dependency waiting through dispatch, initialization/readiness, business execution, and a terminal result. A service owner has its own resource lifetime; each caller has a separate request/result identity.

Treat readiness, call completion, session completion, and device stop confirmation as separate facts. A model can be ready before any request, and a shared owner can remain available after one caller finishes. Inspect events and runtime structure when diagnosing the boundary.

`setup()/teardown()` manage request-handler/service resources. Worker `init()/cleanup()` belong to the cached instance lifecycle. Keep cleanup tolerant of partial initialization and bound blocking I/O so cancellation can be observed.

See [primitive lifecycle](../primitives/primitive-basics.md), [shared services](../tasks/services.md), and [cancellation confirmation](../tasks/step-graphs.md#runtime-confirmation).
