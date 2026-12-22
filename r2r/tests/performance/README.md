# R2R / ROS 2 communication benchmarks

The unified API suite compares R2R C++/Python and ROS 2 rclcpp/rclpy in the
same randomized matrix. Older Python-only tools and the opaque-byte transport
probe answer different questions; their results are retained as separate
historical measurements. All targets are optional and keep ROS dependencies
outside the normal R2R build.

## Unified C++ / Python primitive comparison

`run_cpp_baseline.py --languages cpp python` launches the C++ binary and
`communication_python.py` with the same message definitions, payload sizes,
concurrency, warmup counts, completion checks and resource accounting. Test both
installed RMWs. Add `--r2r-cross-language` to cover both directions between C++
and Python. Existing invocations still default to the C++ suite.

Use `--r2r-worker` for the primitive comparison. `worker_launcher.py` loads the
C++ fixture or Python primitive through the actual Worker pipe protocol and
lifecycle. Timed send/receive calls execute inside `r2r_native_worker` or
`r2r_worker`; CPU and RSS read the actual Worker PIDs, rather than the launcher.
The C++ fixture has no ROS runtime dependency. ROS endpoints use the generated
rclcpp/rclpy interfaces in their own processes. Worker startup and pipe dispatch
are excluded from communication RTT; Daemon scheduling is a separate benchmark.
The standalone host mode remains useful for isolating public SDK costs.

Build/install the optional C++ suite as below, and build the Python bridge
extension matching rclpy's interpreter (Humble uses Python 3.10). Use
`--python` to select that interpreter. From the runtime repository root:

```bash
/usr/bin/python3 tests/performance/run_cpp_baseline.py \
  --binary "$PERF_ROOT/cpp-build/communication_benchmark" \
  --r2r-build "$PWD/build" --date 2026-11-30 \
  --languages cpp python --r2r-cross-language --r2r-worker \
  --repeats 3 --samples 1000 --throughput-samples 1000 \
  --large-samples 200 --action-samples 30 --warmup 100 \
  --out "$PERF_ROOT/four-language-primary"
/usr/bin/python3 tests/performance/report_communication.py \
  --primary "$PERF_ROOT/four-language-primary" \
  --out "$PERF_ROOT/four-language-report"
```

The report includes every case's P50/P95/P99, completion rate, logical payload
MiB/s, CPU, RSS and per-repeat range in CSV. `comparison.json` evaluates fixed
rules: Python/C++ latency within 20% plus 10 µs and rate at least 80%; each R2R
language twice the better rclpy result; each R2R language within 20% of the
better rclcpp result. Reference RMWs are chosen per metric. Feedback/cancellation
cases validate complete results and are listed separately; their fixed 12 ms
and 5 ms business work cannot establish a communication speedup. These are
explicit acceptance targets, not a promise that measurements will pass.

Every response is correlated by sequence and checked for complete payload
content. Python's feedback scenario collects all required feedback before
requesting the terminal result, since Humble's rclpy removes feedback callbacks
when result futures finish. This wait is inside RTT; no server delay is added.
A missing feedback, wrong result, timeout or failed process fails the group.
Source, library, Worker binary and fixture hashes are recorded. The report
checks that measured code/binaries still match before generating conclusions.

Run a separate repeat matrix with and without CPU affinity to expose scheduling
sensitivity; do not pool those results. Ordinary R2R Topic retains Zenoh TCP,
while task Stream transport selected by the compiler is a separate path. Both
Python/C++ native RPC APIs negotiate MessagePack and same-host IPC with the
production ledger and request lifecycle. Full DDS QoS equivalence, cross-host,
ARM64, security and disk persistence need separate measurements.

## Actual Worker four-language baseline (2026-11-30)

[The four-language Worker baseline](baselines/2026-11-30-linux-x86_64-four-language-workers.json)
records 432 primary runs / 220,128 validated completions, plus 252 runs /
87,336 completions without CPU affinity. Each matrix has three repeats and no
failed attempts. R2R uses actual C++/Python primitives inside Workers; ROS uses
independent rclcpp/rclpy processes with Cyclone DDS and Fast DDS.

The acceptance targets were **not achieved across the matrix**. In the pinned
primary matrix, serial 256 B Topic P50 is 44.73 us for R2R C++ and 50.02 us for
R2R Python, versus the better ROS C++ result of 21.30 us and ROS Python result
of 103.63 us. Python Service retains a substantial gap: serial 64 KiB P50 is
878.03 us versus R2R C++ 221.74 us and ROS Python 184.67 us. The Python Worker
64 KiB Service repeat range is 306.34–893.98 us. Fixed acceptance passes are
16/42 metrics for Python versus C++ parity, 27/42 and 18/42 for C++/Python
being twice as fast as the better rclpy result, and 16/42 and 13/42 for being
close to the better rclcpp result.

The baseline includes P50/P95/P99, completion rate, logical payload MiB/s,
CPU/RSS and repeat ranges for every case. Topic uses ASCII text in
`std_msgs/msg/String`; other message types need their own workloads. R2R's
embedded interpreter is Python 3.10.18, while rclpy 3.3.22 uses Python 3.10.12.
ROS uses the installed RMW defaults with no DDS buffer/profile tuning.
Large-payload concurrency showed particularly wide DDS repeat ranges and is
reported separately from serial RTT. The earlier SDK-host measurements below
are retained as historical data and do not replace this actual Worker matrix.

A separate, alternating extension A/B uses Python 3.10.18 for both variants.
It improves 1 MiB serial P50 by about 14% and window-4 completion rate by about
32%, while regressing 64 KiB serial P50 by about 8% and rate by about 14%.
These mixed results remain in the baseline; the changes are not described as
an improvement for every workload. No new primitive configuration is needed.

## C++ SDK Topic / Service / Action baseline

`cpp/communication_benchmark.cpp` compares the public R2R C++ SDK with ROS 2
`rclcpp` / `rclcpp_action`. Both endpoints are C++, run in separate processes
on the same host, and use the same business payload and completion checks.
R2R uses `Context`, `RosBridgeClient` and `RosProvider`, backed by a standalone
host adapter calling the production Worker Zenoh bridge and native message
codecs. This measures SDK communication without Daemon startup or task dispatch.
It does not measure a deployed task graph.

Build the R2R library in Release first. From the `r2r/` repository root:

```bash
source /opt/ros/humble/setup.bash
export TMPDIR="$PWD/artifacts/performance/tmp"
mkdir -p "$TMPDIR"
PERF_ROOT="$PWD/artifacts/performance"
/usr/bin/cmake -S tests/performance/cpp -B "$PERF_ROOT/cpp-build" \
  -DCMAKE_BUILD_TYPE=Release -DR2R_SOURCE="$PWD" -DR2R_BUILD="$PWD/build" \
  -DPython3_EXECUTABLE=/usr/bin/python3 -DPYTHON_EXECUTABLE=/usr/bin/python3
/usr/bin/cmake --build "$PERF_ROOT/cpp-build" --parallel 2
/usr/bin/cmake --install "$PERF_ROOT/cpp-build" \
  --prefix "$PERF_ROOT/cpp-build/install"
/usr/bin/python3 tests/performance/run_cpp_baseline.py \
  --binary "$PERF_ROOT/cpp-build/communication_benchmark" \
  --r2r-build "$PWD/build" --out "$PERF_ROOT/cpp-baseline" --date 2026-11-30
```

The install step supplies the same `.srv` / `.action` definitions to R2R's
interface hashing and ROS's generated type support. The runner sets their
loader/search paths. Use the executable in the build directory. A sourced
ROS installation with `rclcpp_action` and `rosidl_default_generators` is needed;
available Cyclone DDS and Fast DDS RMW packages are selected by default, and
missing packages are recorded as skipped. A skipped RMW is not a successful test.

The current C++ host also negotiates structured RPC arguments, MessagePack and
Linux local RPC. Topic remains on Zenoh TCP. RPC results include
`path.rpc_transport` counters for local calls, Zenoh calls and fallback attempts;
the initial discovery is a Zenoh call. Use those counters to establish the
actual measured path. New/old hosts and Python peers retain JSON interoperability.

Source fingerprints include RPC/Topic codecs, local transport and SDK headers.
Keep historical JSON baselines intact. A run using `taskset` must apply the same
affinity to every backend and retain the runner's `cpu_affinity` manifest; compare
it separately from the default scheduler results. Build and correctness tests
should finish before collecting timed runs. No default governor or affinity
changes are made by the runner.

Default coverage:

| Case | Payload / behavior | Check |
| --- | --- | --- |
| Topic | `std_msgs/msg/String`, 256 B / 64 KiB / 1 MiB | Echo sequence and complete content |
| Service | Shared `Echo.srv`, same three payload sizes | Business response sequence and complete content |
| Short Action | Shared `Run.action`, immediate success | Goal accepted, `SUCCEEDED`, exact result |
| Action with feedback | 12 ms of work, three updates | Ordered feedback and terminal result |
| Action cancellation | 5 ms startup work, feedback, wait for cancellation | Cancel accepted, `CANCELED`, exact result |

The matched 5 ms startup work in the cancellation scenario allows the client
to register the accepted goal before its first feedback. The client waits for
that feedback before requesting cancellation. No delay is added to short Actions.
Concurrent ROS callers serialize only `async_send_goal` submission to protect
Humble's mutable per-client UUID generator; execution and waits remain concurrent.

Three repetitions, window 1 and 4, and one ROS executor thread are the default.
There are 162 process pairs if both RMWs are installed. Cases run sequentially
in a recorded, shuffled order with fresh processes and unique endpoints.
`--threads 4` selects a separate ROS executor experiment; R2R retains the
production bridge's thread model. Both endpoints use `window` business workers
for Actions. This option does not equalize total middleware thread counts.
`--rmw`, `--cases`, `--sizes`, `--windows` and `--backends` select subsets.

Small serial cases use 300 samples, windowed cases 600, Topic 1 MiB 100,
and feedback/cancellation cases 100. There are 30 warmups except five for
feedback/cancellation. Large Service sample counts are capped equally on both
backends to fit the unchanged 64 MiB R2R request ledger: 1 MiB uses 19 measured
requests and five warmups. These short Service runs support median and bounded
concurrency comparisons; their P99 values are not long-duration tail estimates.

Every result includes individual full RTTs, failures, completion rate, aggregate
client/server CPU and RSS before/after. `summary.json` reports the median and
range of each per-run statistic, without pooling percentiles. `manifest.json`
records commands, source and library hashes, ROS package versions, build cache,
loader paths, CPU affinity/load, status and skipped RMWs. Existing manifests
cannot be overwritten. Missing, duplicate, stale or corrupt responses fail the
run; a partial summary is explicitly marked incomplete. Check acceptance rules:

```bash
/usr/bin/python3 -m unittest discover -s tests/performance -p test_cpp_baseline.py
```

Interpret C++ results with their actual API costs:

- Both paths include outgoing payload construction and full returned-payload
  validation. Latency is full application RTT, including Action acceptance and
  the required feedback/cancel queries. Windowed latency starts when a caller
  begins its operation; completion rate includes caller scheduling overhead.
- R2R typed Topic uses the negotiated structured-value host ABI and native
  R2RM/CDR codecs. Old hosts/plugins retain the JSON text path. ROS uses
  generated C++ types and CDR. This compares developer-facing APIs, including
  their different internal costs. The opaque-byte probe isolates another layer.
  `--host-encoding json` forces the legacy host interface for same-build A/B;
  on RPC this also selects JSON wire encoding and Zenoh instead of local IPC.
  Payload construction, echo decoding/re-encoding and full validation remain
  identical. It does not select a raw-byte echo.
- R2R Topic uses explicit Zenoh TCP loopback. ROS uses the installed RMW's local
  transport defaults, including any available shared-memory transport.
  ROS Topic uses reliable / volatile / keep_last(10); the ordinary R2R Topic
  test does not establish complete DDS QoS equivalence.
- Native Service uses negotiated local IPC when available, otherwise Zenoh,
  and keeps the production in-memory request ledger. Action feedback is
  queried through R2R's API and delivered through callbacks by ROS. Disk
  persistence and payload security are disabled.
- CPU sums both processes and can exceed 100%. RSS is an endpoint sum, not
  unique physical memory or a sampled peak. Very short runs have coarse CPU
  accounting. Logical confirmed MiB/s counts each echoed payload once; it is
  not physical wire bandwidth or saturation throughput.
- Physical cross-host links, ARM64, multi-subscriber fanout, sustained overload,
  durability/deadline/liveliness behavior and scheduler recovery require
  separate runs. The suite does not infer those results from loopback timings.

The [optimized C++ baseline](baselines/2026-11-30-linux-x86_64-cpp-topic-optimized.json)
records the preceding Topic optimization: 162/162 passing process pairs, 43,605 validated
completions, and three repetitions of all 54 configurations on 2026-11-30
(Ubuntu 22.04, i9-14900HX, ROS Humble). Window-1 full RTT, in milliseconds;
each cell is the median across three runs of **P50 / P95**:

| Topic payload | R2R C++ | rclcpp / Cyclone DDS | rclcpp / Fast DDS |
| --- | ---: | ---: | ---: |
| 256 B | 0.065 / 0.081 | 0.038 / 0.062 | 0.030 / 0.045 |
| 64 KiB | 0.275 / 0.686 | 0.101 / 0.183 | 0.094 / 0.118 |
| 1 MiB | 2.637 / 4.577 | 2.198 / 105.074 | 2.851 / 21.862 |

Window-4 confirmed completions per second, using the same three-run aggregation:

| Topic payload | R2R C++ | rclcpp / Cyclone DDS | rclcpp / Fast DDS |
| --- | ---: | ---: | ---: |
| 256 B | 53,957.6 | 77,046.6 | 52,536.5 |
| 64 KiB | 11,058.6 | 22,781.7 | 23,709.1 |
| 1 MiB | 736.4 | 47.3 | 201.5 |

An additional 18/18 passing process pairs force `--host-encoding json`, using
exactly the same binary, libraries, payload validation and optimized CDR codec.
For 1 MiB, the structured-value host path reduces P50 from 26.782 ms to
2.637 ms (10.16 times lower) and raises window-4 completions from 72.0/s to
736.4/s. This A/B isolates the host-interface change; the earlier historical
baseline also differs in codec and benchmark validation copies.

The 1 MiB results approach the measured ROS C++ median and improve P95 and
bounded-concurrency completion rate in this environment. Small and 64 KiB
latency still lag ROS; these measurements do not establish a universal ranking.
Service and Action retain their existing request protocol and waiting strategy.
The baseline includes CPU/RSS and their regression measurements separately.

Rebuild C++ primitives with the updated SDK to select the structured-value
interface automatically on a new Runtime. Existing binaries keep the JSON
fallback. Topic wire data remains R2RM/CDR, and task configuration and
`publish()` / `receive()` calls keep their existing syntax. The optimization
adds no polling or background threads to ordinary task execution.

The previous measurement remains available for historical comparison:

The [C++ reference baseline](baselines/2026-11-30-linux-x86_64-cpp.json)
records the pre-optimization JSON-host-ABI results: 162/162 passing process pairs
and 43,605 validated completions on 2026-11-30 (Ubuntu 22.04, i9-14900HX, ROS Humble). Both RMWs completed all
three repetitions. Selected window-1 full-RTT P50 medians, in milliseconds:

| Case | R2R C++ | rclcpp / Cyclone DDS | rclcpp / Fast DDS |
| --- | ---: | ---: | ---: |
| Topic 256 B | 0.068 | 0.039 | 0.033 |
| Topic 64 KiB | 1.979 | 0.076 | 0.085 |
| Topic 1 MiB | 27.978 | 2.023 | 2.540 |
| Service 256 B | 0.170 | 0.038 | 0.043 |
| Service 1 MiB | 42.829 | 2.309 | 1.877 |
| Short Action | 0.244 | 0.327 | 0.157 |
| Feedback Action, 12 ms work | 21.729 | 12.800 | 12.661 |
| Cancellation, including 5 ms startup | 27.060 | 6.504 | 6.472 |

In that pre-optimization run, R2R's short
Action window-4 completion rate was 15,185/s versus 1,811/s (Cyclone) and
10,647/s (Fast DDS), while default typed large Topic and Service had substantial
JSON ABI / request-record overhead. C++ request waiting also polls at 20 ms.
Cyclone's 1 MiB Topic P95 was about 106 ms despite its lower median; consult
per-run tails and completion rates as well as P50. Large Service uses only
19 measured samples per repetition, as described above.

A separate four-thread ROS executor extension initially had one unassigned
Fast DDS Topic timeout. Same-case three-repeat and full 36-case reruns passed;
the failed partial matrix is preserved and excluded from the primary statistics.
The successful full four-thread rerun has only one repetition, so it remains
a diagnostic. The baseline records this observation and local evidence paths.
Keep this measured API layer separate from the Python baseline below and the
opaque-byte probe; their timings cannot establish a Python/C++ language speedup.

## Native RPC and small-message follow-up (2026-11-30)

The [RPC optimization baseline](baselines/2026-11-30-linux-x86_64-cpp-rpc-optimized.json)
records the subsequent implementation and its complete 162/162-run, 43,605-event
matrix. It also retains a 36-run equal-affinity small-message matrix, an 18-run
same-binary JSON/Zenoh Service comparison, and 36 sustained small-message runs
with 3,000 measured requests plus 300 warmup requests in each run (108,000
validated completions). Historical baselines above remain independent.

The performance goal is **not met**: small Topic and Service do not consistently
beat both ROS C++ backends. With equal CPU affinity and 3,000 samples per run,
serial full RTT in microseconds is the median of three per-run P50 / P95 values:

| 256 B case | R2R C++ | rclcpp / Cyclone DDS | rclcpp / Fast DDS |
| --- | ---: | ---: | ---: |
| topic | 28.36 / 38.70 | 17.69 / 44.19 | 19.11 / 21.56 |
| service | 37.86 / 62.66 | 21.11 / 52.65 | 20.31 / 23.61 |

Default-scheduler results have substantially higher absolute latency in this
run; they remain in the baseline with P50/P95/P99, CPU, RSS and per-repeat
min/median/max. The constrained-affinity and longer runs are separate diagnostics,
not replacements for those results. Native RPC uses an automatically negotiated
Unix stream path, while Topic remains on Zenoh TCP. The initial RPC describe
uses Zenoh; all native RPC business calls in the primary matrix used local IPC,
with zero local fallbacks. Authentication, encryption and disk persistence have
separate functional coverage and are disabled in timing.

The same-binary serial Service A/B compares JSON host ABI / JSON wire / Zenoh
with structured host ABI / MessagePack / local IPC:

| Payload | JSON / Zenoh P50 µs | Automatic P50 µs | Ratio |
| --- | ---: | ---: | ---: |
| 256 B | 280.69 | 187.42 | 1.50 |
| 65536 B | 4976.94 | 637.83 | 7.80 |
| 1048576 B | 21903.64 | 6682.70 | 3.28 |

This comparison measures the combined negotiated path. It retains request
identity/conflict checks, the production in-memory ledger, timeouts, result
queries and full payload validation. Small messages still require less generic
object allocation and fewer thread handoffs; Topic needs a separately verified
automatic local transport to remove the remaining Zenoh scheduling cost.

## C++ transport probe

This optional benchmark compares actual repository SHM and Worker Zenoh bridge
code with the ROS 2 `rclcpp` path installed on the machine. It is not part of
CTest and does not add a ROS dependency to the normal R2R build.

Build R2R first, then build this standalone target. Do not rebuild the shared
R2R library while the benchmark is running.

```bash
source /opt/ros/humble/setup.bash
R2R_SOURCE="$PWD"
R2R_BUILD="$PWD/build"
export TMPDIR="$PWD/artifacts/performance/tmp"
mkdir -p "$TMPDIR"
/usr/bin/cmake -S tests/performance -B "$PWD/artifacts/performance/transport-build" \
  -DCMAKE_BUILD_TYPE=Release \
  -DR2R_SOURCE="$R2R_SOURCE" -DR2R_BUILD="$R2R_BUILD"
/usr/bin/cmake --build "$PWD/artifacts/performance/transport-build" --parallel 2
export LD_LIBRARY_PATH="$R2R_BUILD/lib:$LD_LIBRARY_PATH"
/usr/bin/python3 tests/performance/run_transport_probe.py \
  --binary "$PWD/artifacts/performance/transport-build/transport_probe" --out "$PWD/artifacts/performance/transport-continuous.json"
/usr/bin/python3 tests/performance/run_transport_probe.py \
  --binary "$PWD/artifacts/performance/transport-build/transport_probe" --out "$PWD/artifacts/performance/transport-sparse.json" \
  --sizes 64 --samples 100 --interval-us 10000
```

Run commands from the `r2r/` repository root. The runner needs ROS's
`ament_index_python`; the example uses the system Python matching this ROS
installation. It selects available Cyclone DDS / Fast DDS RMW packages and
records unavailable ones as skipped. Each run uses unique topics and a separate
ROS domain (173 by default); it terminates only the peer processes it starts.

- `shm`: two processes, actual `ShmRingBuffer`, opaque byte payloads.
- `zenoh`: two processes, actual `WorkerZenohBridge`, explicit TCP loopback
  connection, no R2R payload encryption, opaque byte payloads.
- `ros`: two processes, `UInt8MultiArray`, reliable / volatile QoS, depth 10,
  the installed RMW implementation, `ROS_LOCALHOST_ONLY=1`.
- `ros_intra`: one process, two nodes, intra-process communication enabled,
  unique ownership moved through publish/subscribe; one executor thread and the
  initiating thread, with condition variable notification.

The ring and bridge `.cpp` files compile in Release, even if the main R2R build
uses a different optimization level. Supporting functions still come from the
existing `libr2r_core.so`; record its build mode too. ROS libraries use their
existing installation settings.

Each exchange sends one message and waits for its echo. The sequence and full
returned payload are validated inside the RTT interval. After 100 warmups, the
probe records RTT / 2 with `steady_clock`, reporting mean, p50, p95 and p99.
64 B / 4 KiB use 1000 measured exchanges by default, 1 MiB uses 250. Three
independent repetitions are performed per case.

RTT / 2 is a comparison metric, not a measured one-way latency. Processes are
not CPU pinned; scheduler, frequency scaling, other machine load and DDS
configuration affect results. The sparse case sleeps before each send and
measures only the exchange latency, exposing idle receiver wakeup cost.
`sequential_payload_mib_s` is a stop-and-wait logical payload rate, not maximum
bandwidth. Intra-process ownership transfer does not move the payload bytes,
so its logical payload rate must not be interpreted as memory/network bandwidth.
`initiator_cpu_s` covers only the initiating process, not total peer CPU.

R2R passes opaque bytes while ROS uses typed serialization. No R2R daemon,
Worker task dispatch, Python execution, R2RM/CDR envelope, security comparison,
network between physical machines, fanout or sustained overload is included.
This probe supports a transport-path assessment, not a framework-wide speed
ranking. All runtime performance changes require separate benchmarks and
correctness / Worker-crash regression tests.

## End-to-end task startup (Python Worker)

After building R2R, measure a cold first *task* in each fresh daemon and warm
subsequent tasks on its one prestarted Python Worker (no ROS dependency):

```bash
export TMPDIR="$PWD/artifacts/performance/tmp"
mkdir -p "$TMPDIR"
python3 tests/performance/benchmark_task_startup.py --build build \
  --cold 3 --hot 5 --out "$PWD/artifacts/performance/task-startup.json"
```

The script detects the embedded Worker's `PYTHONHOME` from `ldd` and its matching
Python interpreter (`--python-home` can override it); this is necessary if the
system default `python3` differs from the binary's linked libpython. It uses
unique ephemeral ports and directories. `client_terminal_observed_ms` includes
`inject_plan` RPC and polling `list_sessions` every 5 ms. The daemon and Worker
are started *before* timing, while the primitive's first import is inside the
first sample; `client_accept_ms` isolates the synchronous validation portion.
`journal_step_runtime_ms` is the daemon-side step event interval, not a
same-clock cross-node measurement. Keep input/environment consistent across
runs, and do not compare these times directly with a ROS 2 topic publish.

To recheck 64 B sparse Zenoh latency under a repeatable two-CPU affinity set
(use two cores available to your process; this does not fix CPU frequency):

```bash
source /opt/ros/humble/setup.bash
/usr/bin/cmake --build "$PWD/artifacts/performance/transport-build" -j2
export LD_LIBRARY_PATH="$PWD/build/lib:$LD_LIBRARY_PATH"
/usr/bin/taskset -c 0,1 /usr/bin/python3 tests/performance/run_transport_probe.py \
  --binary "$PWD/artifacts/performance/transport-build/transport_probe" --out "$PWD/artifacts/performance/zenoh-pinned.json" \
  --modes zenoh --sizes 64 --samples 300 --repeats 5 --interval-us 10000
```

Run the probe only *after* the main library build finishes; never relink the
shared library while CTest or transport probes execute. Pinning alone is not
an apples-to-apples comparison against earlier unpinned baselines.

## Python SDK Service / Action / Topic baseline

`benchmark_ros_compatibility.py` measures sequential, application-confirmed RTT
for native ROS, native R2R, ordinary ROS bridging and managed Topic RPC reads.
It uses separate local processes. Native R2R uses `RosProvider` and the Python
Zenoh extension over explicit TCP loopback; it does not run the Daemon or task
scheduler. The Service workload is AddTwoInts; the Action accepts and completes
an order-2 Fibonacci goal with `[0, 1]`, without feedback or cancellation.
Topics echo String payloads of 256 B, 64 KiB and 1 MiB.

`benchmark_ros_throughput.py` measures application-confirmed completion rate
with a bounded outstanding window. It covers native ROS, native R2R and ordinary
bridging. It validates sequence IDs and full Topic payloads. Managed Topic
history/RPC is currently covered by the sequential suite only.

Build the standalone bridge extension in Release before measuring. Run these
commands from the `r2r/` repository root, with a system Python matching ROS:

```bash
source /opt/ros/humble/setup.bash
export TMPDIR="$PWD/artifacts/performance/tmp"
mkdir -p "$TMPDIR"
/usr/bin/cmake -S . -B "$PWD/artifacts/performance/release" -DCMAKE_BUILD_TYPE=Release
/usr/bin/cmake --build "$PWD/artifacts/performance/release" \
  --target r2r_bridge_zenoh_py310 -j2
export R2R_BRIDGE_EXT_DIR="$PWD/artifacts/performance/release/bridge"
export RMW_IMPLEMENTATION=rmw_cyclonedds_cpp
/usr/bin/python3.10 tests/performance/run_ros_baseline.py \
  --date 2026-11-30 --out "$PWD/artifacts/performance/python-baseline"
```

The runner executes three repetitions sequentially, alternating latency and
throughput suites. Defaults are 300 RTT samples per case, 600 throughput
completions (200 for 1 MiB), 30 warmups and window 4. Each repetition contains
18 latency and 15 throughput cases. It sets ROS_LOCALHOST_ONLY=1 and ROS domain
173 (`--domain` selects another domain). Use a separate domain for other ROS
workloads. Each suite stops only the subprocesses it starts. Output includes
per-sample RTTs, per-run logs, a manifest and a summary with medians and ranges
of per-run statistics. It refuses to overwrite an existing manifest.

The manifest records source HEAD, dirty status, Python source hashes, the
extension hash and linked libraries, compiler flags where available, machine
identity, CPU affinity and load. A dirty worktree is fingerprinted rather than
presented as the named Git release. The runner records both the chosen date
label and the host clock. `--date` changes the label only. Use the same binary,
source, affinity and system load when comparing changes. Isolate CPUs and fix
power settings separately if the target environment requires that control.

Interpret the metrics with these boundaries:

- All reported latency is full RTT. Service ends at the business result; Action
  ends at terminal result, including goal acceptance. These are not one-way
  network or real-time scheduling measurements.
- Sequential Topic RTT pre-encodes the outgoing frame and includes receiving,
  CDR deserialization and full payload validation. The throughput suite also
  includes outgoing serialization and, for R2R, R2RM framing on every send.
  Compare implementations within the same suite, rather than subtracting
  latency metrics between the two suites.
- Windowed Service/Action latency starts when a thread-pool worker begins the
  call. Completion rate includes application scheduling overhead. Topic RTT
  starts before serialization, and can include other frames queued ahead.
- `confirmed_payload_mib_s` counts the logical payload once per successful
  echo, excluding headers. The echo travels both directions. This is neither
  unidirectional link saturation nor physical wire bandwidth.
- ROS Topic uses reliable / volatile / keep_last(10). The ordinary R2R echo
  uses explicit application confirmation; this is not a test of complete DDS
  QoS equivalence. No message loss was observed only when every expected ID
  was received; timeouts or validation failures fail the run.
- CPU aggregates the participating processes and can exceed 100% across cores.
  RSS is the sum of process RSS, not unique physical memory or a sampled peak.
- These tests exclude persistence to disk, payload security, cross-host links,
  shared-memory transport, fanout and long-running overload. Tiny mock Action
  completion does not cover feedback, cancellation or long robot actions.

For diagnostic timing, run the sequential suite separately with `--profile`;
use `--raw-samples` to preserve samples. Profiling is off by default and must
remain off for an acceptance baseline. `--roles r2r bridge` can omit managed
Topic diagnostics (native ROS is always measured). `--ros-threads` controls the
ROS echo server's MultiThreadedExecutor thread count, with a default of 4.
The ROS bridge uses its production executor by default. Use `--bridge-threads`
in the sequential suite to compare executor settings separately. Run without
Python `-O` to keep payload and business-result assertions active.

The x86_64 Release reference summaries include source and binary fingerprints
for the [original run](baselines/2026-11-30-linux-x86_64.json) and the
[run with the transport and bridge optimizations](baselines/2026-11-30-linux-x86_64-optimized.json).
The optimized run includes single-run window 1 and 8 results alongside the
three-run window 4 baseline.

Long matrices can use `--retries 1` to restart a failed case once in fresh
processes. All implementations use the same retry budget. Initial failures,
commands and logs remain in `manifest.failed_attempts`; reported latency/rate
statistics describe successful attempts. A failure still makes overall release
acceptance fail even if the retry completes.

`--resume --retries 1` continues a stopped, failed matrix in the same output
directory. It preserves completed measurements and snapshots the previous
manifest. Resume verifies timed source, SDK/Worker/library hashes, workload,
CPU affinity and ROS versions. Only collection-control revisions to the runner
may differ; old/new runner hashes are recorded. It never silently replaces a
failed measurement or restarts completed cases.

四语言报告中的 Python Topic 使用生产 Worker 的自动编解码选择，与普通原语行为一致：结构哈希相同的平面标量类型共用原生 CDR，发送帧由原生缓冲持有；复杂类型与兼容路径使用 Python 通用编解码。`test_python_native_topic.py` 验证字节一致、类型/哈希检查、Python 独立注册类型、帧所有权及发送失败时不重试。


Topic 路径优化验证同时覆盖 Python/C++ 真实 Worker、256 B／64 KiB／1 MiB、窗口 1／4，并在独立进程中重复测量。每次生产路径变更使用新的结果目录，保留修改前基线、源码指纹、失败尝试和逐条完成记录。吞吐结果须同时核对丢失、重复及接收队列统计，发送 API 返回成功不能替代端到端完成检查。

Worker 数据发送队列的默认容量为 16 个批次，显式配置可覆盖；原语接收队列和拥塞丢弃策略分别保持其约定。比较默认配置与显式配置时应记录发送队列容量，并报告 CPU、RSS、尾延迟及轮间范围。普通 Topic 的 Zenoh TCP 与任务端口的 SHM 分开统计。


## Topic Worker optimization baseline

The [Topic optimization baseline](baselines/2026-12-01-linux-x86_64-topic-optimized.json)
records the final production code with 144/144 process pairs and 48,000 validated
round trips, including Python↔C++ endpoints. A separate final-code stress matrix
completed 24/24 pairs and 72,000 round trips: 64 KiB / 1 MiB, windows 4 / 8,
3,000 samples per pair, three independent repeats for each R2R language.
Both matrices had zero failed attempts and zero retries.

Short measurements showed substantial variation on this host. An additional
matrix applied the same longer workload to all six implementations: 500 warmup
round trips, 3,000 measured round trips, window 1, three independent repeats.
It completed 36/36 pairs and 108,000 round trips. P50 values below are the medians
of the three per-process P50s, in microseconds.

| Implementation | 256 B | 64 KiB |
| --- | ---: | ---: |
| R2R C++ | 28.47 | 88.97 |
| R2R Python | 46.89 | 119.25 |
| ROS C++ / Cyclone | 18.36 | 65.78 |
| ROS C++ / Fast DDS | 22.52 | 56.93 |
| ROS Python / Cyclone | 107.01 | 172.30 |
| ROS Python / Fast DDS | 101.09 | 159.64 |

The original short matrix remains in the baseline: its R2R C++ 256 B P50 was
80.86 µs, and a separate five-repeat short measurement ranged from 28.48 to
92.25 µs. The longer workload is recorded separately and does not overwrite
these observations. Removing CPU affinity also produced variation; the evidence
does not isolate a specific scheduler or transport cause.

For 1 MiB, the final short matrix measured R2R C++ at 1,410.08 µs and R2R Python
at 2,002.54 µs, versus 2,520.20 µs and 2,343.80 µs in the pre-change matrix.
ROS C++ measured 3,588.18 µs with Cyclone and 1,099.38 µs with Fast DDS;
Fast DDS per-repeat P50 ranged from 713.32 to 2,407.99 µs. Consult P95/P99,
completion rate, CPU/RSS and repeat ranges in the JSON alongside these medians.

The fixed performance goals remain unmet. The longer workload confirms lower
latency than ROS Python for these small and medium String messages, while the
remaining Python/C++ difference and ROS C++ gap need further work. Measurements
use real R2R Workers, Zenoh TCP loopback, ROS Humble rclcpp/rclpy, and CPUs
4/6/8/10. Full payload construction and validation are timed. ROS uses
reliable/volatile/keep_last(10); ordinary R2R Topic queue and congestion semantics
differ. These results cover same-host ASCII String traffic.

The implementation reserves CDR string capacity including the NUL byte, scans
ASCII in 32-byte blocks, combines lazy declaration and publish lookup, and
reuses Python large-frame storage with at most 4 MiB of idle cache. Ordinary
C++ encoding retains its own entry point. Frame ownership, UTF-8, schema and
boundary checks remain active. No new callback thread or busy polling is added.
The earlier timeout diagnostics and intermediate regressions remain recorded in
the baseline; all measured sources and binaries were fingerprinted against the
final code.


## Topic argument and decode follow-up (2026-12-01)

The follow-up keeps the public primitive API and R2RM/CDR wire format. C++ uses
stack-borrowed operation arguments when the host advertises support; the host
reads the common Topic envelope directly. Complete ordinary Python dictionaries
enter the native scalar encoder without constructing an intermediate message.
Encoding still validates fields and values, and missing fields use the reference
message defaults. Errors after a send are never retried by the SDK.

C++ single-string messages from 8 KiB and Python scalar messages with at least
128 KiB of string data can reuse encoding storage. The process caches at most
two idle buffers, each capped at 2 MiB; active frames own independent snapshots.
Only checkout/return holds the cache lock. The C++ buffer is returned after the
synchronous send; Python frames retain their storage until all readonly views
are released. Oversized allocations are released. This avoids locks during
encoding or transport and bounds idle retention to 4 MiB.

The native Python CDR decoder constructs owned Unicode directly from a borrowed
frame. CPython's strict UTF-8 decoder performs validation and construction in one
pass; frame boundaries, NUL termination, type name and schema hash are checked
beforehand. Native C++ plugin receivers retain validation before callback entry.
The five-repeat decode probe alternates native/reference paths for ASCII and
multibyte strings; it measures decoding only, independently of communication RTT.
The rejected version scanned UTF-8 twice and regressed multibyte strings. The
final tests cover illegal encodings at 256 B, 64 KiB and 1 MiB, truncation,
owned results, and readonly frame lifetime.

[The final follow-up baseline](baselines/2026-12-01-linux-x86_64-topic-hot-path.json)
records 144/144 completed groups and 316,800 validated round trips. One C++
1 MiB/window-4 group timed out on its first attempt and passed a fresh-process
retry. All implementations had the same one-retry allowance; the original
failure remains recorded and the overall acceptance remains unmet. Earlier
stages also retain their C++ and Python large-frame timeout records.

Serial P50 values are medians across three repeats (microseconds):

| Implementation | 256 B | 64 KiB | 1 MiB |
| --- | ---: | ---: | ---: |
| R2R C++ | 28.24 | 93.16 | 1,593.06 |
| R2R Python | 50.19 | 116.42 | 2,191.36 |
| ROS C++ / Cyclone | 18.21 | 68.44 | 1,883.39 |
| ROS C++ / Fast DDS | 20.24 | 61.32 | 1,123.41 |
| ROS Python / Cyclone | 119.98 | 187.53 | 5,215.83 |
| ROS Python / Fast DDS | 116.29 | 184.86 | 10,529.28 |

The same matrix records P95/P99, completed round trips/s, logical MiB/s,
CPU/RSS, both cross-language directions and per-repeat ranges. Small/medium
messages use 3,000 samples per group, large messages 600, with 500 warmups,
windows 1/4 and CPUs 4/6/8/10. Comparisons to earlier matrices reflect different
measurement times and, for large messages, sample counts. Service was checked
separately as a 24-group/2,072-request regression with no failed attempt.
Four C++ suites, 36 Python tests and seven native integration segments passed.
Earlier baselines retain their original results and are separate workloads.

## Topic 超时修复与发送策略（2026-12-01）

逐条校验的通信基准默认在 R2R 两端通过 `advertise(topic, "block")` 显式设置发送反压。
运行器使用 `--topic-congestion block`，结果及 manifest 的 `expected.topic_congestion`
记录实际选择。`--topic-congestion drop` 用于实时流策略的对照实验；原语省略
`advertise()` 时仍采用 `drop`，已有实时任务的发送路径和接收队列保持原来的行为。
ROS 对照继续使用 reliable / volatile / keep_last(10)，完整 DDS QoS 的等价性单独验证。

此前使用默认 `drop` 的大消息回显测试，在发送队列拥塞时会合法丢弃样本，而客户端仍
等待全部序号，最终表现为超时。一次诊断记录中服务端接收并提交回显 3501 条，
客户端收到 3500 条，缺失序号 2407，两端接收队列丢弃计数均为 0；诊断库捕获到
发送首批次资源等待期限到达后的丢弃。新的逐条确认基准显式选择发送反压，测试数据
继续逐条校验，并以无重试运行作为验收依据。

超时错误包含未完成序号及发送、完成数，并附接收队列统计。设置
`R2R_BENCHMARK_DIAGNOSTICS=1` 时，服务端退出前还输出收取与回显计数、最后序号。
该诊断会增加每条消息的检查工作，性能测量时保持关闭。Worker 就绪文件使用同目录
临时文件加原子替换发布，确保运行器读取完整的 PID 记录。

以前的基线文件保留原始策略和测量结果。比较新旧数据时同时记录策略；对失败组的
重试通过不能作为无丢失验收。

## Export a public baseline

Keep raw manifests in the build output for resume. Export a separate copy for
publication with `python3 tests/performance/export_baseline.py RAW.json PUBLIC.json --workspace /path/to/r2r-project`.
`${WORKSPACE}` identifies paths relative to that workspace, including paths in
command arguments, environment fields and library fingerprints. The exporter
reports personal paths outside the workspace for review.
