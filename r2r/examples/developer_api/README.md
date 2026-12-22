# Public SDK example

From the R2R repository root, install the SDK and start the mock runtime:

```bash
python -m pip install ./python_sdk
build-e2e/bin/r2r_daemon examples/multi_task_runtime/config/node.yaml
```

In another terminal:

```bash
python examples/developer_api/run_demo.py
python examples/developer_api/run_demo.py --task policy_service
```

The first task is finite; the second calls a resident service. Both use the same
mock primitive. Expected prediction values are 3 and 5 respectively. The client
validates the plan, queries the lazy catalog, starts one session, follows cursor
pages and checks the terminal result. No external model or hardware is needed.

Use `--socket PATH` for another local Daemon. With local authentication, provide
the token via `R2R_DAEMON_TOKEN` from your deployment credential source. See
[the developer guide](../../docs/developer/api.md) for dynamic reception events,
resource changes and failure handling. The receiving task must declare the event
source before `send_event()` can admit events.
