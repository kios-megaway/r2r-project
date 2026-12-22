# Platform and Release Contract

Runtime ZIPs target Linux x86_64 and aarch64. Check each package's `VERSION` for architecture, source commits, and minimum glibc; match the target machine rather than inferring compatibility from a release name.

The 0.8.0 x86_64 ZIP requires glibc 2.35 or later; the aarch64 ZIP requires glibc 2.30 or later. The aarch64 package is validated on an Orange Pi device.

The 0.8.0 distribution supports Python SDK 3.9–3.12. ABI-specific Workers, interpreters, standard libraries, and dependencies must agree. The package's `ENVIRONMENTS` manifest records actual bundled/link-only versions and the selected default. Native packages require a matching ELF architecture and C++ runtime.

ROS bridge deployments additionally match their ROS distribution, Python ABI, and message packages. Studio is an optional browser interface with its own build/server dependencies. The CLI locale does not select Studio's interface language.

Source archives, wheels, Runtime ZIPs, dependency manifests, and checksums must correspond to the same pinned commit. Record actual hardware, emulation, driver, network, and test coverage when publishing validation results; these have different evidence boundaries.

See [installation](../developer-guide/system/installation.md), [environments](../developer-guide/system/environments.md), and [delivery acceptance](../developer-guide/deployment.md).
