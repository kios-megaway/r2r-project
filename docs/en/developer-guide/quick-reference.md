# R2R Developer Quick Reference

This guide takes a Linux Runtime ZIP through SDK installation, the first task run, CLI inspection, scaffolding, primitive development, external calls, and delivery. Every example belongs to the same `textlab` project and produces text results you can check directly. The examples use the public interfaces in the current source tree. Check the package `VERSION` for the runtime version, architecture, and library requirements; the management defaults described here will be included in the next package build.

[English handbook](README.md) · [中文](../../developer-guide/quick-reference.md)

For AI-assisted development, first use [AI primitive authoring and human review](primitives/ai-authoring.md) to check field ownership, explicit failures, call identity, and continuous-data boundaries. Then use [AI task authoring and human review](tasks/ai-authoring.md) to validate dependencies, shared instances, and contract digests. The primitive guide includes a runnable continuous policy reference and tests.

## Reading path and command conventions

| Development stage | Start here | Expected outcome |
| --- | --- | --- |
| Installation | [1. Install the runtime and SDK](#1-install-the-runtime-and-sdk) | Python imports the SDK and the CLI runs |
| First run | [2. Run the example and inspect its status](#2-run-the-example-and-inspect-its-status) | The addition task completes with a result of 5 |
| Project creation | [3. Scaffold a project](#3-scaffold-a-project) | A separate configuration, manifest, and source tree |
| Primitive development | [4. Create and test primitives](#4-create-and-test-primitives) | Working execute, request-handler, and arbitration primitives |
| Orchestration | [5. Create tasks and composed services](#5-create-tasks-and-composed-services) | A step graph, shared service, composed service, and arbitration task |
| Execution | [6. Execute tasks and inspect results](#6-execute-tasks-and-inspect-results) | CLI queries identify sessions, steps, results, and events |
| Application integration | [7. Call the external interfaces](#7-call-the-external-interfaces) | Python and WebSocket clients invoke the runtime |
| Scaffolding reference | [8. Scaffolding options and generated files](#8-scaffolding-options-and-generated-files) | Select a template and locate its source and task files |
| Delivery | [9. Package and reinstall the application](#9-package-and-reinstall-the-application) | Primitive archives run in a fresh project directory |
| Daily reference | [10. Common commands and troubleshooting](#10-common-commands-and-troubleshooting) | Select the query, reload, or recovery action for a symptom |
| Distributed compute | [11. Reentrant computation and dynamic replicas](#11-reentrant-computation-and-dynamic-replicas) | Keep inputs on the owner and verify dynamic compute replicas |

Follow the chapters in order. Steps marked **Optional** can be skipped. After installation, keep both terminals in the extracted SDK / Runtime package root and use `./bin/r2r_cli --locale en`, `./venv/bin/python`, and `./run.sh` directly. The project lives at `projects/textlab/`; subsequent paths are relative to the package root. CLI management commands connect to `ws://127.0.0.1:30928`. Single quotes and quoted heredocs preserve `${steps...}` expressions for R2R to resolve.

## 1. Install the runtime and SDK

### Select and extract the package

Check the machine architecture and glibc version before downloading the matching Runtime ZIP. The ZIP includes the SDK. An existing Python application can instead install the SDK wheel of the same release, as described in the optional section below.

```bash
uname -m
getconf GNU_LIBC_VERSION
```

The filenames below use version `0.8.0` and x86_64. Run these commands in the download directory; use the corresponding `linux-aarch64.zip` on an aarch64 machine.

```bash
mkdir -p "$HOME/r2r-runtime"
unzip r2r-0.8.0-linux-x86_64.zip -d "$HOME/r2r-runtime"
cd "$HOME/r2r-runtime/r2r-0.8.0-linux-x86_64"
cat VERSION
./setup.sh
```

`setup.sh` creates `venv/` with the bundled interpreter and installs the tools and SDK from bundled wheels. Use the package executables directly afterward. Keep terminal A here to run the node; in chapter 2, open terminal B in the same package directory for development and management calls.

### Verify the download and SDK import (Optional)

To check download integrity, run this in the directory containing the ZIP and its `.sha256` file. The expected output is `OK`:

```bash
sha256sum -c r2r-0.8.0-linux-x86_64.zip.sha256
```

To inspect the SDK import path, run this from the package root:

```bash
./venv/bin/python -c 'import r2r; from r2r import TaskClient, SessionClient; print(r2r.__file__)'
```

The printed path should be inside this installation's `venv/`. Install application dependencies such as NumPy, model frameworks, and device drivers into the Python environment selected for the relevant Worker.

### Install the SDK in an existing application environment (Optional)

For a Python application with its own environment, install the `r2r_sdk-*.whl` supplied with the same release. Use a Python installation with `venv` and `pip`, then run the following commands, replacing the wheel path with its download location. On Debian/Ubuntu, `python3-venv` supplies the system Python's virtual environment tools. The Runtime ZIP's `setup.sh` uses its bundled tools.

```bash
python3 -m venv .venv
./.venv/bin/python -m pip install /path/to/release/r2r_sdk-0.8.0-py3-none-any.whl
./.venv/bin/python -c 'from r2r import TaskClient; print(TaskClient)'
```

The wheel provides primitive development interfaces and management clients. Daemon and Workers come from the Runtime ZIP installed above. Run the independent-environment commands in a separate terminal; the remaining tutorial uses `./venv/bin/python` in terminal B.

## 2. Run the example and inspect its status

### Start the node in terminal A

```bash
./run.sh config/quickstart_single.yaml
```

This configuration loads the addition primitive and the `quickstart_add` task. Daemon prints discovery, Worker startup, and listener information in the foreground. Terminal B connects to this node at `ws://127.0.0.1:30928`.

### Execute the task in terminal B

Open terminal B in the same extracted directory. Adjust the installation path below if necessary. Set the node's token file, then query the node and run the task over WebSocket:

<!-- verify: quickstart-cli -->
```bash
cd "$HOME/r2r-runtime/r2r-0.8.0-linux-x86_64"
export R2R_LOCAL_TOKEN_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/r2r/token__tmp_r2r_quickstart_sock"
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 status
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 task list
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 run quickstart_add --wait
```

`status` checks connectivity and node state; `task list` should contain `quickstart_add`. `run --wait` waits for this finite task and returns a `session_id`. **Optional: inspect results and events.** Substitute that ID into the queries below and inspect the completed step's `result.sum`, which should be `5` or `5.0`.

```bash
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 session SESSION_ID
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 session SESSION_ID events 0 100
```

A task ID selects a definition; a `session_id` identifies one execution. Running a task twice creates two sessions. Use the corresponding session ID for inspection, event queries, and cancellation. After verification, press Ctrl+C in terminal A to stop the example node and release its ports.

### Management listener and credentials

The runtime with the current management-default changes uses these settings:

```yaml
network:
  visualization:
    host: 127.0.0.1
    port: 30928
security:
  local_auth: true
```

`visualization` configures the management WebSocket; `network.interface_ip` configures Zenoh. Daemon generates a management token for the current user. The CLI reads the file named by `R2R_LOCAL_TOKEN_FILE` and authenticates its WebSocket commands. Token files have mode `0600`. Daemon refreshes the contents on restart, so the same file path continues to provide current credentials.

The token filename is derived from the internal socket identifier in the node configuration. `token__tmp_r2r_quickstart_sock` belongs to the initial example; the project uses `token__tmp_r2r_textlab_sock`, selected in chapter 6. The CLI transport remains WebSocket, selected with `--url`. If you customize `XDG_CONFIG_HOME`, use the same value in both terminals. For another user or machine, obtain the target node's credentials from the deployment administrator.

## 3. Scaffold a project

Run the following command in terminal B, from the package root. It opens the project configuration menu (menuconfig). Use this menu throughout chapters 3–5 to create the project, primitives, and tasks.

<!-- verify: create-project -->
```bash
./bin/r2r_cli --locale en project create projects/textlab
```

Use ↑/↓ to move, Enter to open or edit a field, and ←/→ to select an option in a choice dialog. Confirm text with Enter. Follow the footer for the current screen: q/Esc returns from a submenu, s generates a primitive or task, and s in the project menu saves the project and exits.

| Menu path | Value or action |
| --- | --- |
| Project name | `textlab` |
| Network → interface_ip | `127.0.0.1` |
| Network → Visualization port | `30928` |
| Network → Socket path | `/tmp/r2r_textlab.sock` |
| Project menu | Return from Network with q, then press s to save. |

Keep the other initial values, including the Humanoid morphology used by the default task role. Generation creates these files:

```text
projects/textlab/
  project.yaml
  config/
    node.yaml
    manifest.yaml
    tasks.yaml
  primitives/
    python/
    cpp/
```

![Project configuration in the terminal menu](assets/quick-reference/cli-project.png)

For each later creation step, reopen the same project with the following command. Enter Capabilities and primitives to generate source, or Tasks to add a task. Each example below saves and exits before you edit implementation files, so you can follow the guide one section at a time.

```bash
./bin/r2r_cli --locale en project edit projects/textlab
```

Primitives generated in the submenu are written immediately; saving the project refreshes the manifest. Tasks created here are appended to `config/tasks.yaml`, which is already registered in `node.yaml`. The standalone `new task` command in the optional chapter 8 reference generates a separate `<id>_tasks.yaml`.

The management WebSocket is `ws://127.0.0.1:30928`. When running several projects on one machine, assign each node its own Zenoh port, management port, and internal socket path.

## 4. Create and test primitives

A primitive implements an executable capability; a task organizes capabilities into dependencies, services, and arbitration. The following examples use `execute()` for a finite calculation, `serve()` for reusable request handling, and `arbitrate()` to select a task entry from an external event. Chapter 5 then wraps multiple primitives behind a composed service interface.

### 4.1 Execute primitive: count text characters

An ordinary task step selects a primitive through `action`, and the runtime calls its `execute()` method. This example reads `params.text` and returns the character count as the named result `count`. Open the project menu and create a skeleton with a required parameter:

<!-- verify: scaffold-execute -->
```bash
./bin/r2r_cli --locale en project edit projects/textlab
```

Open Capabilities and primitives → ＋ New primitive (wizard), then fill in these fields:

| Field | Value |
| --- | --- |
| Primitive ID | `R2R.Acme.Count` |
| Author author | `acme` |
| Version version | `0.1.0` |
| Summary | `Count text characters` |
| Interface template | `execute` |
| Arguments → ＋ Add argument | Name = text; type = string; required = Yes; leave the default empty. |

Return from the argument editor and argument list with q. After checking the draft, press s to generate; return from the primitive list with q, then press s in the project menu to save and exit.

`execute` generates the `execute()` entry, and the argument menu declares the required string parameter `text`. Saving the project registers `R2R.Acme.Count__acme` in its manifest. Replace `projects/textlab/primitives/python/R2R_Acme_Count__acme.py` with this complete implementation:

<!-- verify: implement-execute -->
```bash
cat > projects/textlab/primitives/python/R2R_Acme_Count__acme.py <<'PY'
import r2r


@r2r.primitive(
    name="R2R.Acme.Count__acme", version="0.1.0", author="acme",
    spec={
        "summary": "Count text characters",
        # Step params are validated against args and passed to the primitive.
        "args": [{"name": "text", "type": "string", "required": True,
                  "summary": "Text to count"}],
        # Return an integer as a step result; this primitive uses no ports or signals.
        "inputs": [], "outputs": [], "waits": [], "emits": [],
        "result_channels": [{"name": "count", "type": "int"}],
    },
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        # The task parameter params.text is available in self.params.
        text = self.params["text"]
        count = len(text)

        # Return data.count; downstream steps read ${steps.count.result.count}.
        return self.create_result().add_data("count", count)
PY
```

**Optional: run the execute primitive locally.** After saving the file, test it from the package root. Section 4.4 also includes it in the project's local checks:

<!-- verify: execute-check -->
```bash
./venv/bin/python - <<'PY_EXECUTE'
import sys
from pathlib import Path
from r2r.testing import invoke

# Load the project source and execute local checks in this Python process.
sys.path.insert(0, str(Path("projects/textlab/primitives/python").resolve()))
from R2R_Acme_Count__acme import UserPrimitive

# params supplies step arguments; data contains the named return values.
result = invoke(UserPrimitive, params={"text": "hello R2R"})
assert result["success"] is True, result
assert result["data"] == {"count": 9}, result
print(result["data"])
PY_EXECUTE
```

Expect `{'count': 9}`. This checks the implementation and parameter contract. Section 5.1 creates a standalone `count_once` task for the same capability; chapter 6 executes it in a real Worker through the WebSocket CLI, and section 7.1 reads its result through the SDK.

### 4.2 Request handler: normalize text

Create the primitive from the package root and declare its request schema and result channels:

<!-- verify: scaffold-handler -->
```bash
./bin/r2r_cli --locale en project edit projects/textlab
```

Open Capabilities and primitives → ＋ New primitive (wizard), then fill in these fields:

| Field | Value |
| --- | --- |
| Primitive ID | `R2R.Acme.Normalize` |
| Author author | `acme` |
| Version version | `0.1.0` |
| Summary | `Trim surrounding whitespace` |
| Interface template | `handler` |
| request_schema | `{"type":"object","required":["text"],"additionalProperties":false,"properties":{"text":{"type":"string"}}}` |
| result_channels | `[{"name":"text","type":"string"}]` |

Select the request contract and result channels fields and paste their JSON values. Press s to generate the handler; press q to return to the project menu, then s to save and exit.

![Configuring a request handler in the primitive menu](assets/quick-reference/cli-primitive.png)

The command creates `projects/textlab/primitives/python/R2R_Acme_Normalize__acme.py` with capability ID `R2R.Acme.Normalize__acme`. Replace the file with this implementation:

<!-- verify: implement-handler -->
```bash
cat > projects/textlab/primitives/python/R2R_Acme_Normalize__acme.py <<'PY'
import r2r


@r2r.primitive(
    name="R2R.Acme.Normalize__acme", version="0.1.0", author="acme",
    spec={
        "summary": "Trim leading and trailing whitespace",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        # Each request requires text and is validated before serve() is called.
        "request_schema": {
            "type": "object", "required": ["text"],
            "additionalProperties": False,
            "properties": {"text": {"type": "string"}},
        },
        # Declare text as a named result that downstream steps can reference.
        "result_channels": [{"name": "text", "type": "string"}],
    },
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        # Check cancellation for this request, including shared-service calls.
        if context.cancelled():
            return context.result({}, success=False, message="Cancelled")
        # The framework wraps this request result into the step response.
        return {"text": request["text"].strip()}
PY
```

For `{"text": "  hello R2R  "}`, the business result is `{"text": "hello R2R"}`. The request contract validates the input, and `result_channels` declares the names available to downstream steps. The primitive can run as a finite step or as a shared service whose instance handles successive requests. For models and devices, acquire resources in `setup()`, release them in `teardown()`, and keep `serve()` focused on one request.

### 4.3 Arbitration primitive: select an entry from an event

Start with rule-based arbitration to verify the complete path before connecting a model. Generate the arbitration template:

<!-- verify: scaffold-arbiter -->
```bash
./bin/r2r_cli --locale en project edit projects/textlab
```

Open Capabilities and primitives → ＋ New primitive (wizard), then fill in these fields:

| Field | Value |
| --- | --- |
| Primitive ID | `R2R.Acme.RuleArbiter` |
| Author author | `acme` |
| Version version | `0.1.0` |
| Summary | `Normalize text from an external event` |
| Interface template | `arbiter` |

Select arbiter in the interface-template dialog. Press s to generate; press q to return to the project menu, then s to save and exit.

Replace `projects/textlab/primitives/python/R2R_Acme_RuleArbiter__acme.py` with the following implementation. A text event from `dialogue` selects the task's `normalize` intent and supplies the text to the service request:

<!-- verify: implement-arbiter -->
```bash
cat > projects/textlab/primitives/python/R2R_Acme_RuleArbiter__acme.py <<'PY'
import r2r


@r2r.primitive(
    name="R2R.Acme.RuleArbiter__acme", version="0.1.0", author="acme",
    spec={
        "summary": "Normalize text from an external event",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        # Declare the v2 protocol for intent and wait decisions.
        "arbitration_protocol": "r2r.arbitration.v2",
    },
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def arbitrate(self, event, context):
        # dialogue is the task input source; data.text carries the business input.
        if event.get("source") == "dialogue":
            text = event.get("data", {}).get("text", "")
            if text.strip():
                # intent selects the entry; slots supplies its service request fields.
                return {"decision": {"kind": "intent", "intent": "normalize",
                                     "slots": {"text": text}}}
        # Wait on lifecycle events and empty input; later business events can trigger work.
        return {"decision": {"kind": "wait", "reason": "no_change"}}
PY
```

The arbiter returns a decision. The scheduler applies the task's intent definitions, service contracts, and activity state. `intent: normalize` selects the step defined later; `slots.text` supplies its request data. Lifecycle events and empty text return `wait`, leaving the session ready for further input.

**Optional: model-based arbitration.** Select `model-arbiter` under Interface template in the primitive wizard. That template extends `r2r.Arbitrator`; configure its model under `arbitrators.<name>.params.model`, for example:

```yaml
model:
  endpoint: https://model.example/v1/chat/completions
  model: your-model
  api_key_env: TEXTLAB_MODEL_API_KEY
  stream: true
```

Replace `endpoint` and the model name with deployment values and set `TEXTLAB_MODEL_API_KEY` in Daemon's environment. This guide continues with the rule-based implementation so fixed inputs can verify data transfer between arbitration, tasks, and services.

### 4.4 Check business behavior and contracts locally

Create a test script that checks the execute primitive, two requests on one shared instance, and rejection of an invalid request:

<!-- verify: local-tests -->
```bash
mkdir -p projects/textlab/tests
cat > projects/textlab/tests/check_primitives.py <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "primitives/python"))
from R2R_Acme_Normalize__acme import UserPrimitive as Normalize
from R2R_Acme_Count__acme import UserPrimitive as Count
from r2r.testing import invoke, PrimitiveTest

# invoke() checks behavior locally; later tasks verify Workers and data dependencies.
assert invoke(Normalize, {"text": "  hello R2R  "})["data"] == {"text": "hello R2R"}
assert invoke(Count, params={"text": "hello R2R"})["data"] == {"count": 9}
# Submit two requests on one instance to check service reuse.
with PrimitiveTest(Normalize) as service:
    assert service.call({"text": "  one  "})["data"] == {"text": "one"}
    assert service.call({"text": "  two  "})["data"] == {"text": "two"}
    # The request contract must reject a non-string input.
    try:
        result = service.call({"text": 42})
    except ValueError:
        pass
    else:
        assert result["success"] is False, result
print("Local checks passed")
PY
./venv/bin/python projects/textlab/tests/check_primitives.py
```

After `Local checks passed`, proceed to real Worker execution. Keep all six base declarations: `summary`, `args`, `inputs`, `outputs`, `waits`, and `emits`. Use `[]` for empty port lists and declare a type on every actual port. Capability name, author, and version identify the implementation and release. A task can pin `R2R.Acme.Normalize__acme@0.1.0`; the development module keeps its existing filename.

## 5. Create tasks and composed services

Reopen the project menu from the package root and select Tasks → Enter to create a task. For each example, enter the task ID, choose the task mode, and configure the steps and contracts below. Press q to leave each step editor and step list; press s in the task wizard to generate, q to return from Tasks, then s in the project menu to save and exit. All five tasks are appended to `projects/textlab/config/tasks.yaml`.

In Steps → ＋ Add step, select a primitive and then set step_id, Parameters, Call mode, Service name, and Request as needed. Parameter text is entered directly; request and contract fields accept JSON. Selecting a shared-service call clears the primitive parameter defaults, and the selected primitive supplies the source template while the saved step calls the named service.

### 5.1 Ordinary task: execute Count on its own

<!-- verify: task-execute -->
```bash
./bin/r2r_cli --locale en project edit projects/textlab
```

| Task field | Value |
| --- | --- |
| Task ID | `count_once` |
| Task mode | Finite DAG |

| step_id | Primitive | Parameters → text |
| --- | --- | --- |
| `count` | `R2R.Acme.Count__acme` | `hello R2R` |

Keep the default role `node`. The generated YAML declares a Humanoid role requirement, matching this project. The default `node` role expands the runtime step ID to `count_node`; inspect that step for `{"count":9}`.

### 5.2 Step graph: normalize text before counting

<!-- verify: task-dag -->
```bash
./bin/r2r_cli --locale en project edit projects/textlab
```

Set the task ID to `normalize_once` and keep Finite DAG. Add the following steps in order, leaving role as `node`:

| step_id | Primitive | Parameters → text |
| --- | --- | --- |
| `clean` | `R2R.Acme.Normalize__acme` | `  hello R2R  ` |
| `count` | `R2R.Acme.Count__acme` | `${steps.clean.result.text}` |

For clean, use Parameters → ＋ Add parameter to add text; the handler declares it as a request field, so it is not prefilled as an initialization argument. Preserve the surrounding spaces. For count, paste the reference literally into its prefilled text parameter. When an action selects a handler, the runtime supplies params to serve().

![Create a step graph in the task menu](assets/quick-reference/cli-task.png)

The default `node` role expands these steps to `clean_node` and `count_node` at runtime. The authored `${steps.clean.result.text}` reference resolves to that runtime instance, making the second step wait for the first before passing its text to `Count.execute()`. The result is `9`. To review all generated task definitions, run:

```bash
cat projects/textlab/config/tasks.yaml
```

### 5.3 Shared service: reuse one owner instance

<!-- verify: task-service -->
```bash
./bin/r2r_cli --locale en project edit projects/textlab
```

Set the task ID to `normalize_shared` and choose Shared request service. Add three rows in Steps, selecting `R2R.Acme.Normalize__acme` for each row:

| step_id | Call mode | Service name | request |
| --- | --- | --- | --- |
| `normalizer` | Declare shared service | `normalizer` | Leave empty |
| `first` | Call shared service | `normalizer` | `{"text":"  hello R2R  "}` |
| `second` | Call shared service | `normalizer` | `{"text":"${steps.first.result.text}"}` |

The `normalizer` row becomes `services.normalizer`; `first` and `second` become executable calls. Both return `{"text":"hello R2R"}`. The owner belongs to this task session, so separate sessions have separate instances. Put expensive model or device initialization in the owner lifecycle.

### 5.4 Composed service: wrap multiple steps in one call

<!-- verify: task-composition -->
```bash
./bin/r2r_cli --locale en project edit projects/textlab
```

Set the task ID to `normalize_flow` and choose Multi-step composed service. Create the following three rows, selecting `R2R.Acme.Normalize__acme` each time:

| step_id | Call mode | Service name | request |
| --- | --- | --- | --- |
| `normalizer` | Declare shared service | `normalizer` | Leave empty |
| `clean` | Call shared service | `normalizer` | `{"text":"${request.text}"}` |
| `finish` | Call shared service | `normalizer` | `{"text":"${steps.clean.result.text}"}` |

Return to the task wizard and enter these JSON values:

| Field | JSON |
| --- | --- |
| Public request schema | `{"type":"object","required":["text"],"additionalProperties":false,"properties":{"text":{"type":"string"}}}` |
| Public result mapping | `{"text":"${steps.finish.result.text}"}` |
| Task input | `{"text":"  hello R2R  "}` |

Generation wraps the two calls in `services.flow` and adds an outer `invoke` step. The internal `request.text` reads the public input, step references carry intermediate results, and the result mapping returns `{"text":"hello R2R"}` to the caller.

### 5.5 Arbitration task: accept external text and invoke a service

<!-- verify: task-arbitration -->
```bash
./bin/r2r_cli --locale en project edit projects/textlab
```

Set the task ID to `normalize_interactive` and choose Dialogue arbitration. In Arbitrators, enter:

```json
{"main":{"primitive":"R2R.Acme.RuleArbiter__acme"}}
```

Then add these two rows in Steps, selecting `R2R.Acme.Normalize__acme`:

| step_id | Call mode | Service name | request |
| --- | --- | --- | --- |
| `normalizer` | Declare shared service | `normalizer` | Leave empty |
| `normalize` | Call shared service | `normalizer` | `{"from":"context.intent.slots"}` |

Enter the `request.from` mapping as the JSON shown above to pass the arbitration slots to the service. With one arbiter, intent ownership is assigned automatically. Generation declares `main`, the `normalizer` owner, the `normalize` intent entry, and the `dialogue` input / `reply` output. External text enters `dialogue`; the arbiter selects `normalize` and supplies its request. This task waits for events, so chapter 7 sends one event and cancels the session after the result is available.

## 6. Execute tasks and inspect results

### Start the project

Keep terminal B in the package root. **Optional: check the configuration before startup.** To inspect paths, ports, environments, and management settings, run:

<!-- verify: lint -->
```bash
./bin/r2r_cli --locale en doctor --config projects/textlab/config/node.yaml
```

`doctor` checks paths, ports, environments, and management access. Expect the management endpoint `127.0.0.1:30928` and `local_auth=true`.

Start the project in terminal A:

```bash
./run.sh projects/textlab/config/node.yaml
```

### Select tasks and inspect sessions with the CLI

In terminal B, select the project node's token file and run these WebSocket commands:

<!-- verify: cli-status -->
```bash
export R2R_LOCAL_TOKEN_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/r2r/token__tmp_r2r_textlab_sock"
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 status
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 list primitives
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 task list
# Verify the standalone execute() task, then result transfer between primitives.
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 run count_once --wait
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 run normalize_once --wait
```

The first three commands query the node, primitives, and tasks. The last two execute `count_once` and `normalize_once`. Expect one completed step for `count_once` and two for `normalize_once`.

`count_once` returns `count_node.result = {"count":9}`. The important results from `normalize_once` are:

```text
summary.status = COMPLETED
clean_node.result = {"text":"hello R2R"}
count_node.result = {"count":9}
```

Run the shared and composed services, wait for completion, and list the sessions:

<!-- verify: cli-finite -->
```bash
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 run normalize_shared --wait
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 run normalize_flow --wait
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 list sessions
```

![Running shared and composed services and listing completed sessions](assets/quick-reference/cli-run.png)

Both `run --wait` commands reach `COMPLETED`. `list sessions` then shows four completed sessions, including the independent `execute()` run in `count_once`. Use `--json` for structured CLI responses. Check `summary.status` and step results to establish business completion. For arbitration and continuous acquisition, observe readiness and events, then cancel the session when the application is finished.

### Execution details and contract validation (Optional)

For an execution you need to investigate, substitute the returned session ID for `SESSION_ID` and query its summary, events, and runtime structure:

```bash
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 session SESSION_ID
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 session SESSION_ID events 0 100
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 session SESSION_ID inspect
```

For offline validation before submission, export a contract snapshot from the running node, then run `lint`. The snapshot includes request, result, and service interfaces. Export it again after changing primitive declarations.

<!-- verify: contracts -->
```bash
./venv/bin/python - <<'PY_CONTRACTS'
import json
from pathlib import Path
from r2r import CapabilityClient

# Export the loaded contracts for offline lint.
contracts = CapabilityClient(socket_path="/tmp/r2r_textlab.sock").export()
Path("projects/textlab/contracts.json").write_text(json.dumps(contracts, ensure_ascii=False, indent=2))
PY_CONTRACTS
./bin/r2r_cli --locale en lint --config projects/textlab/config/node.yaml --contracts projects/textlab/contracts.json
```

### Reload or restart after changes (As needed)

After editing task YAML, run `task reload`, then start a new session to verify it. Existing sessions retain their original task definitions:

<!-- verify: reload -->
```bash
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 task reload
```

After changing a Python primitive in this guide, stop and restart the project in terminal A so new Workers load the implementation. Applications with configurable managed services can also use `StepClient` to stage instance configuration and perform a safe restart.

## 7. Call the external interfaces

### 7.1 Python SDK: start, wait, and inspect results

Create `projects/textlab/call_task.py` to execute finite tasks through the local Python SDK and check their results:

<!-- verify: sdk-call -->
```bash
cat > projects/textlab/call_task.py <<'PY'
import json
import sys
from r2r import TaskClient, SessionClient, DaemonError

# The argument selects the task; both clients connect to the same local node.
task_id = sys.argv[1] if len(sys.argv) > 1 else "normalize_once"
connection = {"socket_path": "/tmp/r2r_textlab.sock"}
tasks = TaskClient(**connection)
sessions = SessionClient(**connection)
try:
    # Retain the receipt session ID for waiting and result inspection.
    started = tasks.run(task_id)
    session_id = started["session_id"]
    report = sessions.wait(session_id, timeout=30)
    assert report["summary"]["status"] == "COMPLETED", report
    # Read business results from step events and check session status in summary.
    page = sessions.events(session_id, limit=100)
    results = {event["step_id"]: event["result"] for event in page["events"]
               if event.get("status") == "COMPLETED" and event.get("step_id")}
    if task_id == "normalize_once":
        assert results["clean_node"] == {"text": "hello R2R"}, results
    assert results["count_node"] == {"count": 9}, results
    print(json.dumps({"session_id": session_id, "results": results}, ensure_ascii=False))
except DaemonError as error:
    print(error.code, error.details)
    raise
PY
# Read the standalone execute() result, then the chained task results.
./venv/bin/python projects/textlab/call_task.py count_once
./venv/bin/python projects/textlab/call_task.py
```

The first call prints `results.count_node = {"count":9}`. The second also includes `results.clean_node = {"text":"hello R2R"}`. Both read results from real Worker step events.

The Python SDK's `TaskClient` and `SessionClient` use a local Unix socket; the CLI in this guide uses WebSocket. Both manage the same node, and the SDK reads the selected token file. For a separately authenticated application, obtain the token from the deployment's credential provider and pass `token` to the clients. Handle client connection timeouts separately from task state: retain the `session_id` after a wait timeout and continue querying. Device stopping also requires the controller's confirmation and the session's stop receipt.

**Optional: deduplicate starts and look up receipts.** Persist a business-generated `run_request_id`, pass it to `tasks.run(..., run_request_id=...)`, then query `tasks.lookup_run(run_request_id)`. The transport request ID correlates messages, the run request ID deduplicates task starts, and the session ID identifies execution.

### 7.2 External events: trigger arbitration and a shared service

Create `projects/textlab/call_interactive.py`. Once `tasks.run()` successfully returns a `session_id`, the session snapshot, events, and report are queryable. Arbitration sessions include a `SESSION_STARTED` event recording admission by the runtime. Input endpoints and services continue initializing, so the script waits for the `dialogue` input endpoint before submitting text, waits for the resulting business activity to finish, and cancels the session:

<!-- verify: sdk-event -->
```bash
cat > projects/textlab/call_interactive.py <<'PY'
import time
from r2r import TaskClient, SessionClient

connection = {"socket_path": "/tmp/r2r_textlab.sock"}
tasks = TaskClient(**connection)
sessions = SessionClient(**connection)
session_id = tasks.run("normalize_interactive")["session_id"]
try:
    deadline = time.monotonic() + 30
    # Wait for the declared input endpoint before submitting an event.
    while "dialogue" not in sessions.inspect(session_id).get("data_sources", {}):
        if time.monotonic() >= deadline:
            raise TimeoutError("dialogue input is not ready")
        time.sleep(0.1)
    # Reuse event_id when retrying the same business input.
    receipt = sessions.send_event(
        session_id, "dialogue", {"text": "  external request  "},
        event_type="r2r_msgs/msg/Prompt", event_id="textlab-request-1",
    )
    print("input receipt:", receipt)
    # Read events by cursor and find the normalize activity result.
    cursor = 0
    while time.monotonic() < deadline:
        page = sessions.events(session_id, after=cursor, limit=100)
        if page["gap"]:
            raise RuntimeError("event history gap; inspect the session before continuing")
        cursor = page["next_cursor"]
        completed = [event for event in page["events"]
                     if event.get("status") == "ACTIVITY_COMPLETED"
                     and event.get("result", {}).get("activity", {}).get("intent") == "normalize"]
        if completed:
            activity = completed[-1]["result"]
            assert activity["results"]["run"]["text"] == "external request", activity
            print("activity:", activity)
            break
        time.sleep(0.1)
    else:
        raise TimeoutError("normalization did not complete")
finally:
    # The task keeps waiting after activity completion; cancel it when this exercise ends.
    sessions.cancel(session_id)
    print("session:", sessions.wait(session_id, timeout=30)["summary"]["status"])
PY
./venv/bin/python projects/textlab/call_interactive.py
```

The input receipt confirms acceptance; `ACTIVITY_COMPLETED` carries the activity result, including normalized text at `results.run.text`: `external request`. Activity IDs are generated at runtime, so the code selects the business activity using `result.activity.intent == "normalize"`. Ordinary DAG queries use the expanded step IDs described in section 5.2. After activity completion, the session stays running for more input. The script explicitly cancels it at the end; expect `CANCELLED`.

### 7.3 WebSocket: browser and remote clients (Optional)

Browsers and applications in other languages can use the management WebSocket directly. It accepts the same management command envelope as the local SDK. Every request has a `request_id`; authentication is carried in `params.__token`. This example uses Python's `websockets` library in the client environment. The text primitives continue to use the standard SDK in their Workers.

```bash
./venv/bin/python -m pip install websockets
```

Create `projects/textlab/call_websocket.py`. It defaults to the local endpoint; remote deployments supply the URL and token through environment variables:

<!-- verify: websocket-call -->
```bash
cat > projects/textlab/call_websocket.py <<'PY'
import asyncio
import json
import os
import uuid
import websockets
from pathlib import Path


async def main():
    url = os.environ.get("TEXTLAB_WS_URL", "ws://127.0.0.1:30928")
    token = os.environ.get("TEXTLAB_TOKEN")
    if not token:
        # Read the local token file or supply remote credentials through TEXTLAB_TOKEN.
        config_home = Path(os.environ.get("XDG_CONFIG_HOME", str(Path.home() / ".config")))
        token = (config_home / "r2r/token__tmp_r2r_textlab_sock").read_text().strip()
    async with websockets.connect(url, subprotocols=["r2r-protocol"]) as ws:
        async def call(command, **params):
            # request_id correlates responses; __token carries management credentials.
            request_id = uuid.uuid4().hex
            params["__token"] = token
            await ws.send(json.dumps({"schema_version": "r2r.api.request.v1",
                                      "request_id": request_id,
                                      "command": command, "params": params}))
            while True:
                response = json.loads(await ws.recv())
                if response.get("request_id") != request_id:
                    continue
                if not response["success"]:
                    raise RuntimeError(response.get("error", response))
                data = response["data"]
                # is_final: false marks progress; keep reading for the final response.
                if isinstance(data, dict) and data.get("is_final") is False:
                    continue
                return data

        started = await call("task_run", task_id="normalize_once", params={})
        print("started:", started)
        # Use the returned session ID to poll until execution finishes.
        session_id = started["session_id"]
        for _ in range(300):
            report = await call("session_report", session_id=session_id)
            if report["summary"]["status"] != "RUNNING":
                print("status:", report["summary"]["status"])
                return
            await asyncio.sleep(0.1)
        raise TimeoutError(session_id)


asyncio.run(main())
PY
./venv/bin/python projects/textlab/call_websocket.py
```

The local example reads the current user's node token file. External applications use the deployment-provided `TEXTLAB_TOKEN` stored in controlled configuration. **Optional: remote access.** Set `network.visualization.host` in `projects/textlab/config/node.yaml` to the intended listening address, such as `192.0.2.10`, restart Daemon, and connect to `ws://192.0.2.10:30928`. Carry connections across untrusted networks through an SSH tunnel, VPN, or TLS reverse proxy.

A browser can send the same JSON envelope with its native `WebSocket` API and correlate responses by `request_id`. Preserve the returned session ID for later queries. In streaming commands, `is_final: false` marks a progress frame; continue receiving until that command's final response.

## 8. Scaffolding options and generated files

Chapters 3–5 use the interactive project menu. **Optional: commands for scripts and automation.** The following reference lists standalone scaffold options. Run them from the package root with --config projects/textlab/config/node.yaml when creating additional capabilities or tasks; reuse of an existing ID is rejected. These alternatives are independent of the main tutorial.

### 8.1 Select the primitive source template

| Capability | Scaffold option | Implementation entry | Example |
| --- | --- | --- | --- |
| Finite computation | `new primitive ID --kind execute` | `execute()` | Character counting in section 4.1 |
| Request handling | `new primitive ID --kind handler` | `serve(request, context)` | Text normalization in section 4.2 |
| Continuous acquisition | `new primitive ID --kind stream` | An `execute()` loop with bounded I/O and cooperative cancellation | [Streaming primitives](primitives/scaffolding.md) |
| Rule arbitration | `new primitive ID --kind arbiter` | `arbitrate(event, context)` | Rule arbiter in section 4.3 |
| Model arbitration | `new primitive ID --kind model-arbiter` | Model configuration and adapter | [Arbitration scaffolding](primitives/scaffolding.md#arbitration-templates) |

`--author` and `--version` record metadata, while `--summary` describes the capability. Request handlers also use `--request-schema` and `--result-channels`. Complete the generated module in `projects/textlab/primitives/python/`, run local checks, and use the full capability ID in tasks. Add `--lang cpp` for C++ source; see [C++ primitives](primitives/cpp-primitives.md) for the build flow.

To open only the primitive wizard, run `./bin/r2r_cli --locale en new primitive --config projects/textlab/config/node.yaml`. For the full project menu, use `./bin/r2r_cli --locale en project edit projects/textlab`. All options are listed by `./bin/r2r_cli --locale en new primitive --help`.

### 8.2 Select a task template

| Business structure | Scaffold entry | Review after generation | Guide section |
| --- | --- | --- | --- |
| Ordinary task or existing graph | `new task --id ID --from FILE` | `action/params`, result references, and source registration | 5.1 and 5.2 |
| Repeated calls to one service | `new task --id ID --template service` | Owner in `services` and each call's `service/request` | 5.3 |
| Multiple steps behind one service | `new task --id ID --template composed-service` | Public interface, internal steps, and result mapping | 5.4 |
| Event-driven arbitration | `new task --id ID --template arbitration` | Named arbiter, intent entry, and event settings | 5.5 |

With the standalone command, inspect `projects/textlab/config/<task_id>_tasks.yaml` and confirm its entry in `tasks.config_paths` inside `projects/textlab/config/node.yaml`. Start the node as described in chapter 6 and verify results with `run --wait` or external events. Use the optional configuration and offline checks when appropriate.

### 8.3 Verify according to the changed file

After a primitive change, run `./venv/bin/python projects/textlab/tests/check_primitives.py` and restart Daemon to load it in new Workers. After task YAML changes, run `task reload` and inspect a new session. After changing node addresses, sources, or environments, run `doctor --config projects/textlab/config/node.yaml` and restart the node. If offline validation is needed after contract changes, re-export the snapshot and run `lint --contracts projects/textlab/contracts.json` against the current capabilities.

Primitive source implements behavior, task YAML defines orchestration, and node YAML defines deployment. Checking changes in that order helps locate errors in the corresponding file. Chapter 10 collects inspection commands; the next chapter covers delivery validation.

## 9. Package and reinstall the application

This chapter completes the delivery sequence: implement primitives → local checks → task orchestration → SDK calls → packaging → reinstallation. The preceding chapters cover the first four stages. Now archive the tested source and execute it in a fresh project copy.

| Stage | Project file or command | Acceptance result |
| --- | --- | --- |
| Implement primitives | Chapter 4's `Normalize`, `Count`, and `RuleArbiter` | Request, result, and lifecycle contracts declared |
| Local checks | `./venv/bin/python projects/textlab/tests/check_primitives.py` | `Local checks passed` |
| Orchestrate tasks | The five tasks in `config/tasks.yaml` from chapter 5 | Tasks discovered and results transferred as declared |
| SDK calls | `./venv/bin/python projects/textlab/call_task.py`, `./venv/bin/python projects/textlab/call_interactive.py` | Expected text, count, and arbitration activity results |
| Package | This chapter's `pack` commands | Three primitive archives |
| Reinstall | This chapter's `install` commands and fresh-node checks | Installed implementations produce the same results |

### 9.1 Repeat checks before delivery (Optional)

If source, tasks, or configuration changed after the preceding checks, run the local checks and clients again from the package root:

<!-- verify: pre-package -->
```bash
./venv/bin/python projects/textlab/tests/check_primitives.py
./venv/bin/python projects/textlab/call_task.py
```

Expect `Local checks passed` and finite-task results containing `clean_node.text=hello R2R` and `count_node.count=9`.

### 9.2 Package the primitives

Create one archive for each primitive:

<!-- verify: package -->
```bash
mkdir -p projects/textlab/dist
./bin/r2r_cli --locale en pack projects/textlab/primitives/python/R2R_Acme_Normalize__acme.py --out projects/textlab/dist/normalize.tar.gz
./bin/r2r_cli --locale en pack projects/textlab/primitives/python/R2R_Acme_Count__acme.py --out projects/textlab/dist/count.tar.gz
./bin/r2r_cli --locale en pack projects/textlab/primitives/python/R2R_Acme_RuleArbiter__acme.py --out projects/textlab/dist/arbiter.tar.gz
```

A primitive archive contains its implementation and declarations. Application delivery also needs the node configuration, manifest, task definitions, client scripts, and dependency instructions for models or devices. Record reproducible dependencies for each selected Python environment, prepare them on the target machine, and then run the acceptance checks.

### 9.3 Install into a fresh directory and verify

First press Ctrl+C in terminal A to stop the project node and release the socket and ports used by the installed copy. In terminal B, keep the original project, copy its configuration, checks, and client scripts into a new directory, then install the primitive archives:

<!-- verify: reinstall -->
```bash
mkdir -p projects/textlab-installed/primitives/python projects/textlab-installed/primitives/cpp
cp projects/textlab/project.yaml projects/textlab-installed/
cp -R projects/textlab/config projects/textlab/tests projects/textlab-installed/
cp projects/textlab/call_task.py projects/textlab/call_interactive.py projects/textlab-installed/
./bin/r2r_cli --locale en install projects/textlab/dist/normalize.tar.gz --dir projects/textlab-installed/primitives/python
./bin/r2r_cli --locale en install projects/textlab/dist/count.tar.gz --dir projects/textlab-installed/primitives/python
./bin/r2r_cli --locale en install projects/textlab/dist/arbiter.tar.gz --dir projects/textlab-installed/primitives/python
```

The installer extracts versioned packages and keeps discovery through the original capability IDs. The copied configuration uses relative paths, and tasks resolve to the installed capabilities. This example reuses `/tmp/r2r_textlab.sock` and the same ports, so stop the original project before starting the copy.

Start the installed copy in terminal A:

```bash
./run.sh projects/textlab-installed/config/node.yaml
```

In terminal B, verify the archived implementations, SDK calls, and arbitration input:

<!-- verify: installed-checks -->
```bash
./venv/bin/python projects/textlab-installed/tests/check_primitives.py
./venv/bin/python projects/textlab-installed/call_task.py count_once
./venv/bin/python projects/textlab-installed/call_task.py
./venv/bin/python projects/textlab-installed/call_interactive.py
```

Expect the same local-check, count, and external-text results as in the development directory. Stop the installed node after verification and keep the archives and acceptance record for delivery. If multiple versions share an ID, tasks can pin `ID@version`. Replacing the same installed version requires explicit `--force`; retain the previous archives and configuration before upgrading.

### 9.4 Move the complete project (Optional)

To move the configuration, primitives, and named-environment dependency declarations together, export and import the project:

```bash
./bin/r2r_cli --locale en project export projects/textlab -o projects/textlab-project.tar.gz
./bin/r2r_cli --locale en project import projects/textlab-project.tar.gz \
  --dir projects/textlab-imported
```

Keep real secrets in the deployment's credential system. Prepare a target runtime matching the architecture, system baseline, and Python ABI. After import, review configuration, environments, and device mappings, then repeat this chapter's task acceptance checks.

## 10. Common commands and troubleshooting

These commands target the project node used in this guide. Replace `SESSION_ID` with the ID returned by the relevant run.

| What to inspect | Command or action |
| --- | --- |
| Node connectivity | `./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 status` |
| Loaded tasks | `./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 task list` |
| Discovered primitives | `./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 list primitives` |
| Results from an execution | `./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 session SESSION_ID` |
| Events and error details | `./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 session SESSION_ID events 0 100` |
| Runtime structure, services, and inputs | `./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 session SESSION_ID inspect` |
| Reload task definitions | `./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 task reload` |
| Cancel a session | `./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 cancel SESSION_ID` |
| Machine-readable output | Add `--json` to the same command |
| Deployment configuration | `./bin/r2r_cli --locale en doctor --config projects/textlab/config/node.yaml` |
| Offline contract and task checks (Optional) | Export `projects/textlab/contracts.json` as in chapter 6, then run `./bin/r2r_cli --locale en lint --config projects/textlab/config/node.yaml --contracts projects/textlab/contracts.json` |

For connection failures, inspect the WebSocket URL, Daemon process, and listening port. For `UNAUTHORIZED`, check the runtime user, target node token file, and explicit credentials. For missing capability references, check manifest IDs, author suffixes, versions, and primitive directories. For step failures, read the event error code and business message. A continuous task stays `RUNNING` after readiness; observe activity completion separately from session completion.

These three primitives process text. When replacing them with cameras, inference, or motion, keep the same contract and task invocation structure and add checks for initialization failures, disconnections, concurrency, cancellation, and resource release. Device actions also require the controller's stop acknowledgement before subsequent actions proceed.

For execution across nodes, configure [automatic primitive distribution](system/primitive-distribution.md) to acquire missing implementations. Receivers retain their capability declarations and environments; the first placement validates the installation, and later runs reuse the local release.

## 11. Reentrant computation and dynamic replicas

Use the [reentrant segmentation case](../../../r2r/examples/reentrant_segmentation/README.en.md) to start with a model-free mock and then introduce real inference. It connects menuconfig generation, compute lifecycle, scheduling declarations, public WebSocket SDK calls, retained inputs and ordered completion results.
