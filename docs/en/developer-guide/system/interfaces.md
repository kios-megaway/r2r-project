# Interface Map

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/interfaces.md)

| Boundary | Public interface | Intended caller |
| --- | --- | --- |
| Primitive implementation | Python base classes/decorator or C++ primitive SDK | Capability developers |
| Orchestration | Task YAML and task registry | Application/task developers |
| Local management | Python management clients over Unix socket | Local Python applications |
| Management WebSocket | JSON request/response envelope | CLI, browsers, remote/language-neutral clients |
| Continuous data | Typed Stream ports | Producers and consumers |
| Finite binary data | Blob/RPC ports | Finite payload exchange |
| Managed workflows | Workflow/service deployment contracts | Managed-action integrations |

Start with [application interfaces](../api/README.md), select data mechanisms through [data communication](../data-communication/README.md), and consult [workflows](workflows.md) for that separate integration boundary. The [quick reference](../quick-reference.md) supplies complete CLI, SDK, and raw WebSocket examples.

Automatic acquisition is configured under `extensions.primitive_distribution` with `enabled` (default `false`), `max_bytes` (67108864), `max_files` (1024), and `max_peers` (3). See [primitive distribution](primitive-distribution.md) for activation, limits, and compatibility checks.
