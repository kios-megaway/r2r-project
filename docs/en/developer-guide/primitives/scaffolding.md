# Primitive Scaffolding

[Handbook](../README.md) · [简体中文](../../../developer-guide/primitives/scaffolding.md)

Run scaffold commands from the extracted Runtime package root. `--config` locates the project and enables manifest registration. `--lang` selects implementation language; `--locale` selects CLI text.

```bash
./bin/r2r_cli --locale en new primitive --config projects/textlab/config/node.yaml \
  R2R.Acme.Count --author acme --version 0.1.0 --kind execute \
  --arg 'text!:string:Text to count' --summary 'Count text characters'
```

The module is `projects/textlab/primitives/python/R2R_Acme_Count__acme.py`, and tasks refer to `R2R.Acme.Count__acme`. Implement the generated entry, run local checks, and then invoke it from a task. The [quick reference](../quick-reference.md#4-create-and-test-primitives) includes the complete replacement implementation.

| Template | Entry | Intended use |
| --- | --- | --- |
| `--kind execute` | `execute()` | Finite computations and custom execution |
| `--kind handler` | `serve(request, context)` | One validated business request |
| `--kind stream` | Cooperative execute loop | Continuous acquisition/publishing |
| `--kind replica-stage` | Python `@r2r.replica_stage` | Replicate only a reentrant compute stage |
| `--kind arbiter` | `arbitrate(event, context)` | Rule-based decisions |
| `--kind model-arbiter` | Model-backed arbitrator | Configurable model decisions |

Use `--request-schema`, `--result-channels`, and `--config-schema` for handler contracts. `--input/--output` declare typed streams; `--rpc-input/--rpc-output` declare Blob ports. `--package` creates an implementation directory with assets and a manifest. `--environment` selects a named Python environment; `--lang cpp` creates a native SDK package.

## Replica stage scaffolding

From the extracted Runtime ZIP root, generate a Python stage and a task. C++ supports whole-primitive replicas instead. Do not combine explicit `--kind` with `--resident`, `--service` or `--operation` on the primitive command. Here `--service` belongs to the **task** command.

```bash
mkdir -p stage-demo
./bin/r2r_cli --locale en new primitive R2R.Test.Compute \
  --author acme --kind replica-stage --dir stage-demo
./bin/r2r_cli --locale en new task --id scheduled --out-dir stage-demo \
  --service seg:R2R.Test.Compute__acme \
  --bind-input seg:frames=frames --bind-output seg:results=results \
  --service-scheduling 'seg:{"enabled":true}' --call infer:seg
```

Expect `R2R_Test_Compute__acme.py` and `scheduled_tasks.yaml` in `stage-demo/`. The template passes one Json input `frames` through to `results`, correlating frames by `json.sample_id`. Each replica loads resources in `load_compute()`, processes independent frames in `compute()` and releases resources in `close_compute()`. `--service-scheduling` sets `scheduling.enabled: true` under `services.seg`.

These commands only generate a skeleton. Implement the computation, register the primitive and task, and connect a producer supplying `sample_id` and a downstream consumer before running. Adaptive pacing is off by default. `output_pacing: adaptive` requires `partitioned` input, `ordered` output and a single input with `@r2r.replica_stage(input_policy="latest")`. See the [scheduling guide](../../../../r2r/docs/developer/scheduling-runtime.en.md) and [runnable example](../../../../r2r/examples/reentrant_segmentation/README.en.md).

## Streaming templates

Implement bounded reads/writes and check cancellation in each iteration. Open devices during setup/initialization and release them on every exit path. A continuous task remains running after readiness, so test both data production and explicit stopping.

## Arbitration templates

The rule template returns an intent or wait decision under `r2r.arbitration.v2`. Bind it in `arbitrators.NAME.primitive` and select it on intent entries with `arbiter: NAME`. The model template reads connection and budget options from `arbitrators.NAME.params.model`; provision credentials in Daemon's environment.

## Interactive editing

Omit the primitive ID in an interactive terminal to open the wizard. Use Up/Down to select fields, Enter to edit, and `s` to generate. `edit primitive` preloads an existing spec and preserves its implementation and execution mode. Use a fresh template and migrate deliberately when changing the lifecycle.

Continue with [C++ builds](cpp-primitives.md), [testing](testing-and-debugging.md), or [CLI language selection](../system/cli-internationalization.md).
