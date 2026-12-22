# Automatic Primitive Distribution

[Runtime operation](README.md) · [简体中文](../../../developer-guide/system/primitive-distribution.md)

A cluster task can obtain a missing primitive while assigning a step. For example, a development node holds an image processing implementation while a camera node already declares the capability and has its device settings and Python environment ready. With distribution enabled, the camera node requests the implementation from another cluster member, validates it locally, bids for the step, and executes the original task.

Distribution transfers primitive code and package resources. The receiver continues to use its own Manifest, device bindings, and runtime environment, so first prepare its [capability configuration](configuration-model.md) and [Python environment](environments.md). The task coordinator also needs to resolve the referenced primitive contracts: compilation and validation continue to use its local catalog.

## Model admission

A hardware primitive declares supported models in `compatible`; the receiver declares its model in Manifest `robot`. Task `requirements.robot` intersects with the primitive contract. Bidding, installation, and execution check this rule against the receiving node, including primitives already installed there. A G1 primitive therefore requires a matching G1 node, and an explicit Go2 task restriction produces a validation conflict. Portable implementations can use `compatible: []`. See [model compatibility](../primitives/primitive-spec.md#robot-model-compatibility) for declarations and review fields.

## Enable distribution

Merge these settings into the configuration of the coordinator, receiver, and source nodes. Distribution is disabled by default and configured when a project loads. After changing distribution settings on a running node, reload its project using the actual WebSocket address:

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 project reload
```

Cluster authentication and network settings are Daemon startup configuration. Restart the node after first enabling or changing those settings.

```yaml
extensions:
  python_primitive_dir: ../primitives/python
  cpp_primitive_dir: ../primitives/cpp
  primitive_distribution:
    enabled: true
    max_bytes: 67108864  # At most 64 MiB per package.
    max_files: 1024     # At most 1024 files per package.
    max_peers: 3        # Try at most 3 source nodes per installation.
```

The supported ranges are 1–268435456 for `max_bytes`, 1–4096 for `max_files`, and 1–8 for `max_peers`. A receiver serializes installation requests, and a source exports one package at a time. This bounds concurrent staging and export memory. Sources are tried in UUID order; if a source lacks the version, cannot export it, or supplies an incompatible package, the receiver tries the next source until installation succeeds or the attempt limit is reached.

For production, also configure [cluster RPC authentication](security-and-grouping.md) so participating devices share a trusted cluster identity:

```yaml
security:
  require_auth: true
  cluster_secret: "replace-with-your-cluster-secret"
```

Distribution loads code supplied by peers, so provide the cluster secret only to trusted devices. Nodes with local authentication enabled also require cluster RPC authentication for distribution. Development clusters that explicitly disable `local_auth` can use the existing unauthenticated development mode.

## Declare the receiver capability

The receiver Manifest must contain the capability, local implementation, parameters, and costs. This example declares that a node can process text, while its primitive directory may remain empty until the first placement attempt:

```yaml
uuid: edge-text
morphology:
  type: Generic
capabilities:
  - id: R2R.Example.PeerEcho__acme
    implementations:
      - name: Python
        driver: python
        profiles:
          - name: Default
            quality: 1.0
            params: {}
            costs:
              compute: 0.01
```

The Manifest states which work a device accepts, while the primitive directory holds its implementation. Distribution connects the declaration to the code while preserving the receiver's device settings. A USB camera primitive, for example, still reads camera IDs from the receiver's profiles or task parameters. Source device bindings, groups, and hardware access settings stay on the source.

## Prepare a primitive and select its executor

Save `R2R_Example_PeerEcho__acme.py` in the coordinator's `python_primitive_dir`. The coordinator can also supply the package:

```python
import os
import r2r


@r2r.primitive(
    name="R2R.Example.PeerEcho__acme",
    version="1.0.0",
    author="acme",
    spec={
        "summary": "Return text with the executor identity",
        "args": [{"name": "text", "type": "string", "required": True}],
        "inputs": [], "outputs": [], "waits": [], "emits": [],
        "result_channels": [
            {"name": "text", "type": "string"},
            {"name": "node", "type": "string"},
        ],
    },
)
class PeerEcho(r2r.R2RPrimitiveBase):
    def execute(self):
        # Include the executor identity so callers can verify placement.
        return (
            self.create_result()
            .add_data("text", self.params["text"])
            .add_data("node", os.environ["R2R_NODE_UUID"])
        )
```

Add this task to the coordinator's task file and replace `requirements.uuid` with the receiver's runtime UUID. Use the complete value returned by node discovery or status, including any instance suffix.

```yaml
tasks:
  - id: peer_echo
    graph_version: 2
    steps:
      - step_id: echo
        action: R2R.Example.PeerEcho__acme@1.0.0
        requirements:
          uuid: REPLACE_WITH_EXECUTOR_RUNTIME_UUID
        params:
          text: hello from cluster
```

The version reference selects the release to fetch and execute. For a full contract lock, use `requires.version` and `requires.contract`; distribution checks the complete contract, including author metadata. When an unversioned reference needs installation, the request carries the version and contract resolved by the coordinator. Existing local implementations still follow the ordinary unversioned placement rules, so tasks requiring consistent versions across nodes should use explicit version references or contract locks.

## Run and inspect

Run these commands from the distribution root, adjusting addresses for your deployment. Check discovery and the coordinator catalog, then reload the task and start it:

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 status
./bin/r2r_cli --url ws://127.0.0.1:30928 list nodes
./bin/r2r_cli --url ws://127.0.0.1:30928 list primitives
./bin/r2r_cli --url ws://127.0.0.1:30928 task reload
./bin/r2r_cli --url ws://127.0.0.1:30928 run peer_echo
```

Ordinary placement first looks for eligible nodes that already have an implementation. If none can execute the step, the coordinator retries placement with acquisition allowed. Only receivers that satisfy the node constraints, capability declaration, and local scheduling policy request code. A receiver bids after installation, and the original task proceeds. Initial execution takes longer because it includes transfer and a local loading probe.

Use the returned session ID to inspect placement and step status. The receiver catalog immediately exposes the installed primitive:

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID
./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID events 0 100
./bin/r2r_cli --url ws://EXECUTOR_HOST:30928 list primitives
```

Receiver logs contain `PrimitiveDistribution` entries with the installed version reference and source UUID. Files persist in the configured primitive directory and are reused by later tasks. Normal directory scanning discovers them again after a restart.

## Package contents and compatibility

| Implementation | Transfer and validation |
| --- | --- |
| Standalone Python file | Transfer the `.py` file, import it in the target interpreter, and check its contract |
| Python package | Transfer the directory rooted at `__init__.py`, including helper modules and resources; package relative imports are supported |
| Built C++ package | Transfer its Manifest, `native-build.json`, libraries, and resources; check ABI, architecture, and actual loading in a Native Worker |

Python packages retain their source environment selection. The receiver needs a configured environment with the same name, while interpreter paths and directories can follow its own filesystem layout. Pure Python source can cross CPU architectures. Packages containing `.so`, `.pyd`, or native C++ libraries require the same system and CPU architecture and must also pass the target process loading probe. Actual loading determines whether glibc, libstdc++, and external drivers are compatible.

Prepare dependencies in the receiver environment before running tasks. Distribution retains the target interpreter and virtual environment and never runs `pip install`. Put sibling helper modules in a Python package and use relative imports. Models, system libraries, and device drivers outside the package remain part of deployment preparation. Runtime primitives and legacy in-process plugins retain their local installation methods.

## Installation protection and failures

The receiver checks package format, file count, total size, relative paths, and each file's SHA-256 before staging files. Links, special files, and explicit credential filenames are rejected; caches, Git metadata, and virtual environment directories are skipped. After the target environment imports the package and its contract matches, the installation is atomically published and added to the catalog. Failed attempts clean up staging files.

Existing files are preserved. When another release occupies the base name, the new release uses a filename such as `R2R_Example_PeerEcho__acme@1.0.0.py` or a versioned package directory. If that destination already exists, automatic installation refuses replacement. Use the explicit installation workflow for upgrades and manual replacement.

If a task fails to start, inspect the target node's `PrimitiveDistribution` log entries for each source attempt, then check the corresponding deployment condition:

| Symptom | Check |
| --- | --- |
| A node never attempts acquisition | Enablement, UUID/group constraints, Manifest capability, scheduling resources, and readiness |
| A source cannot provide the primitive | Release, author suffix, complete declaration, and portable source/package path |
| Target environment is unavailable | Matching named environment and configured primitive directory |
| `probe failed` | Target Python dependencies, package imports, shared libraries, and machine ABI |
| `primitive-contract-mismatch` | Task lock, source declaration, and the actually loaded declaration |
| Destination already exists | Existing target release/files and explicit upgrade procedure |
| All sources fail | Discovery, cluster authentication, package size, and source attempt limit |

Node constraints are checked before acquisition, and installation preserves device groups, robot models, and declared capabilities. Code may finish caching while a task is being cancelled, but placement still checks cancellation before proceeding. Continue with [execution flow](execution-flow.md) and [troubleshooting](troubleshooting.md) for scheduling and session diagnostics.
