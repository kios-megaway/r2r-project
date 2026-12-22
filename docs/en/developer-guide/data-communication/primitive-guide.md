# Data I/O in Primitives

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/primitive-guide.md)

Declare port names, concrete types, and transport methods in the spec before using the port APIs. The scaffold can generate input/output examples for Stream and Blob declarations.

```python
# Port names must match the primitive's declared spec.
inp = self.get_input_stream("frames")
item = inp.read(timeout_ms=200)
if item is not None:
    # Process the message according to its declared payload type.
    process(item)
```

In a continuous loop, use bounded reads and cooperative cancellation. Bytes ports return bytes; structured ports return their typed message representation; timeout returns `None`. Write real payloads through an output stream and respect its declared type.

For finite Blob input, use `get_blob(port=...)` or the supported data accessor. Bind returned data to a declared output port with the Blob result API. Avoid using one global unqualified Blob slot when a primitive has several named ports.

Task configuration supplies the concrete port bindings. Inspect runtime metadata to confirm the actual producer, consumer, and transport. Continue with [task bindings](task-configuration.md), [Stream](stream-communication.md), and [Blob](blob-transfer.md).
