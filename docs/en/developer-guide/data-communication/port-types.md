# Port Types and Payload Contracts

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/port-types.md)

Declare a concrete type for every input/output port. A missing `type` is a validation error. An empty input/output list is valid. CLI port options that omit a type generate an explicit `r2r_msgs/msg/Bytes` type in the spec.

| Port type | Python payload | Typical use |
| --- | --- | --- |
| `r2r_msgs/msg/Bytes` | `bytes` | Binary frames or application-defined encoding |
| `r2r_msgs/msg/Json` | Supported JSON dictionary/list values | Structured application messages |
| Registered ROS-compatible type | Generated message object or compatible dictionary | Typed sensor/control messages |

`method: stream` declares continuous message transport. `method: rpc` declares Blob/RPC routing by port. Match producer and consumer type/encoding conventions and describe units, coordinate frame, timestamp basis, shape, and binary layout where relevant.

Use `./bin/r2r_cli msg list`, `msg show TYPE`, and `msg check` to inspect available definitions. Put custom messages under the project's `msgs/<pkg>/msg/*.msg` and register them through the supported build/runtime flow.

`r2r_msgs/msg/Bytes` and `r2r_msgs/msg/Json` describe payload forms. Applications define and validate internal protocol identities, image offsets, synchronized timestamps, and action limits. The stream policy example uses custom protocol `com.example.r2r.action.v1`; built-in `r2r_msgs/msg/ActionChunk` instead follows its structured message definition. See the [continuous policy reference](../../../../r2r/examples/stream_policy/README.en.md) for implementation and boundary tests.

Typed streams validate writes and raise `PortTypeError` on incompatible structured data. Test payload boundaries and target-language serialization before integrating a device. Continue with [primitive I/O](primitive-guide.md) and [format testing](data-format-testing-guide.md).
