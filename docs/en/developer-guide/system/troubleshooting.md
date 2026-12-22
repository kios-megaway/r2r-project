# Troubleshooting

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/troubleshooting.md)

Start with the failing boundary: installation, management connection, capability discovery, task validation, execution, or business result. Retain the package version, startup command, node configuration, and returned session ID.

| Symptom | Inspect next |
| --- | --- |
| Executable/library load failure | Architecture, minimum glibc, selected C++ runtime, package integrity |
| Python import failure | Worker ABI, selected interpreter, SDK path, target environment dependencies |
| Connection refused | Daemon process, explicit WebSocket URL, management listener/port |
| `UNAUTHORIZED` | Runtime user, target token file, explicit credentials, token rotation |
| Capability missing | Full ID/author/version, manifest entry, discovery directory, module/package shape |
| Task validation failure | Current spec, request types, references/scopes, contract snapshot revision |
| Step failure | Session events, step error code, business message, Worker logs |
| Continuous task remains running | Readiness and activity results; cancel after business completion |
| Cancellation unresolved | `stop_confirmation`, original activation identity, controller acknowledgement |

Use the [common command table](../quick-reference.md#10-common-commands-and-troubleshooting) to inspect status, definitions, sessions, events, and runtime structure. `doctor` checks configuration; exported contracts let `lint` check task interfaces offline.

After a task edit, reload and start a new session. After primitive source or deployment edits, restart the node in the tutorial. A transport timeout leaves execution state uncertain; query the existing session/start receipt before submitting another hardware action.
