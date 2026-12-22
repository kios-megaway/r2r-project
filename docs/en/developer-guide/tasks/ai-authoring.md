# AI Authoring and Human Review

Verify handlers and data boundaries with [AI primitive authoring and human review](../primitives/ai-authoring.md), then apply this page to task wiring.

[Task orchestration](README.md) · [Quick reference](../quick-reference.md) · [简体中文](../../../developer-guide/tasks/ai-authoring.md)

R2R exposes task generation, validation, and execution as separate stages. An AI authors a complete Task from installed primitive contracts, and a developer reviews its order, data sources, deployment constraints, and instance ownership before execution. This guide uses the quick reference's `textlab` project. Run commands from the SDK / Runtime package root; CLI management uses WebSocket.

## Authoring rules and field ownership

New tasks declare `graph_version: 2` and give every step a stable ID that is unique within its scope. File order helps readers navigate the graph, while dependencies determine execution: result references add data dependencies, `depends_on` waits for successful completion, and `waits` binds declared signal ports. Independent roots may run concurrently, so review both input references and explicit conditions.

| Object | Implementation and input | Review focus |
| --- | --- | --- |
| Task | `input` supplies startup values; `steps` defines the graph | Inputs, graph version, concurrent roots |
| Primitive call | `action` selects a capability; `params` supplies arguments | Selected version, argument contract, business results |
| Service call | `service` selects a definition; `request` supplies this invocation's input | Initialization, shared instance, per-call data |
| Nested graph | `steps` contains implementation; `context` supplies named values | Boundary contract and public results |
| Data ports | `inputs` and `outputs` connect Stream / Blob transport | Message types, methods, producers and consumers |
| Business results | `result_channels` declares channels; `result` maps a nested graph's return | Names, types, downstream references |

Generators use `${path}` for whole-value references, and `{from: path, default: value, type: type}` when a default or explicit type is needed. Existing aliases remain readable. Consistent output makes semantic changes easier to compare. The [Task Schema](../../../../r2r/schemas/task-plan-v2.schema.json) defines authoring fields; [step graphs](step-graphs.md), [services](services.md), and [composed services](composed-services.md) cover supported combinations and lifecycle rules.

An intent entry selects a declared `arbitrators.<name>` binding through `arbiter: <name>`. Use an explicit name even when the task has one arbitrator so the reviewer can follow the reference. Boolean `arbiter` values are rejected during validation.

## Check public contracts before authoring

Give the AI the installed primitives' complete declarations and public behavior descriptions before generating a Task. When the author can edit only the Task, its inputs and slots must match the installed arbitrator's behavior. Use a different mapping only after selecting an implementation whose public contract supports it.

| Check | Task mapping |
| --- | --- |
| Arbitration binding and decision | Declare `arbitrators.<name>`, select it with `arbiter: <name>`, and confirm the primitive's arbitration protocol and intent name |
| Public input | Check each `data_sources` name, message type, direction, and `target`; `Prompt` text is in `data.text`, and normalization may add default `image_urls: []` and `images: []` |
| Slot source and fields | Determine whether the arbitrator constructs slots from the intent contract or copies all of `event.data`, then declare the fields, types, and required values it actually returns |
| Service call | Check request fields and result channels against the service's public `request_schema` and behavior description; service `params` holds initialization, while step `request` holds per-call data |

For example, if an installed Rule's public contract says to copy event data into slots, submitting only `{"text": "  coffee  "}` can still produce normalized slots containing both image arrays. Declare every received field on the existing intent entry, then map only the text needed by the service:

```yaml
# The same task already declares arbitrators.main, services.normalizer, and a dialogue input routed to main.
steps:
  - step_id: normalize
    arbiter: main
    slots:
      text: {type: string, required: true}
      image_urls: {type: array}
      images: {type: array}
    service: normalizer
    request:
      text: ${context.intent.slots.text}
```

The entry should accept `{"text": "  coffee  ", "image_urls": [], "images": []}`, while the service receives only `{"text": "  coffee  "}`. These slots match the public message fields: `text` is required and the two arrays are accepted when present. If you select a rule implementation whose public contract explicitly filters fields and returns only `{"text": ...}`, declaring only `slots.text` is sufficient. Explicit slots accept only declared fields. The [input and slots example](arbitration.md#public-input-and-slot-contracts) explains both implementations.

## Prepare a complete draft

Complete the text primitives and node startup in the quick reference, then save this object as `projects/textlab/review-plan.json`. Give the AI the installed catalog and full contracts so that it can generate the entire object, including startup input, service definitions, and dependencies.

```json
{
  "id": "review_text",
  "graph_version": 2,
  "input": {"text": "  coffee  "},
  "services": {
    "normalizer": {"primitive": "R2R.Acme.Normalize__acme"}
  },
  "steps": [
    {
      "step_id": "normalize",
      "service": "normalizer",
      "request": {"text": "${input.text}"}
    },
    {
      "step_id": "count",
      "action": "R2R.Acme.Count__acme",
      "params": {"text": "${steps.normalize.result.text}"}
    }
  ]
}
```

`normalize` processes the startup text through the named service. `count` consumes its string result, which also establishes the order. Expected business results are `text: coffee` and `count: 6`. Another root with no dependency on either step can run concurrently.

## Strict validation and review output

With the node running, validate against its currently loaded primitive contracts:

```bash
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 validate --strict --review @projects/textlab/review-plan.json
```

Add `--json` for AI or editor integration:

```bash
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 --json validate --strict --review @projects/textlab/review-plan.json
```

`data.valid` gives the result. `data.issues` carries rule codes, step IDs, fields, and JSON Pointers such as `/steps/1/params/text`. Known type conflicts also provide `expected_type` and `actual_type` for targeted repairs. YAML uses the same task rules: quoted strings retain their types, and duplicate keys produce a line and column diagnostic.

`--strict` requires graph version 2, stable IDs, and complete primitive declarations, and treats unknown primitive arguments as errors. Basic validation also rejects unknown task fields, unknown roles, invalid deadlines, and known result-path or type conflicts. Compatibility checks retain existing graph versions and discovery without full declarations, with their coverage recorded explicitly.

| Field | Meaning |
| --- | --- |
| `coverage.contracts_complete` | Every referenced primitive has a full declaration |
| `coverage.missing_contracts` | References requiring catalog warming or a complete snapshot |
| `coverage.dynamic_bindings` | Bindings requiring further activation-time checks |
| `review.steps` | Authored steps, inputs, data dependencies, result contracts, service definitions |
| `review.execution_steps` | Lowered steps for examining nested graphs and internal service calls |
| `review.steps[].model_binding` | Primitive models, task models, effective intersection, and target selector; see `review.execution_steps` for expanded service constraints |
| `review.plan_digest` | Identity of the complete task content |
| `review.contracts_digest` | Identity of the primitive contracts used for review |

Dynamic values are checked again after resolution. `role`, `requirements`, and `target` describe deployment constraints; actual node assignment occurs during scheduling. Review service queueing, deadlines, and ownership together with the service definition.

### Offline validation (Optional)

After exporting `projects/textlab/contracts.json` as described in [quick reference chapter 6](../quick-reference.md#6-execute-tasks-and-inspect-results), use the same strict checks offline. The registry accepts YAML or JSON, either as one Task or a `tasks` array.

```bash
./bin/r2r_cli --locale en lint --config projects/textlab/config/node.yaml --tasks projects/textlab/review-plan.json --contracts projects/textlab/contracts.json --strict --review --json
```

Per-task results appear under `tasks.<task-id>`. Export a fresh snapshot after contract changes so that authoring context, offline validation, and runtime declarations stay aligned.

## Human review and acceptance

Follow the graph from startup input to its final business result. Check each input's source and type, then result references and completion dependencies, followed by signal triggers, shared instances, and failure behavior. For composed services, examine resident internal nodes, request queues, and the public result boundary.

| Review item | This example | Larger tasks |
| --- | --- | --- |
| Input | Text comes from `input.text` | Separate source selection from event triggering |
| Order | `count` waits for the normalization result | Confirm concurrent roots and additional ordering |
| Types | A string result feeds a string argument; count returns an integer | Expose nested results through public channels |
| Instances | `normalizer` is a named service | Check initialization, independent instances, shared queues |
| Deployment | The project provides both capabilities | Check nodes, devices, CPUs, deadlines, cancellation |

After static validation, run a Mock or isolated acceptance test that checks results, invocation counts, branches, and failure behavior. Requirements determine acceptance conditions, such as `count == 6` here. Model explanations assist reading; session events and reports provide execution evidence.

## Sidecar review commands (Optional)

To generate tasks with the built-in AI Sidecar, install its client dependencies and select an accessible model endpoint. These dependencies belong to the package's client environment:

```bash
./venv/bin/python -m pip install -r llm_agent/requirements.txt
```

The following command uses the local `textlab` management token file. For another node, supply its corresponding file with `--token-file`. `draft` generates a complete plan and saves a review bundle after strict validation:

```bash
./venv/bin/python llm_agent/plan_review_cli.py --url ws://127.0.0.1:30928 --token-file "$HOME/.config/r2r/token__tmp_r2r_textlab_sock" draft "Trim the whitespace around coffee with the installed normalization service, then count its characters" --model local-vlm --model-url http://127.0.0.1:8000/v1 --output projects/textlab/review.json
```

The bundle contains the complete plan, validation result, and contract preview. Exclusive file creation preserves an existing review; use a new filename for a subsequent draft.

```bash
./venv/bin/python llm_agent/plan_review_cli.py inspect projects/textlab/review.json
```

After review, copy the complete `sha256:...` value following `Review:` and replace `APPROVED_DIGEST` below:

```bash
./venv/bin/python llm_agent/plan_review_cli.py --url ws://127.0.0.1:30928 --token-file "$HOME/.config/r2r/token__tmp_r2r_textlab_sock" execute projects/textlab/review.json --approve APPROVED_DIGEST
```

The client checks the current plan and contract identities, and daemon checks them again at dispatch and locks the reviewed versions and contracts into the execution plan. Content or contract changes require a new review. If a response is lost or the result is `UNKNOWN`, query sessions using the original `context_id` before deciding what to do next. One Agent object prevents redispatching the same bundle; callers manage repeated operations across processes.

Python integrations use `AgentLoopConfig(execution_mode="review")` and `approve_and_execute(bundle, approved_digest=...)`. The default result is `REVIEW_REQUIRED`, with the bundle in `outcome.review_bundle`. Explicitly authorized automated scenarios can select `execution_mode="auto"`; strict validation still applies. See the [Sidecar module](../../../../r2r/llm_agent/README.md) for integration details.

## External tooling

External AI tools, editors, and applications use the same WebSocket command envelope. Fetch the authoring schema through `validate_plan`, then submit a complete draft with validation options. Each transport request also includes a management token and a distinct `request_id`.

```json
{"command": "validate_plan", "params": {"schema_only": true}}
```

```json
{
  "command": "validate_plan",
  "params": {"plan": {"graph_version": 2, "steps": []}, "strict": true, "review": true}
}
```

The second snippet shows the envelope fields; replace `plan` with the complete example when calling it. After human approval, submit the original plan and both returned digests:

```json
{
  "command": "inject_plan",
  "params": {
    "plan": {"graph_version": 2, "steps": []},
    "expected_review": {"plan_digest": "REVIEWED_PLAN_DIGEST", "contracts_digest": "REVIEWED_CONTRACTS_DIGEST"}
  }
}
```

A mismatch returns `REVIEW_CHANGED`; fetch a fresh preview and review it. [WebSocket integration](../quick-reference.md#73-websocket-browser-and-remote-clients-optional) covers authentication, request correlation, and session queries.

Measure first-attempt static validation, isolated execution, business acceptance, and approval without edits separately. Fix the model version, prompt, capability snapshot, and acceptance rules so that generation errors, environment failures, and requirement misunderstandings can be distinguished.
