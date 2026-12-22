# Primitive Resources

[Handbook](../README.md) · [简体中文](../../../developer-guide/primitives/resources.md)

Use resource descriptors and a resource manager to separate files from loaded model/device objects. The package records content identity and loader options; the executing Worker's manager owns initialization, leases, and release.

A resource can be embedded in a primitive package or stored as a standalone shared bundle. `package://` resolves relative to its primitive package. A standalone `bundle://` descriptor can be read by several primitives, each with its own manager and loaded instance lifetime.

The CLI `new resource` command creates resource metadata, digests, asset registration, and integration instructions. Inspect `./bin/r2r_cli --locale en new resource --help` and choose the package directory or shared resource root explicitly. Use custom registered loaders for directory resources; built-in JSON/bytes loaders handle appropriate files.

Load a descriptor with Python `ResourceSpec.from_file` or C++ `ResourceSpec::from_file`. Register a loader with the primitive's manager and hold the resulting lease during use. Release resources according to the owning lifecycle, including partial initialization failure.

Resource import and instance binding are exposed through [ResourceClient and StepClient](../api/resources.md). Test digest/version selection, missing files, loader failure, repeated requests, and cancellation before [delivery](../deployment.md).
