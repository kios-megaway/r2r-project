# Primitive Development

[Handbook](../README.md) · [简体中文](../../../developer-guide/primitives/README.md)

Primitives expose reusable capabilities through a declared spec. Begin with the [complete examples](../quick-reference.md#4-create-and-test-primitives), then use these references when implementing a device, model, or algorithm.

| Need | Entry |
| --- | --- |
| Choose execute, request, stream, or arbitration | [Scaffolding](scaffolding.md) |
| Understand initialization, request handling, and cleanup | [Lifecycle](primitive-basics.md) |
| Check required fields, port types, and schemas | [Spec reference](primitive-spec.md) |
| Review AI-authored contracts, identities, and continuous inference | [AI primitive authoring](ai-authoring.md) |
| Build a native implementation | [C++ primitives](cpp-primitives.md) |
| Load models and packaged assets | [Resources](resources.md) |
| Test contracts and runtime behavior | [Testing and debugging](testing-and-debugging.md) |
| Emit signals and handle cancellation | [Signals and synchronization](signals-and-sync.md) |
| Use declared application memory | [Memory](memory.md) |

Implement business behavior first, verify it locally, then exercise the same capability inside a real Worker. Retain author/version identity and explicit contracts when packaging it for other developers.
