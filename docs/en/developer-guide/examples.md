# Example Reading Path

[Handbook](README.md) · [简体中文](../../developer-guide/examples.md)

Start with the self-contained [textlab quick reference](quick-reference.md). It contains an execute primitive, request handler, rule arbiter, ordinary graph, shared service, composed service, and external-event task. All examples share one project and expected results.

After that, choose a source example according to the feature being integrated:

| Goal | Source area | Read first |
| --- | --- | --- |
| A distributable primitive module | `r2r/examples/single_file_primitive/` | [Primitive contracts](primitives/primitive-spec.md) |
| Service/result routing | `r2r/examples/comprehensive_reception/` | [Shared services](tasks/services.md) |
| Contract-driven model arbitration | `r2r/examples/schema_driven_arbitration/` | [Arbitration](tasks/arbitration.md) |
| Multi-model/device integration | `r2r/examples/multi_algorithm_inference/` | [Environments](system/environments.md) and [data](data-communication/README.md) |

Example README files describe their own dependency/device requirements and may be Chinese. Use the English handbook for the maintained development sequence and inspect each example's configuration before starting it. Replace device IDs, model paths, endpoints, and credentials with deployment values.

Verify the selected example's local tests, real Worker execution, cancellation, and resource cleanup before using its structure in an application. See [delivery acceptance](deployment.md).
