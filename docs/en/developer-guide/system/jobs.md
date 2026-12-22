# Jobs and Scheduled Execution

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/jobs.md)

Jobs add persistent startup, supervision, or scheduling around task execution. The job definition determines when a task is started; each actual run still produces its own execution/session identity and results.

Inspect configured jobs with `job list`, `job status ID`, and `job history ID`. Use `job run ID` for an explicit trigger and the documented enable/disable/stop/reset commands for lifecycle management. Read `./bin/r2r_cli help` for command syntax and supply the same WebSocket credentials as other management commands.

Review scheduling, restart, and device-concurrency behavior on the target node before enabling automatic hardware work. Retain task/session receipts so retries and supervision do not become untracked duplicate actions.

See [task registry](../tasks/registry.md), [runtime lifecycle](step-lifecycle.md), and [delivery](../deployment.md).
