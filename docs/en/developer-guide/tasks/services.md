# Shared Request Services

[Handbook](../README.md) · [简体中文](../../../developer-guide/tasks/services.md)

Declare an owner under `task.services` and invoke it from steps through `service` and `request`. The primitive implements `serve(request, context)` and declares its per-call request and named results.

```yaml
services:
  normalizer:
    primitive: R2R.Acme.Normalize__acme
steps:
  - step_id: first
    service: normalizer
    request:
      text: "  hello R2R  "
  - step_id: second
    service: normalizer
    request:
      # Reuse the owner but consume this specific upstream call's result.
      text: ${steps.first.result.text}
```

The owner initializes once for its session/scope and handles requests through the same lifecycle. The runtime correlates each request and routes its result to that calling step. Read the caller's `steps.STEP.result`, rather than treating the service owner as one global last-result slot.

Messages from shared services should carry the current context session, request, and invocation identities plus a per-request sequence, allowing consumers to correlate steps and rounds. Plain handler dictionaries are successful business data; use `context.result(success=False, ...)` for failed requests and explicit task branches for business classifications. See [AI primitive authoring](../primitives/ai-authoring.md) for examples and boundaries.

Repeated calls within a session reuse resources. Separate sessions own separate instances. For a physical device shared across tasks, coordinate through device grants/locks and inspect stop confirmation. Do not infer device exclusivity from Python instance reuse.

The [runnable example](../quick-reference.md#53-shared-service-reuse-one-owner-instance) generates this structure and verifies both responses. Continue with [composed services](composed-services.md) when one request needs several internal steps.
