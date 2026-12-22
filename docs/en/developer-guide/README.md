# R2R Developer Handbook

[English](README.md) · [简体中文](../../developer-guide/README.md)

This handbook is for developers building robotics applications with R2R 0.8.0. Follow the [Developer Quick Reference](quick-reference.md) first: it takes one text-processing project from Runtime ZIP installation through scaffolding, implementation, task execution, application integration, packaging, and reinstallation.

For the first node run, use [Getting Started](getting-started.md). After the tutorial, choose an integration through [Examples](examples.md).

## Development path

| Stage | Read and execute | Check before continuing |
| --- | --- | --- |
| 1. Install | [Installation](system/installation.md), then quick reference chapters 1–2 | SDK imports; the addition task returns 5 |
| 2. Understand execution | [Concepts](concepts.md) | Distinguish a primitive, task definition, step, service owner, activity, and session |
| 3. Implement | [Primitive development](primitives/README.md) and quick reference chapter 4 | Local checks cover execute, request handling, and invalid input |
| 4. Orchestrate | [Task development](tasks/README.md) and quick reference chapter 5 | Step results, shared service calls, and composed service results are correct |
| 5. Integrate | [Data communication](data-communication/README.md) and [application interfaces](api/README.md) | The application submits input and observes results and failure states |
| 6. Deliver | [Testing and deployment](deployment.md) and quick reference chapter 9 | Installed archives produce the same results in a fresh project |

## Topic reference

| Topic | Reference |
| --- | --- |
| Primitive lifecycle, spec, naming, and scaffolding | [Primitives](primitives/README.md) |
| Task graphs, services, and arbitration | [Tasks](tasks/README.md) |
| Results, streams, blobs, signals, and transport | [Data communication](data-communication/README.md) |
| Python SDK and management protocol | [Application interfaces](api/README.md) |
| Node configuration, CLI, and troubleshooting | [Runtime operation](system/README.md) |
| CLI language and source-comment conventions | [Internationalization](system/cli-internationalization.md) |

Run quick-reference commands from the extracted SDK / Runtime package root. Optional checks are marked explicitly. CLI commands use `--url ws://127.0.0.1:30928`; the current Python management SDK uses the node's local Unix socket. Both operate on the same sessions and contracts.

See [runtime scheduling](../../../r2r/docs/developer/scheduling-runtime.en.md) for replica pools and Stream scheduling. The [API reference](../reference/api.md), [SDK overview](../reference/python-sdk.md), [runtime source overview](../reference/runtime.md), [platform contract](../reference/platform-support.md), and [0.8.0 release notes](../../../r2r/docs/developer/changes-0.8.0.en.md) collect release-level interfaces and compatibility details.
