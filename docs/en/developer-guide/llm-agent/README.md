# External Planning and LLM Integration

[Handbook](../README.md) · [简体中文](../../../developer-guide/llm-agent/README.md)

An external planner discovers capability contracts, constructs a task or request, validates it, and submits it through the public management boundary. Keep model reasoning separate from execution authority and device confirmation.

Use [Harness](../api/harness.md) and capability snapshots for planning context, [task contracts](../tasks/README.md) for orchestration, and [application interfaces](../api/README.md) for submission and observation. Model-generated input must still satisfy the same schemas, scope rules, and device grants as handwritten calls.

The model-arbiter scaffold handles event-driven intent decisions inside a task. Its model endpoint/budget settings belong in the task's named arbiter parameters. The [quick reference](../quick-reference.md#43-arbitration-primitive-select-an-entry-from-an-event) first verifies the same path with deterministic rules.

Persist request/session identities, inspect business results, and reconcile uncertain actions before retrying. Provision model credentials through the deployment environment.
