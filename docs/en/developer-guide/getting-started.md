# Getting Started

[Handbook](README.md) · [简体中文](../../developer-guide/getting-started.md)

Use the [Developer Quick Reference](quick-reference.md#1-install-the-runtime-and-sdk) for installation commands and a complete runnable project. Its first two chapters install a Runtime ZIP and SDK, start `quickstart_add`, and inspect a session over WebSocket.

Keep terminal A in the extracted package root and run:

```bash
./setup.sh
./run.sh config/quickstart_single.yaml
```

In terminal B, enter the same package root and select the node credentials:

```bash
export R2R_LOCAL_TOKEN_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/r2r/token__tmp_r2r_quickstart_sock"
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 status
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 task list
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 run quickstart_add --wait
```

Expect `COMPLETED` and an addition result of `5` or `5.0`. Retain the returned session ID for inspection. Stop the node with Ctrl+C before starting another tutorial node on the same ports.

Next read [core concepts](concepts.md), then create the [textlab project](quick-reference.md#3-scaffold-a-project) in the interactive project menu (`project create` / `project edit`). Optional checks are labeled in the full guide.

To create your own project, run the following commands from the package root, completing and saving the creation menu before opening the editor:

```bash
./bin/r2r_cli --locale en project create projects/textlab
./bin/r2r_cli --locale en project edit projects/textlab
```

Use ↑/↓ to select fields, Enter to edit, and the footer to return from submenus. Press s in the project menu to save. Create source under Capabilities and primitives, implement and test it, then add task steps under Tasks. Chapters 3–5 of the [Developer Quick Reference](quick-reference.md#3-scaffold-a-project) provide the field values and terminal screenshots; standalone generation commands are an optional reference in chapter 8.
