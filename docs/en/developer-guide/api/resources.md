# Resource Package Management

[Handbook](../README.md) · [简体中文](../../../developer-guide/api/resources.md)

`ResourceClient.import_package(source)` imports a resource package; `list()` and `get(package_id)` inspect registered packages. A package identity and content digest describe files; loaded Python/C++ objects remain owned by the primitive's resource manager in the executing Worker.

Bind a resource to an instance configuration field with `StepClient.bind_resource()` and the expected instance revision. Observe the resulting configuration/restart operation before assuming that the running model has changed. Keep the previous package and configuration available for a deliberate rollback.

Use [primitive resource development](../primitives/resources.md) to define descriptors, loaders, and leases. The [delivery workflow](../deployment.md) explains target dependencies and acceptance checks.
