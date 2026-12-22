# Testing Data Formats

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/data-format-testing-guide.md)

Test both the declared schema and the actual encoding/decoding path. Keep sample payloads small enough for assertions and include representative maximum-size inputs for performance/memory checks.

Cover correct payloads, wrong types, missing fields, boundary values, malformed bytes, empty data, timeout/no-message behavior, and Python/C++ interoperability where used. For images/arrays, assert shape, byte count, channel ordering, units, and timestamp interpretation.

Run local checks first, then real Worker transport tests under the target topology. Add slow consumers, fan-out, disconnection, cancellation, and cleanup checks for continuous streams.

Continue with [primitive I/O](primitive-guide.md), [transport inspection](stream-communication.md#inspect-the-selected-transport), and [application delivery](../deployment.md).
