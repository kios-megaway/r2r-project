# R2R Python SDK

The SDK supplies primitive development interfaces and local management clients. Install it with the Runtime ZIP's `setup.sh`, or install the matching SDK wheel in an existing Python application environment. The wheel requires a compatible running Daemon for management operations.

```python
from r2r import TaskClient, SessionClient, CapabilityClient, ResourceClient, StepClient
```

Use [the complete SDK walkthrough](../developer-guide/quick-reference.md#71-python-sdk-start-wait-and-inspect-results) for connection, authentication, start receipts, event results, and error handling. The current clients use a local Unix socket. The [WebSocket example](../developer-guide/quick-reference.md#73-websocket-browser-and-remote-clients-optional) serves browsers and remote/language-neutral clients.

Develop primitives with `@r2r.primitive` and `R2RPrimitiveBase`. Choose `execute()`, `serve(request, context)`, or `arbitrate(event, context)` and declare the corresponding contract. Local tests use `r2r.testing.invoke` or `PrimitiveTest`; real Worker tests verify deployment and data routing.

SDK source and the runtime's bundled Python implementation must remain synchronized. Match SDK/runtime versions and Python Worker ABI when delivering an application. See [primitive development](../developer-guide/primitives/README.md) and [public API](api.md).
