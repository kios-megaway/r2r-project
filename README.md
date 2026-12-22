# R2R

[English](README.en.md) · [简体中文](README.zh.md)

R2R (Robot-to-Robot) is a distributed task runtime for robotics applications. Primitives implement acquisition, inference, and control. Tasks connect their data and control dependencies. Daemon discovers capabilities and schedules work; Python and Native Workers execute primitives, and nodes communicate through Zenoh.

The current version is **0.8.0**. Original R2R code is licensed under [Apache License 2.0](LICENSE). Dependencies retain their own licenses; see [third-party notices](r2r/THIRD_PARTY_NOTICES.md).

## Start developing

Begin with the [Developer Quick Reference](docs/en/developer-guide/quick-reference.md). It follows one project from Runtime ZIP installation through SDK setup, command-line scaffolding, primitive and task development, external calls, packaging, and reinstallation. It includes executable examples, useful code comments, expected results, and real CLI screenshots.

Use the [English developer handbook](docs/en/developer-guide/README.md) for the complete reading path and topic references. Commands in the quick reference run directly from the extracted package root; management commands use WebSocket.

## Obtain the source

This is the **0.8.0 release candidate source**. Copy the clone URL from the GitHub repository's **Code** menu and set `REPOSITORY_URL` to it before running:

```bash
git clone --branch main "$REPOSITORY_URL" 0.8.0-rc
cd 0.8.0-rc
cat r2r/VERSION
```

The runtime and SDK are regular files under `r2r/`. No submodule setup is needed. This repository starts with a single snapshot; the original Gitee `V0.8.0` line is maintained separately. Pin a commit or tag to reproduce a build. The runtime version remains `0.8.0`.

A checkout does not include a Runtime ZIP or a prebuilt Zenoh library. Start with [building from source](r2r/README.md#build-from-source), [0.8.0 release notes](r2r/docs/developer/changes-0.8.0.en.md), and [replica scheduling](r2r/docs/developer/scheduling-runtime.en.md).

## Repository layout

| Path | Contents |
| --- | --- |
| `r2r/` | Runtime, Python and C++ SDKs, Studio, examples, and runtime tests |
| `config/` | Public workspace configuration templates |
| `docs/en/` | English documentation and developer handbook |
| `docs/developer-guide/` | Chinese developer handbook |
| `scripts/` | Documentation, source-boundary, build, and release checks |
| `tests/` | Workspace regression tests |
| `.local/`, `artifacts/` | Local configurations, build output, and verification records; excluded from releases |

The workspace uses `config/`. Example projects and the independently buildable runtime have their own configuration directories.

## Tasks and services

Use an ordinary primitive for finite work. A primitive implementing `serve()` can be declared as a task service, allowing multiple steps to reuse its owner instance. A composed service exposes a request and result interface backed by several internal steps. Event-driven arbitration selects activities and controls switching and resumption. The handbook explains these structures and their lifecycle boundaries.

## Verify a source change

```bash
python3 scripts/check_public_workspace.py
python3 scripts/check_developer_docs.py
python3 -m unittest discover -s tests -v
python3 r2r/packaging/check_developer_release.py --strict
git diff --check
```

Keep deployment credentials, model weights, device-specific configuration, and runtime output outside the public source set. See [contributing](CONTRIBUTING.en.md) and [security](SECURITY.en.md) for repository policies. Source archives, SDK wheels, and architecture-specific Runtime ZIPs must come from the same pinned commit.
