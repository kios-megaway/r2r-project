# R2R Runtime

[English](QUICK_START.en.md) · [简体中文](QUICK_START.zh.md)

This package contains Daemon, Workers, Python, the SDK, and offline developer documentation. Check `VERSION` for its release, architecture, source commits, and minimum glibc requirement. `ENVIRONMENTS` records the included Python environments.

## First run

Run the following commands from the extracted package root:

```bash
./setup.sh
./run.sh config/quickstart_single.yaml
```

Daemon discovers the package root and supplies Workers with the bundled Python environment. Keep this terminal open. In a second terminal, enter the same package root and run:

```bash
export R2R_LOCAL_TOKEN_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/r2r/token__tmp_r2r_quickstart_sock"
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 status
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 run quickstart_add --wait
# Replace SESSION_ID with the ID returned by run.
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 session SESSION_ID
```

The addition task should complete with `result.sum` equal to `5` or `5.0`. Stop the foreground node with Ctrl+C when finished. Management WebSocket defaults to `127.0.0.1:30928` with token authentication enabled. The token file is owned by the runtime user and refreshed when Daemon restarts.

## Develop an application

Follow the [Developer Quick Reference](docs/en/developer-guide/quick-reference.md) for the full sequence: SDK installation → project creation → execute/request/arbitration primitives → task graphs and services → CLI/SDK/WebSocket calls → packaging → reinstallation. It includes code comments, expected results, and command-line screenshots.

Use the [English handbook](docs/en/developer-guide/README.md) for topic references. CLI interface language follows `--locale`, `R2R_LANG`, then the system locale. `--lang python|cpp` selects the primitive implementation language.

## Package layout

| Path | Contents |
| --- | --- |
| `bin/`, `lib/` | Daemon, CLI, ABI-specific Workers, shared libraries |
| `python/`, `wheels/`, `venv/` | Bundled interpreters, offline dependencies, installed SDK |
| `python_runtime/`, `sdk/` | Python runtime and C++ SDK |
| `config/`, `primitives/`, `examples/` | Node configuration, primitives, and application examples |
| `docs/` | English and Chinese documentation with document hashes |
| `licenses/` | Dependency licenses, notices, and source materials |

Install application-specific dependencies in the selected Worker environment. Provision deployment credentials and device configuration on the target node. Original R2R code is licensed under Apache-2.0; see `LICENSE`, `NOTICE`, and `THIRD_PARTY_NOTICES.md`.

Release changes: [0.8.0 release notes](docs/developer/changes-0.8.0.en.md).
