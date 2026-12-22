# Selecting a Content Format

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/data-format-analysis.md)

Compare formats against the workload's schema stability, binary size, language interoperability, validation requirements, and processing cost. Keep transport performance separate from encoding cost when measuring results.

A raw Bytes payload needs an explicit application contract. JSON is convenient for small structured business data. Registered typed messages suit stable sensor/control interfaces and validate field compatibility. Preserve units, frame conventions, and timestamps in every representation.

Use [port type rules](port-types.md) and verify actual behavior through [format tests](data-format-testing-guide.md). The [format overview](data-content-formats.md) links the remaining references.
