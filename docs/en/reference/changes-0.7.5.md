# R2R 0.7.5

Version 0.7.5 brings communication, task runtime, and Harness changes into one release. SDK, Workers, ROS bridge, and Studio use the same release version; primitive packages remain independently versioned.

## Capabilities and interfaces

Tasks support shared services, composed subflows, named arbitration, external inputs/outputs, and schema-driven request input. Python/C++ interfaces cover services, resources, messages, memory, debugging, and runtime observation. Scaffolding produces declarations, task files, and distribution materials; installed primitive versions can coexist.

Distributed execution tracks cancellation, authority transfer, and uncertain outcomes through execution identities and receipts. ROS Topic/Service/Action integration includes QoS/compatibility checks. The Zenoh 0.11 base includes R2R lifecycle/routing patches; performance claims require the measured architecture, transport, topology, and payload.

## Distribution

Architecture-specific Linux Runtime ZIPs include offline developer documentation, maintained examples, dependency licenses, component manifests, and ABI-matched Python materials. SDK minimum Python is 3.9. Startup discovers bundled Python/SDK paths, and named environments isolate their selected ABIs.

The English branch additionally provides [CLI internationalization](../developer-guide/system/cli-internationalization.md), English documentation, and English source comments. These branch changes enter release artifacts when they are committed and packaged; they do not change an already published 0.7.5 ZIP.

See the [platform contract](platform-support.md) and [developer handbook](../developer-guide/README.md).
