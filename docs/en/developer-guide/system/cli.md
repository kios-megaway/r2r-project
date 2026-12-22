# CLI Reference

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/cli.md)

Run `./bin/r2r_cli` from the extracted package root. Use explicit WebSocket URLs for management calls and `--config` for local scaffold/configuration commands. Choose interface language through [--locale](cli-internationalization.md); `--lang python|cpp` selects generated source language. See [replica stage scaffolding](../primitives/scaffolding.md#replica-stage-scaffolding) for `new primitive --kind replica-stage` and `new task --service-scheduling`.

```bash
./bin/r2r_cli --locale en help
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 status
./bin/r2r_cli --locale en new primitive --help
./bin/r2r_cli --locale en new task --help
```

## Management commands

| Intent | Command after the connection options |
| --- | --- |
| Node status | `status` |
| Capability discovery | `list primitives`, `describe ID` |
| Task definitions | `task list`, `task get ID`, `task load FILE`, `task reload` |
| Start a finite task | `run ID --wait` |
| Session list/results | `list sessions`, `session SESSION_ID` |
| Events and runtime structure | `session SESSION_ID events 0 100`, `session SESSION_ID inspect` |
| Cancellation | `cancel SESSION_ID` |
| Resource monitoring | `top --once` or `htop` |
| Structured output | Add `--json` |

Set the target node's token file before explicit URL calls, as shown in the [quick reference](../quick-reference.md#management-listener-and-credentials). Diagnostics go to stderr so JSON on stdout remains machine-readable.

## Local development commands

`project create` creates configuration and manifests. `new primitive` generates source and registers capabilities; `new task` registers task sources. `doctor` checks deployment configuration. `lint --contracts FILE` validates against an exported contract snapshot. `pack` and `install` distribute primitives; `project export/import` moves a complete project and dependency declarations.

See [the scaffold option tables](../quick-reference.md#8-scaffolding-options-and-generated-files) and [pack/reinstall walkthrough](../quick-reference.md#9-package-and-reinstall-the-application). Run without a command for the interactive shell, where the same command parser is used.
