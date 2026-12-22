# Data Ports and Signal Mapping

[Handbook](../README.md) · [简体中文](../../../developer-guide/signals/port-mapping.md)

Data ports and signals are distinct declarations. Ports carry typed messages/Blobs; signals communicate conditions. The task maps each declared interface to its producer/consumer or upstream event.

Scaffold `--bind-input/--bind-output` options connect data ports. Task `waits` connects signal conditions. Match names exactly, validate the generated configuration against current specs, and inspect the running session topology.

See [typed ports](../data-communication/port-types.md), [task bindings](../data-communication/task-configuration.md), and [signal patterns](signal-patterns.md).
