# Managed Instance Configuration

[Handbook](../README.md) · [简体中文](../../../developer-guide/api/instances.md)

Use `StepClient(session_id, step_id, ...)` to inspect and manage a configurable instance. `get()` returns current state; `children()` inspects nested instances. `configure(config, expected=...)` stages a change, `restart(expected=...)` applies a safe restart, and `wait(operation_id)` observes the operation.

The expected revision guards against a stale update. Read state before mutation and retain the operation identity returned by a change. A configuration acknowledgement differs from the instance having restarted successfully; observe operation completion and readiness before submitting new business work.

Resource binding is explicit through `bind_resource(field, package_id, expected=...)`. The target field and resource compatibility follow the primitive's configuration contract. Keep request data in the per-call request rather than staging it as persistent instance configuration.

For the simple tutorial, restart Daemon after editing primitive source. Use managed instance operations when the application intentionally exposes live configuration and safe restart semantics. See [primitive lifecycle](../primitives/primitive-basics.md) and [resource management](resources.md).
