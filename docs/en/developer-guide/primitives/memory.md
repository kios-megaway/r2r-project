# Primitive Memory

[Handbook](../README.md) · [简体中文](../../../developer-guide/primitives/memory.md)

Memory provides an application state boundary separate from a step's transient result or a model's Python instance fields. Use the declared memory interfaces when information must be read or written across business calls; select scope and access rules according to the application contract.

A result reference transfers a value between steps in one graph. A service instance holds its own loaded resources and per-instance state. Neither implies a general persistent business database or cross-restart recovery contract.

Inspect the current memory capabilities through the management interface and use the primitive/SDK declarations as the authority for supported operations. Preserve ownership, concurrency, and error handling when integrating a store. Test absent keys, concurrent updates, scope boundaries, and restart behavior explicitly.

See [application interfaces](../api/README.md), [primitive lifecycle](primitive-basics.md), and [data mechanism selection](../data-communication/overview.md).
