# Data Content Formats

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/data-content-formats.md)

A transport moves messages; a content format defines what the bytes mean. Declare a registered type and document binary encoding, field names, units, coordinate frames, timestamps, and array/image layout where applicable.

Bytes ports carry application-defined bytes. Json ports carry supported JSON structures. Registered message types provide structured fields and validation. Choose one contract shared by producers and consumers, including Python/C++/ROS participants.

Continue with [port types](port-types.md), [format analysis](data-format-analysis.md), [support status](data-format-implementation-status.md), [testing](data-format-testing-guide.md), and [primitive usage](using-data-formats-in-primitives.md).
