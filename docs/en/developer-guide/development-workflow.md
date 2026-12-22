# Application Development Workflow

[Handbook](README.md) · [简体中文](../../developer-guide/development-workflow.md)

The [Developer Quick Reference](quick-reference.md) is the executable version of this workflow. It uses `projects/textlab/` throughout and provides complete code for three primitives, five tasks, local tests, Python clients, and WebSocket calls.

| Stage | Work | Verification |
| --- | --- | --- |
| Create the project | Generate node configuration and a manifest | Paths and task sources are registered |
| Implement primitives | Define execute/request/arbitration contracts and behavior | Local calls and invalid-input checks pass |
| Compose tasks | Declare results, dependencies, service owners, and intent entries | Real Worker results match the examples |
| Integrate applications | Start sessions and submit events through supported interfaces | Inspect business results separately from command acceptance |
| Package | Archive each capability and keep application configuration | Archive validation passes |
| Reinstall | Install into a fresh project directory | Repeat local, SDK, and arbitration checks |

## Keep implementation, orchestration, and deployment distinct

Primitive source defines behavior and contracts. Task YAML defines calls, dependencies, service lifetimes, and public interfaces. Node YAML selects discovery paths, task sources, environments, and network settings. The scaffold registers new capabilities and task files so these layers remain connected.

After a source edit, run local tests and restart the node to load new Workers. After a task edit, reload definitions and start a new session. After changing deployment settings, inspect the configuration with `doctor` and restart the node.

Continue with [primitive development](primitives/README.md), [task orchestration](tasks/README.md), [application interfaces](api/README.md), and [testing and delivery](deployment.md).
