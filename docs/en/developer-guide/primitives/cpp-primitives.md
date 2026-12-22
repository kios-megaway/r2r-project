# C++ Primitives

[Handbook](../README.md) · [简体中文](../../../developer-guide/primitives/cpp-primitives.md)

Use the C++ primitive SDK to build a native package whose identity and spec match the same contract used by Python primitives. Native Workers load these packages; select the target architecture and ABI from the release materials.

```bash
./bin/r2r_cli --locale en new primitive --config projects/textlab/config/node.yaml \
  R2R.Acme.NativeEcho --lang cpp --author acme --version 0.1.0
```

Inspect the generated README, `r2r_package.yaml`, source, and CMake files. The package manifest is the native declaration authority. Implement the generated interface and preserve the required spec fields, author/version metadata, typed ports, and result contracts.

Follow the generated build instructions using the packaged SDK. The CLI's native flow is `build` → `pack` → `install`; use `./bin/r2r_cli build --help` to inspect the current build options. Install on a compatible runtime and verify discovery before running the task.

The same full capability ID selects the implementation in the manifest and task. Separate author suffixes distinguish providers, and `ID@version` selects a release. Keep ownership and resource cleanup explicit across request and instance lifecycles.

Continue with [spec contracts](primitive-spec.md), [native testing](testing-and-debugging.md#c-testing-and-debugging), and [deployment](../deployment.md).

## Automatic replicas

Automatic replicas share the Python scheduling, Stream completion, and state synchronization runtime while executing compiled C++ handlers through the C ABI. Ordinary unscheduled calls retain the Native Worker path. See [C++ replica development](../../../../r2r/docs/developer/native-replicas.en.md) for eligibility, state hooks, frame completion, deployment dependencies, and tests.

For image or Tensor Stream messages containing `uint8[]`, `ctx.read_packed()` preserves Python `bytes` fields as C++ `Json::binary()` buffers, which `ctx.write()` accepts directly. Ordinary `ctx.read()` retains integer arrays, and existing plugins retain their compatible path. Handle both packed buffers and the arrays returned by older hosts; see the [Stream examples](../../../../r2r/docs/developer/native-replicas.en.md) for field access and buffer ownership.
