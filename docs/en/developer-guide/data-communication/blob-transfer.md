# Blob and RPC Payload Transfer

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/blob-transfer.md)

Blob/RPC ports carry a finite payload by declared port identity. Set `method: rpc`, include an explicit type, and bind the producer/consumer ports in the task.

The scaffold's `--rpc-input` generates `get_blob(port=...)` examples; `--rpc-output` generates `add_return_blob(port=...)`. The port name identifies which payload a call receives or returns. Keep binary encoding, dimensions, timestamp, and other metadata in a documented shared contract.

Use a stream for continuous acquisition and a Blob for an intentionally finite handoff. For large payloads, check memory ownership, limits, lifetime, cancellation, and cross-node behavior under the target deployment.

Continue with [large-data considerations](large-data-transfer.md), [typed ports](port-types.md), and [primitive I/O](primitive-guide.md).
