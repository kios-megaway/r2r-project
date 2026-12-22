# Application Testing and Delivery

[Handbook](README.md) · [简体中文](../../developer-guide/deployment.md)

Use [quick reference chapter 9](quick-reference.md#9-package-and-reinstall-the-application) as the executable delivery checklist. It packages three tested primitives, installs them into a fresh project directory, starts a new node, and repeats local, SDK, and arbitration checks.

## Acceptance sequence

1. Validate contracts and business behavior locally, including invalid input and cleanup.
2. Run the task graph in real Workers and assert named results.
3. Call the same tasks through the application interface and inspect failures/timeouts.
4. Package implementations with their identity/version metadata and assets.
5. Install into a fresh directory with node configuration, manifests, task sources, and client scripts.
6. Recreate dependencies on the target architecture/Python ABI and repeat the same acceptance checks.

Keep node configuration, task definitions, resource descriptors, dependency requirements, versioned primitive archives, and verification records together. Primitive archives contain capability implementation/declarations; they are one part of the application delivery material.

## Devices, models, and concurrency

Test initialization failures, missing resources, input disconnection, concurrent callers, cancellation during I/O, and teardown after partial startup. Reused service owners need request/result correlation tests. Separate sessions need device-authority and resource-contention checks.

A client timeout or missing acknowledgement is uncertain execution evidence. Query the original start/invocation identity before retrying physical work. Confirm stopping through both runtime receipts and the controller before allowing dependent motion.

Retain the previous archives and configuration for a deliberate rollback. Provision credentials on the target rather than embedding them in public project exports. Continue with [installation](system/installation.md), [resources](primitives/resources.md), and [troubleshooting](system/troubleshooting.md).
