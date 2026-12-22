# Using Data Formats in Primitives

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/using-data-formats-in-primitives.md)

Declare the type and method on each port, obtain the port by its declared name, and process the representation required by that type. Bytes uses bytes; structured messages use their generated object or supported dictionary representation.

Keep conversion at an explicit boundary when adapting a library-specific object, such as a camera buffer or model tensor. Document copies and ownership, validate shape/size, and preserve units and timestamp meaning across the conversion.

Use bounded I/O and cooperative cancellation, then release resource leases and device buffers on every exit path. Verify the same conversion locally and in a real Worker before optimizing it.

See [port types](port-types.md), [primitive I/O](primitive-guide.md), and [format testing](data-format-testing-guide.md).
