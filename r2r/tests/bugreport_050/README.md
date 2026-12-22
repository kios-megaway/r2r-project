# R2R 0.5.0 bug report regression

Fixtures originate from the user's 2026-10-08 bug report. Only minimal node/task
configurations and the four standard-library probe primitives are vendored;
no historical logs, report instructions or credentials are executed.

From the parent repository:

```bash
/usr/bin/cmake -S r2r -B r2r/build-e2e -DPython3_EXECUTABLE=/usr/bin/python3.10
/usr/bin/cmake --build r2r/build-e2e --target r2r_daemon r2r_cli r2r_worker -j2
python3 tests/bugreport_050/reproduce.py \
  --runtime r2r/build-e2e --python-home /usr/local \
  --output test_reports/bugfix-new-run --assert-fixed
```

`--python-home` must match the actual embedded CPython library's standard library
prefix (on this workstation `/usr/local`; this is not a universal default).
For a packaged runtime pass its package directory to `--runtime` instead.
`--archive /path/r2r_bugreport.tar.gz` can replay the original attachment instead
of the vendored minimal fixtures.

The output directory must not exist. Every case starts fresh daemons and four
Workers per node. Output contains node configuration, process IDs, daemon logs,
journals, probe files, binary hashes and JSON result/summary files. The harness
stops only the process groups it owns. The deadlock case allows gdb attachment
only to its own daemon, without changing the system ptrace policy.

`--assert-fixed` checks **bytes, SHA-256, input provenance, cancellation markers,
remote session state, and WebSocket latency**, not merely task status. It exits
nonzero on a failing assertion and preserves evidence.

Extra cases:

```bash
python3 tests/bugreport_050/reproduce.py \
  --runtime r2r/build-e2e --output test_reports/bugfix-extra-new --assert-fixed \
  --cases b1_repeat b2_boundary b5_remote_chain b7_active_cancel \
          b8_concurrent b9_disconnect b10_unix_list_tasks
```

- `b1_repeat`: eight sequential early-start tasks without restarting the cluster.
- `b2_boundary`: 0, 64 KiB, 512 KiB, 1 MiB−1, 1 MiB, 1 MiB+1, 4 MiB.
- `b5_remote_chain`: remote producer emits and releases a local consumer.
- `b7_active_cancel`: coordinator **and** executor cancellation while work runs.
- `b8_concurrent`: four unique sessions, all with physical step ID `s`.
- `b9_disconnect`: 300-second wait abandoned by client, 35 abandoned waits,
  wait-until, Unix-origin signal, and two-node rendezvous.
- `b10_unix_list_tasks`: array response preserves its schema and daemon stays alive.

Remote replay requires a preconfigured SSH connection and a compatible runtime:

```bash
python3 tests/bugreport_050/reproduce.py \
  --runtime r2r/build-e2e --output test_reports/bugfix-remote-new --port 32600 \
  --remote-host megaway@192.168.20.187 --local-ip 192.168.20.190 \
  --remote-ip 192.168.20.187 --remote-root /tmp/owned-test-root \
  --remote-runtime /tmp/owned-test-root/package \
  --ssh-control '/tmp/r2r-fix-ssh-%r@%h:%p' --assert-fixed \
  --cases b1_startsig b2_bigblob b3_port b4_emit_remote b5_remote_chain \
          b6_race_xnode b7_remote_session b7_active_cancel b8_cancel_sticky
```

Each run uses unique **groups and UUIDs**, not only unique ports: Zenoh multicast
can discover daemons from other runs. Do not run legacy unisolated harnesses
concurrently. No password belongs in this repository.
