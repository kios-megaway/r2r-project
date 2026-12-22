# Harness Contracts and Execution Evidence

[Handbook](../README.md) · [简体中文](../../../developer-guide/api/harness.md)

Harness exposes capability contracts and execution evidence for applications that plan or inspect work. CLI entries `harness capabilities` and `harness trace` query the same management boundary used by the SDK and external clients.

Inspect available capabilities before generating a task, validate the resulting plan, and preserve capability identity/version selections. A contract snapshot supports offline validation but does not replace final validation against the actual execution node.

Trace and session events record runtime observations. Read them with cursors, preserve event identities across reconnects, and distinguish a missing observation from a confirmed failure. Continuous and device workloads also require readiness and stop-confirmation evidence.

See [application interfaces](README.md), [task registry](../tasks/registry.md), and [external planning](../llm-agent/README.md).
