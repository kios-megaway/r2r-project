# Task Step Graphs

[Handbook](../README.md) · [简体中文](../../../developer-guide/tasks/step-graphs.md)

Graph version 2 uses explicit data and control dependencies. Result references establish data edges, so independent steps may run concurrently. Use stable step IDs when applications read results by name.

```yaml
tasks:
  - id: normalize_once
    graph_version: 2
    steps:
      - step_id: clean
        action: R2R.Acme.Normalize__acme
        params:
          text: "  hello R2R  "
      - step_id: count
        action: R2R.Acme.Count__acme
        params:
          # The reference waits for clean and supplies its named text result.
          text: ${steps.clean.result.text}
```

`clean` returns `{"text":"hello R2R"}` and `count` returns `{"count":9}`. The reference transfers data inside R2R. An explicit `depends_on` supplies ordering where no value is consumed; `waits` expresses declared signal conditions. Typed port bindings carry continuous or Blob payloads.

The complete [task creation example](../quick-reference.md#52-step-graph-normalize-text-before-counting) registers this file through `new task --from FILE`. Role expansion can change concrete step IDs, so inspect the generated graph when using `--step ID:ACTION:ROLE`.

Use `validate --strict --review` for new tasks to check complete contracts and inspect the execution preview. See [AI authoring and human review](ai-authoring.md). YAML preserves quoted strings and rejects duplicate keys; validation reports unknown fields, unknown roles, and known result-reference conflicts before execution.

## Runtime confirmation

Command acceptance, step completion, session completion, and confirmed device stopping are distinct observations. A cancellation closes further dispatch and propagates to active work. Continue inspecting `stop_confirmation`: `PENDING` awaits evidence, `CONFIRMED` has receipts, and `UNKNOWN` requires reconciliation with the execution identity and controller.

Finite `race` members form a group whose winner is published after losing activations have confirmed termination. `re_auction` chooses an execution node before the action starts and requires revocation evidence from any previous registration before transfer. Keep advanced combinations within the runtime validator's supported rules.

For continuous work, use [services](services.md) or [arbitration](arbitration.md). For nested boundaries, use [task interfaces](interfaces.md).
