# Application Interfaces

[Handbook](../README.md) · [简体中文](../../../developer-guide/api/README.md)

The public Python management clients are exported from `r2r`. They use the node's local Unix socket. CLI management commands use WebSocket in this handbook; browsers and remote applications can send the management JSON envelope directly over WebSocket.

| Client | Responsibility |
| --- | --- |
| `TaskClient` | Validate, register, load, reload, start, and remove tasks |
| `CapabilityClient` | Discover/describe capabilities and export contract snapshots |
| `SessionClient` | Inspect sessions, events, I/O, activities, cancellation, and debug state |
| `StepClient` | Inspect/configure/restart a managed instance with revisions |
| `ResourceClient` | Import/list/inspect resource packages |

## Start and observe

The [Python SDK example](../quick-reference.md#71-python-sdk-start-wait-and-inspect-results) is the complete executable reference: create clients, run a finite task, retain its session ID, wait for completion, read step events, and assert the named results. The [event example](../quick-reference.md#72-external-events-trigger-arbitration-and-a-shared-service) adds endpoint readiness and activity completion.

A command receipt confirms acceptance. Check session `summary.status` and the business result separately. After a client wait timeout, retain the session ID and continue inspection rather than blindly starting another action. `DaemonError` exposes protocol error information, including code, details, and retryability.

Use `run_request_id` to deduplicate a business task start and `lookup_run()` to recover its receipt. A transport `request_id` correlates one protocol exchange; a `session_id` identifies execution. Keep these identities distinct in application storage.

## Authentication and WebSocket

Credentials are selected from explicit client input, `R2R_LOCAL_TOKEN`, `R2R_LOCAL_TOKEN_FILE`, then a same-user token file inferred from the local socket. The explicit CLI WebSocket URL uses supplied credentials rather than inferring an unrelated socket token. Token files are refreshed after Daemon restart.

The [WebSocket example](../quick-reference.md#73-websocket-browser-and-remote-clients-optional) connects using subprotocol `r2r-protocol`, sends schema `r2r.api.request.v1`, puts the token in `params.__token`, and matches responses by `request_id`. Progress frames use `is_final: false`; keep reading until the corresponding final response.

Continue with [instance management](instances.md), [resources](resources.md), and [Harness](harness.md).
