# R2R Runtime

[English](README.md) · [简体中文](README.zh.md)

R2R is a distributed task runtime for robotics. Daemon discovers capabilities and schedules task graphs; Python and Native Workers execute primitives; nodes communicate through Zenoh. The current version is **0.8.0**.

Use the workspace's [English developer handbook](../docs/en/developer-guide/README.md) and [complete quick reference](../docs/en/developer-guide/quick-reference.md) for application development. The Runtime ZIP includes the same handbook offline.

## Build from source

From the checkout root, run `cd r2r` first. The source uses C++17 and CMake 3.16+; the release gate requires CTest 3.21+. On Ubuntu 22.04 install the following dependencies:

```bash
sudo apt-get update
sudo apt-get install -y \
  build-essential cmake git ca-certificates curl patch pkg-config zip unzip patchelf \
  libeigen3-dev libspdlog-dev nlohmann-json3-dev libyaml-cpp-dev \
  libboost-system-dev libboost-thread-dev libwebsocketpp-dev \
  protobuf-compiler libprotobuf-dev libgrpc++-dev protobuf-compiler-grpc \
  libwebsockets-dev libssl-dev libsqlite3-dev libreadline-dev \
  python3-dev python3-venv python3-pip
```

Use a matching Python 3.9–3.12 interpreter, development headers and shared library. Worker and extension ABIs must match. Prepare Rust/Cargo and the [Zenoh patch materials](deps/patches/zenoh-0.11-r2r/README.md), then build the target library. If you already have a verified, matching Zenoh 0.11 library, set `R2R_ZENOHC_LIB` to its absolute path instead.

```bash
bash deps/patches/zenoh-0.11-r2r/build.sh "$PWD/artifacts/deps/zenoh-0.11-r2r"
export R2R_ZENOHC_LIB="$PWD/artifacts/deps/zenoh-0.11-r2r/zenoh-c-0.11.0/target/release/libzenohc.so"
```

CMake fetches pybind11 on first configuration unless you supply a cache. Build all targets before running the test suite:

```bash
python3 -m venv .local/developer
. .local/developer/bin/activate
python -m pip install PyYAML websockets pytest
cmake -S . -B build-e2e -DCMAKE_BUILD_TYPE=Release \
  -DR2R_ZENOHC_LIB="$R2R_ZENOHC_LIB" \
  -DPython3_EXECUTABLE="$(command -v python)" -DPYTHON_EXECUTABLE="$(command -v python)"
cmake --build build-e2e -j 4
python -m pip install ./python_sdk
ctest --test-dir build-e2e --output-on-failure
```

See [platform support](../docs/en/reference/platform-support.md) for ABI and deployment boundaries.

## CLI languages

```bash
build-e2e/bin/r2r_cli --locale en help
build-e2e/bin/r2r_cli --locale zh help
```

The locale follows explicit `--locale`, then `R2R_LANG`, `LC_ALL`, `LC_MESSAGES`, and `LANG`. Unsupported environment locales fall back to English. `--lang python|cpp` continues to select scaffold source language. The compiled translation catalog works offline.

## Interfaces and release checks

The [Python SDK](python_sdk/README.md) exposes task, capability, session, resource, and instance clients. Use task definitions for orchestration and declared Stream/Blob ports for data. The [public interface guide](../docs/en/developer-guide/api/README.md) explains receipts, authentication, errors, and external WebSocket calls.

Run workspace source/documentation checks, runtime CTest, SDK parity checks, and executable guide verification before release. `packaging/build_dist.sh` selects the primary offline documentation with `R2R_DOC_LANGUAGE=en` or `zh`; the default is `en`. Both language entries remain available in the package.

Original R2R code is licensed under [Apache-2.0](LICENSE); see [third-party notices](THIRD_PARTY_NOTICES.md) and [contribution requirements](CONTRIBUTING.md).

Scheduling work for 0.8.0 is tracked in [runtime scheduling progress](docs/developer/scheduling-runtime.en.md), including active behavior, replica state semantics, and verification commands.

See the [reentrant segmentation case](examples/reentrant_segmentation/README.en.md) for partial-stage replicas, dynamic device joins, and the public WebSocket SDK.
