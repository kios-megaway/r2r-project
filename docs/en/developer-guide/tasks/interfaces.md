# Task and Subflow Interfaces

[Handbook](../README.md) · [简体中文](../../../developer-guide/tasks/interfaces.md)

A nested flow exposes public input and result declarations so its caller can remain independent of internal steps. Ordinary nested graphs use their context boundary; composed services receive a public request. `request_schema`, `result_channels`, and the `result` mapping define the external contract.

Resolve internal data with scoped `${steps...}` references. Expose the chosen value through the public result mapping and let the caller read its invocation result. Avoid referring across private internal step scopes from application code.

An arbitration activity uses the same graph boundary but has a runtime-generated activation identity. Applications locate business completion through activity metadata and events rather than assuming an intent ID is a fixed runtime step ID.

Use [composed services](composed-services.md) for reusable request/result flows, [step graphs](step-graphs.md) for internal dependencies, and the [quick reference](../quick-reference.md#55-arbitration-task-accept-external-text-and-invoke-a-service) for a complete intent/service example.
