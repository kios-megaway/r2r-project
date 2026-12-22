# Installation and Compatibility

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/installation.md)

Choose the Runtime ZIP for the target Linux architecture, or build a pinned source commit. The ZIP includes Daemon, ABI-specific Workers, Python, offline wheels, and the SDK. A standalone SDK wheel supplies primitive interfaces and management clients; it does not replace Daemon/Workers.

Check `uname -m`, `getconf GNU_LIBC_VERSION`, and the package `VERSION` before installation. Match architecture, minimum glibc, Python minor version/ABI, and device/model dependencies. A newer host Python alone does not establish Worker compatibility.

Follow [quick reference chapter 1](../quick-reference.md#1-install-the-runtime-and-sdk) for extraction and `./setup.sh`. Keep later commands in the extracted package root. `./run.sh CONFIG` selects the bundled environment and launches the node; direct Daemon startup uses the same packaged-runtime discovery path.

## Source and SDK options

The 0.8.0 source candidate does not include a Runtime ZIP, wheel or prebuilt Zenoh library. A single checkout includes `r2r/`. Follow [the build instructions](../../../../r2r/README.md#build-from-source) to prepare Zenoh 0.11, the Python ABI and pybind11. Use `r2r/build-e2e/bin/` for source builds rather than the ZIP's `bin/`.

When using release attachments, verify the matching `.zip.sha256` before extraction. The 0.8.0 glibc targets are 2.35 on x86_64 and 2.30 on aarch64; check the actual package `VERSION`. For a client-only installation, run these commands in the wheel directory using a supported Python environment:

```bash
python -m pip install ./r2r_sdk-0.8.0-py3-none-any.whl
python -c 'from importlib.metadata import version; print(version("r2r-sdk"))'
```

Expect `0.8.0`. Install optional device, model and Studio dependencies separately. Review [release notes](../../../../r2r/docs/developer/changes-0.8.0.en.md) and test the application against an isolated node before upgrading a deployment.

## Python and native dependencies

Install application packages in the Worker environment that runs the primitive. Select named environments explicitly and match them to an available Worker. GPU frameworks and device libraries may also depend on host drivers. Verify actual device discovery and inference on the target machine.

The package's native-library selection is part of startup. When diagnosing conflicts, inspect the selected runtime and library paths and retain the exact startup command in the test record. Validate changes against both the required host libraries and bundled dependencies.

Continue with [Python environments](environments.md), [configuration](configuration-model.md), and [target acceptance](../deployment.md).
