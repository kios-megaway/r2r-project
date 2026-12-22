# Data Bindings in Task Configuration

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/task-configuration.md)

A primitive declares a port contract; a task binds that port to a concrete data variable/tunnel. Match output producers and input consumers by declared name and compatible type. Scaffolding provides `--bind-input STEP:PORT=VARIABLE` and `--bind-output STEP:PORT=VARIABLE`.

For small returned values, bind parameters through `${steps.STEP.result.NAME}` instead. That creates a graph-version-2 data dependency and reads a specific completed call's value. Use `depends_on` only for an additional completion ordering requirement.

Shared services retain their own owner instance while each caller receives a separate result. A composed service maps internal data to its public result. Data source declarations can expose event or latest-snapshot input to multiple activities; choose the intended consumption policy explicitly.

Verify the generated task file and task-source registration, validate against current contracts, then inspect the running session's structure and ports. See [transport inspection](stream-communication.md#inspect-the-selected-transport) and the [service result example](../tasks/services.md).
