# Choosing a Data Mechanism

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/overview.md)

Use a named result when one finite step returns a small value consumed downstream. `${steps.clean.result.text}` both selects that value and creates its graph-version-2 data dependency. A shared-service call exposes its own result under the caller's step identity.

Use typed Stream ports for continuous messages such as camera frames. Use Blob/RPC ports for finite payloads passed by declared port name. Use a data source when several activities need an event/snapshot consumption policy. Use signals to express conditions instead of carrying bulk business data.

With scheduled Stream replicas, the aggregator distributes frames across workers and publishes results on the same output channel. `execute()` can consume frames continuously, and `serve()` can read one or more frames when a caller sends a service request. Both use the same typed port API. Choose `ordered` to publish results in admission order, and use source frame IDs to detect gaps after a timeout or queue overflow. See [Scheduling and replicas](../../../../r2r/docs/developer/scheduling-runtime.en.md#4-replicate-a-continuous-stream-service).

A composed service maps internal results to a public interface; callers need only the request/result contract. External events enter through declared interaction inputs and produce receipts and activity results with separate identities.

After choosing the mechanism, specify the [data type](port-types.md), [producer/consumer API](primitive-guide.md), [task bindings](task-configuration.md), and [transport requirements](transport-layers.md). The [quick reference graph](../quick-reference.md#52-step-graph-normalize-text-before-counting) demonstrates internal result transfer without a stream.
