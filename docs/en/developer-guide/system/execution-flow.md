# Execution Flow

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/execution-flow.md)

A task start resolves a registered definition, validates public input and capability calls, and creates a session. The scheduler activates steps whose data, completion, and signal dependencies are satisfied. Placement considers capability IDs, deployment requirements, environment compatibility, and device authority.

Workers initialize the selected implementation and execute its entry. Results and lifecycle events return to the session. Named result references release dependent steps; declared data ports carry Stream or Blob payloads. Service calls retain per-request identities while reusing their owner resources.

Session completion depends on the task structure. A finite graph reaches a terminal state after its work finishes; an arbitration session may continue waiting after one business activity completes. Cancellation stops further dispatch and requires observation of active-work termination.

Use [step lifecycle](step-lifecycle.md), [task graphs](../tasks/step-graphs.md), and [session interfaces](../api/README.md) to interpret the evidence.
