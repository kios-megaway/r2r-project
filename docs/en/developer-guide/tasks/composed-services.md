# Composed Services

[Handbook](../README.md) · [简体中文](../../../developer-guide/tasks/composed-services.md)

A composed service exposes one public request/result contract while implementing the call with several internal steps. It lets callers reuse a business flow without depending on internal step names.

```text
Outer invoke(request.text)
  -> flow public request
       -> clean(request.text) -> clean.result.text
       -> finish(clean.result.text) -> finish.result.text
  <- flow public result.text
```

Inside the service, `${request.text}` reads the current call's public input. `${steps.clean.result.text}` transfers an internal result. The service's `result` mapping selects the response exposed to the caller. Outer callers read their own invocation step's result.

Use the scaffold's `--template composed-service`, `--composed-service`, `--request-schema`, and `--result` options to declare these boundaries. [Quick reference section 5.4](../quick-reference.md#54-composed-service-wrap-multiple-steps-in-one-call) generates a complete two-step service and runs it in a Worker.

A composed definition organizes orchestration; resource reuse comes from the declared service owners and their lifetimes. Keep shared owners explicit when model initialization or device ownership must span several requests.

Continue with [interfaces](interfaces.md), [shared services](services.md), and [arbitration](arbitration.md).
