# Configuration Model

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/configuration-model.md)

Keep deployment, capability declarations, and business orchestration in separate files with explicit references.

| Material | Responsibility |
| --- | --- |
| `project.yaml` | Project identity and generated layout metadata |
| `config/node.yaml` | Network, discovery paths, task sources, Worker environments, security |
| `config/manifest.yaml` | Node identity, robot descriptor, capabilities, groups |
| `config/*_tasks.yaml` | Task interfaces, steps, services, data sources, arbitration |
| Primitive spec | Argument/port/signal/request/result contracts |

Relative node paths resolve from the node configuration's directory. The scaffold writes paths and updates manifest capabilities and `tasks.config_paths`. Preserve that registration when moving files.

`network.interface_ip` selects Zenoh communication; the management listener is `network.visualization.host/port`. Its defaults are loopback and port 30928 with `security.local_auth: true`. Multiple local nodes need distinct communication endpoints, management ports, and socket identities.

Task requirements and roles constrain placement. Robot descriptors and primitive compatibility declarations must agree with the actual deployment. Device names and grants describe business access to hardware rather than only a Python object name.

Use `doctor --config` before a deployment change, `lint` with current contracts for task changes, and a new session for runtime acceptance. Continue with [environments](environments.md) and [security/grouping](security-and-grouping.md).
