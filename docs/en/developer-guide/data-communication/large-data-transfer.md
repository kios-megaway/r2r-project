# Large Payloads

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/large-data-transfer.md)

Choose a data path according to payload lifetime. A named result is suitable for small business values; continuous frames belong on typed streams, while finite binary handoffs use Blob/RPC ports. File/resource transfer and live sensor streams have different ownership and retry behavior.

Record encoding, shape, units, frame/time basis, and maximum size as part of the producer/consumer contract. Bound memory and queue growth, test slow readers and cancellation, and measure the target transport rather than assuming a zero-copy path.

Use [Blob transfer](blob-transfer.md) for finite payload routing, [streams](stream-communication.md) for ongoing acquisition, and [resource packages](../primitives/resources.md) for versioned model/configuration files. Confirm architecture and dependency requirements during [delivery](../deployment.md).
