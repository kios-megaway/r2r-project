# Public API Reference

The [application interface guide](../developer-guide/api/README.md) maps the public clients, authentication, transport, receipts, and error handling. The [Developer Quick Reference](../developer-guide/quick-reference.md#7-call-the-external-interfaces) contains complete runnable Python and raw WebSocket clients.

| Client | Methods used during development |
| --- | --- |
| `TaskClient` | `validate`, `list`, `get`, `load`, `reload`, `register`, `remove`, `run`, `lookup_run` |
| `CapabilityClient` | `primitives`, `describe`, `catalog`, `export`, `lock`, `nodes`, `status` |
| `SessionClient` | `list`, `get`, `events`, `inspect`, `wait`, `watch`, `io`, `send_event`, `cancel` |
| `StepClient` | `get`, `children`, `configure`, `restart`, `wait`, `bind_resource` |
| `ResourceClient` | `import_package`, `list`, `get` |

Additional session interfaces cover conversations, arbitration descriptions, trace/snapshot data, capture, logs, debugging, and device reconciliation. Inspect the public signatures in the installed `r2r.management` module for parameter defaults. All clients share `DaemonClient`'s connection/authentication boundary and expose failures through `DaemonError`.

A task ID selects a definition. A session ID selects one execution. A run request ID deduplicates a task start. Protocol request IDs correlate messages. Activities, service calls, and device activations retain their own execution identities.

Runtime control mutations are single attempts rather than hidden replays. Retain receipts and query existing execution after a timeout. Use expected revisions for concurrent definition/instance changes and inspect stop confirmation for physical work.
