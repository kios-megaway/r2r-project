# Task Orchestration

[Handbook](../README.md) · [简体中文](../../../developer-guide/tasks/README.md)

Complete [quick reference chapter 5](../quick-reference.md#5-create-tasks-and-composed-services) to generate and run ordinary tasks, shared services, composed services, and arbitration using the same three primitives.

For AI-authored tasks, follow [AI authoring and human review](ai-authoring.md) to prepare contracts, validate the complete draft, inspect its dependencies, and approve the exact content before execution.


| Structure | Read |
| --- | --- |
| Finite actions and result dependencies | [Step graphs](step-graphs.md) |
| Repeated requests to one owner | [Shared services](services.md) |
| Several internal steps behind one interface | [Composed services](composed-services.md) |
| Public nested-graph input/output | [Task interfaces](interfaces.md) |
| Event-driven intent selection | [Arbitration](arbitration.md) |
| Dialogue and clarification | [Conversational arbitration](conversational-arbitration.md) |
| External event admission and results | [Interaction endpoints](interaction-endpoint.md) |
| Registration, revision, and reload | [Task registry](registry.md) |

A task definition is separate from a session. The same definition can run multiple times with separate session/service identities. Retain the exact IDs returned by management calls for observation and cancellation.
