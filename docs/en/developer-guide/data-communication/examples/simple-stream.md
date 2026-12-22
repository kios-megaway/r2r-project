# Stream Development Example

[Handbook](../../README.md) · [简体中文](../../../../developer-guide/data-communication/examples/simple-stream.md)

Use the scaffold to create a continuous producer and a bounded consumer in your project. Declare an explicit matching port type, bind the producer output and consumer input to the same task variable, and run both in a session whose lifetime covers acquisition.

1. Generate a stream primitive with the required output port and implement real data production.
2. Generate a consumer with a matching input port, bounded reads, and cooperative cancellation.
3. Bind both ports in task YAML and register its source.
4. Run the task, inspect stream metadata, and verify payload values and timestamps.
5. Slow the consumer, interrupt input, and cancel the session to check backpressure and cleanup.

Use [primitive I/O](../primitive-guide.md) and [port types](../port-types.md) for the payload contract. Inspect the [selected transport](../stream-communication.md#inspect-the-selected-transport) before measuring performance. For a fully executable finite-data project, first complete the [textlab guide](../../quick-reference.md).
