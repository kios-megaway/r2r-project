# Data Format Support and Validation

[Handbook](../README.md) · [简体中文](../../../developer-guide/data-communication/data-format-implementation-status.md)

Use the current type registry, primitive validator, and target Worker as the authority for supported formats. The presence of a format name in a design document does not establish that a deployed package can encode/decode it.

Inspect available definitions with `msg list/show/check`, validate both producer and consumer declarations, and run a representative payload through the target Python/Native/ROS path. Check structured dictionary validation and binary size limits explicitly.

See [port contracts](port-types.md), [format tests](data-format-testing-guide.md), and [delivery](../deployment.md) before publishing a compatibility claim.
