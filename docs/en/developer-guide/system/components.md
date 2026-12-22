# Runtime Components

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/components.md)

Daemon owns node discovery, capability catalogues, task registration, orchestration, and management interfaces. Workers execute capability implementations. Python Workers are matched to their interpreter ABI; Native Workers load C++ SDK packages.

Zenoh carries node communication and supported inter-node data paths. Management clients inspect/control the runtime through the management protocol. Studio is an optional editor/inspector built on those public boundaries; applications can use CLI and SDK directly.

Capability contracts connect these components: discovery exposes the spec, task validation checks calls, dispatch selects eligible nodes and environments, and session events record execution results. Follow [execution flow](execution-flow.md) for the sequence and [configuration](configuration-model.md) for deployment boundaries.
