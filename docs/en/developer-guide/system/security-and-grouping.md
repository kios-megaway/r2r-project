# Management Security and Node Grouping

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/security-and-grouping.md)

Management WebSocket defaults to `127.0.0.1:30928`, with `security.local_auth: true`. Daemon creates a random token for its user, stores it in the user's R2R configuration directory, and rotates its contents at restart. Token files have mode `0600`; credential directories have mode `0700`.

Local clients select credentials in this order: explicit token, `R2R_LOCAL_TOKEN`, `R2R_LOCAL_TOKEN_FILE`, then a token file inferred from the local socket. Explicit CLI WebSocket URLs use supplied credentials rather than inferring an unrelated local node. The [quick reference](../quick-reference.md#management-listener-and-credentials) shows the exact tutorial token filenames.

For remote management, choose a listening address explicitly and provision credentials to the client. Across untrusted networks, use an SSH tunnel, VPN, or TLS reverse proxy. Keep real tokens, private keys, and cluster secrets outside public configuration and source archives.

## Cluster identity

Cluster authentication/encryption and management token authentication are separate deployment concerns. Provision a strong shared cluster secret and the intended CA/node roles. Nodes must agree on cluster credentials; restart after changes. Use the CLI `secret`/`key` commands to inspect supported provisioning and rotation operations.

## Groups and placement

Node groups label deployment membership. Task `requirements.group` filters eligible nodes; role and robot compatibility constraints further narrow placement. Use `list nodes --group GROUP` and inspect actual capabilities before relying on a deployment rule.

## Robot models and names

The Manifest records the deployment's robot identity:

```yaml
robot:
  name: alpha       # Optional human-readable node name.
  vendor: Unitree   # Required when a model is declared.
  product: G1       # Optional product within this vendor.
```

A name-only block identifies a node whose model is still unknown. A model can also use `robot: "Unitree/G1"`. A product declaration requires a nonempty vendor; malformed declarations fail project loading. Task `requirements.name` selects a unique node name, while `requirements.uuid` selects a node identity. If both are supplied, they must identify the same node.

Task `requirements.robot` further restricts the primitive's `compatible` list through an intersection. Receivers check their own contract and Manifest during bidding and before execution; automatic installation uses the same model rule. Review `model_binding` and expanded `review.execution_steps` to inspect placement constraints. See [primitive compatibility](../primitives/primitive-spec.md#robot-model-compatibility) for accepted declarations and migration examples.

The Manifest describes operator-provided model metadata. Hardware-facing implementations and drivers perform physical model and peripheral identity checks using their device configuration.

Continue with [configuration](configuration-model.md), [task graphs](../tasks/step-graphs.md), and [troubleshooting](troubleshooting.md).
