# Core Concepts

[Handbook](README.md) · [简体中文](../../developer-guide/concepts.md)

A primitive implements one capability; a task defines how capabilities cooperate. Starting a task creates a session whose events, results, and stop state can be inspected independently of later executions.

| Object | Purpose | Identity |
| --- | --- | --- |
| Primitive | Reusable computation, device operation, request handler, or arbiter | Full capability ID and version |
| Task | Definition of public input, steps, services, and arbitration | Registered task ID |
| Step | One action, service request, or nested graph invocation | `step_id` within its scope |
| Service owner | Instance reused by calls in one task session and scope | Service ID under `services` |
| Session | One execution of a task definition | Returned `session_id` |
| Activity | One activation of an arbitration intent | Runtime-generated activity identity |

A task reload affects later sessions. A running session keeps the definition with which it started. Shared service owners are scoped to a session; separate sessions create separate owners.

## Execution and data flow

```text
Task definition -> start -> Session
  action step  -> primitive execute()/serve() -> named result
  service call -> declared owner.serve()       -> this call's result
  nested graph -> internal steps              -> mapped public result
```

Use `${steps.clean.result.text}` to pass a small named result to another step. In graph version 2, the reference creates a data dependency. Use `depends_on` for ordering alone and `waits` for declared signal conditions. Use typed `inputs/outputs` for Stream or Blob data such as camera frames.

A returned field called `ready` and an emitted signal called `ready` serve different contracts. Reading `steps.ask.result.ready` reads data; waiting for `ask.ready` waits for a signal actually emitted by the primitive or framework.

## Static and dynamic input

Task input carries values known when execution starts. External events and data sources carry input received while a session runs. An arbiter interprets an event and returns a decision; the scheduler applies the declared intent and lifecycle rules. Internal task graphs still define the data and control dependencies within each activity.

Daemon discovers and schedules capabilities. Python and Native Workers execute them. Deployment requirements, roles, robot compatibility, device grants, Python environments, and CPU allocation determine where and how an activation runs.

Continue with the [complete development workflow](development-workflow.md), then [task graphs](tasks/step-graphs.md) and [data communication](data-communication/README.md).
