# Bounded continuous inference and Stream replay

[简体中文](README.md)

This executable reference uses a mock model and the standard library to verify request budgets, synchronized observations, action pacing, and call identity. See [R2R_Example_StreamPolicy.py](primitives/R2R_Example_StreamPolicy.py) and [test_stream_policy.py](test_stream_policy.py). A deployment project supplies real model weights, drivers, and physical stop handling.

## Requests and lifecycle

`setup()` creates the mock model and opens bound `observations` and `actions` ports. `serve()` handles one finite request; `teardown()` releases instance references. A shared instance reuses its model, while each request creates independent budgets, sequences, chunk counts, and sample sets.

| Field | Location | Meaning |
| --- | --- | --- |
| `default_max_steps` | `args` | Default when the caller omits `max_steps`; initially 6 |
| `joint_limit` | `args` | Absolute position limit shared by the six mock joints; initially 3.14 rad |
| `instruction` | Required request | Per-call instruction; a real adapter interprets it, while the mock generates deterministic small increments |
| `max_steps` | Optional request | Whole-request action budget, from 1 to 1000 |
| `chunk_size` | Optional request | Maximum actions per inference chunk; default 4 |
| `rate_hz` | Optional request | Upper bound on submission cadence; default 20 Hz |
| `observation_timeout_ms` | Optional request | Total wait for a new observation per chunk; default 100 ms |
| `max_age_ms` | Optional request | Maximum age from capture to action publication; default 500 ms |

The fixed request rejects unknown fields, and initialization names are disjoint from request names. Successful data contains `emitted_steps`, `chunks`, and `request_id`. Failures use `context.result(success=False)` and retain the actual submitted count. With `max_steps=6` and `chunk_size=4`, the two chunks submit 4 and 2 actions.

## Synchronized observation packet

Input `observations` uses `r2r_msgs/msg/Bytes`. Each packet consists of a 4-byte network-order header length, a UTF-8 JSON header, and binary RGB payload. Image offsets are relative to the payload immediately after the JSON header. A producer on the same host can construct a synchronized 1×1 RGB image and six-joint state as follows:

```python
import json
import struct
import time
import uuid


def make_observation():
    rgb = bytes([32, 128, 255])
    header = {
        "schema": "com.example.r2r.observation.v1",
        "clock_domain": "local.monotonic",
        "sample_id": uuid.uuid4().hex,
        "captured_ns": time.monotonic_ns(),
        "state": [0.0] * 6,  # joint1 through joint6, in radians.
        "image": {
            "encoding": "rgb8", "width": 1, "height": 1,
            "offset": 0, "length": len(rgb),
        },
    }
    raw = json.dumps(header, allow_nan=False).encode("utf-8")
    return struct.pack("!I", len(raw)) + raw + rgb
```

The acquisition side aligns image and joint state before packing, using a new `sample_id` for each chunk. The receiver limits packets to 4 MiB and JSON headers to 16 KiB, then checks RGB length, dimensions, offset, finite joint values, and freshness. A real acquisition adapter also checks sensor timestamp skew.

`local.monotonic` requires the same host monotonic clock. For cross-device transport, define a comparable sampling clock, synchronization error, and freshness rules in the application protocol, then update receiver checks.

## Action output

Output `actions` uses `r2r_msgs/msg/Json`; the example writes UTF-8 JSON bytes. Each action includes the fixed `arm` group, `joint1` through `joint6` order, six positions, `sample_id`, context identities, and per-request `seq` and `chunk` starting at zero.

`com.example.r2r.observation.v1` and `com.example.r2r.action.v1` identify application protocols defined by this example. R2R message types provide the outer transport contract; this implementation checks the internal protocol. To use built-in `r2r_msgs/msg/ActionChunk`, implement both endpoints against that message definition.

The entire action chunk is validated before its first submission. The code waits before publication and calculates subsequent deadlines from actual write time, preserving intervals when inference is on time or late. Reads and waits check cancellation about every 10 ms at most, but actual response time also depends on model and transport operations. A real model adapter needs bounded inference or an interruption mechanism.

The output is a stream of candidate actions. A real controller adapter must check call authorization, joint mapping, and device limits, then stop and obtain controller evidence after cancellation. Publication success means transport acceptance; this policy's `CANCELLED` result reports that it stopped publishing.

## Run the tests

From the runtime source root, run the following command. Tests automatically import the repository's standalone Python SDK and require no Daemon:

```bash
python3 examples/stream_policy/test_stream_policy.py
```

The tests call handlers through the actual SDK `PrimitiveTest`, substituting streams and a clock to assert budgets, pacing, and failure boundaries deterministically. They also verify contracts in the recommended VLA, shared VLM, and reception services, and run ordinary VLA acquisition followed by shared-instance inference.

With a configured CTest build, test both the standalone SDK and runtime Python package:

```bash
ctest --test-dir build-e2e --output-on-failure -R '^stream_policy_(sdk|python)$'
```

Continue with [primitive testing](../../../docs/en/developer-guide/primitives/testing-and-debugging.md) for task routing, real codecs, models, and hardware. See [AI primitive authoring](../../../docs/en/developer-guide/primitives/ai-authoring.md) for the generation and review sequence.
