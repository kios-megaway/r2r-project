# Task Registry and Reload

[Handbook](../README.md) · [简体中文](../../../developer-guide/tasks/registry.md)

The node loads task definitions from `tasks.config_path` or `tasks.config_paths`. Scaffolding writes `<task_id>_tasks.yaml` and registers that source in the project configuration. Application code can also validate and register task plans through `TaskClient`.

| Operation | CLI or SDK |
| --- | --- |
| List definitions | `task list` / `TaskClient.list()` |
| Inspect a definition | `task get ID` / `TaskClient.get(ID)` |
| Load a source | `task load FILE` / `TaskClient.load(source)` |
| Reload configured sources | `task reload` / `TaskClient.reload()` |
| Register a plan | `TaskClient.register(plan)` |
| Remove a definition | `task remove ID` / `TaskClient.remove(ID)` |

Mutations can accept an expected revision to detect concurrent changes. Fetch the current definition/registry state before a revision-sensitive update. A reload changes definitions for new sessions; existing sessions continue with their original definition.

The [quick reference](../quick-reference.md#reload-or-restart-after-changes-as-needed) shows when reload is sufficient and when source/deployment changes require a node restart. See [step graphs](step-graphs.md) before changing dependencies.
