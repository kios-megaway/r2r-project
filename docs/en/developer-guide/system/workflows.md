# Managed Workflow Integration

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/workflows.md)

Managed workflows provide a deployment and invocation boundary for managed actions. The CLI `new managed-action` template generates a runnable Python action and example Workflow deployment files. This interface has its own service/receipt contract alongside task primitives.

Deployment declares devices, resource aliases, and resource descriptors; bindings select capability resource versions and fingerprints. `execute/query/cancel` preserve the same invocation identity and return standard receipts. Pass device action identity to the driver, validate authority before commands, and return stopped confirmation only after controller acknowledgement.

The generated deployment loads the action through its managed Worker. Follow its README and the [Workflow protocol reference](../../../../r2r/workflow/SERVICE.md) for exact fields and limits; that detailed source reference is currently Chinese. Keep this registration separate from the ordinary task primitive scan directory.

For task primitives and composed services, use [task orchestration](../tasks/README.md). For the external client boundary, use [application interfaces](../api/README.md).
