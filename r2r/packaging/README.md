# Runtime ZIP distributions

The 0.8.0 runtime ZIP includes a versioned Python layout. Its default environment
matrix is **3.10, 3.9, 3.11, 3.12**, all in `full` mode. Each includes the
interpreter, standard library with native extensions, libpython, matching Worker,
and offline pip/setuptools/wheel dependencies. Python 3.10 is the default.
`ENVIRONMENTS` and `VERSION` describe the actual package; no target Python
installation is required. Optional numerical/model dependencies are installed by
the application developer.

## Build and package

Run this section from the runtime source root (`r2r/` in a complete workspace).
The release-gate and source-archive commands below run from the complete workspace root.

Build on the target architecture with matching Python headers and shared libs.
Prepare [Zenoh 0.11](../README.md#build-from-source) first and export the absolute
path to `libzenohc.so` as `R2R_ZENOHC_LIB` on each build agent.
Explicitly set both Python discovery variables so older CMake/pybind11 setups do
not silently build `r2r_py` for the system Python instead of the default Worker.

```bash
cmake -S . -B build-release \
  -DCMAKE_BUILD_TYPE=Release \
  -DR2R_ZENOHC_LIB="${R2R_ZENOHC_LIB:?set the matching Zenoh library}" \
  -DPython3_EXECUTABLE=/usr/local/bin/python3.10 \
  -DPYTHON_EXECUTABLE=/usr/local/bin/python3.10 \
  -DR2R_MULTIVERSION_PY='3.9;3.10;3.11;3.12'
cmake --build build-release --target \
  r2r_daemon r2r_cli r2r_worker r2r_native_worker r2r_py \
  r2r_worker_py39 r2r_worker_py311 r2r_worker_py312 r2r_bridge_zenoh -j 4
# Set R2R_CARGO_MATERIALS to the target-specific material directory (see below).
: "${R2R_CARGO_MATERIALS:?set the verified Cargo materials directory}"
export R2R_CARGO_MATERIALS
R2R_BUILD_DIR="$PWD/build-release" R2R_DIST_FORMAT=zip \
  bash packaging/build_dist.sh
```

This command creates `dist/r2r-0.8.0-linux-<architecture>.zip` and `.zip.sha256`.
`R2R_PY_VERSIONS` can override the matrix explicitly; do not use `:link` for a
complete four-environment release. `R2R_WHEEL_CACHE=/path/to/wheels` optionally
uses versioned directories from a previous distribution without network access.
Every wheel is resolved by the target interpreter's pip, including its
`Requires-Python` constraints. On hosts missing libraries used by a custom Python
build, make the target libraries discoverable before packaging.

The script validates shipped ELF architectures and dependencies, imports standard
library components, the SDK and the matching bridge extension using each packaged
interpreter. It also imports the default ABI `r2r_py` extension and checks ZIP
integrity. Keep per-architecture builds separate with `R2R_BUILD_DIR` and
`R2R_DIST_OUT`. A container without Git can record its source identity with
`R2R_SOURCE_COMMIT=$(git rev-parse HEAD)` and
`R2R_WORKSPACE_COMMIT=$(git rev-parse HEAD)` from the complete workspace on the
host. Supply both from the clean workspace used for the build. Git-aware
packaging records both automatically and marks local modifications with `-dirty`.
The aarch64 build requires an aarch64 Zenoh library through
`-DR2R_ZENOHC_LIB=...`; renaming an x86_64 ZIP does not create an ARM distribution.

## Included content

The runtime includes Daemon/CLI/Python and Native Workers, C++ SDK, ROS2 bridge
extensions/source, built-in primitives/message types, maintained mock examples,
JSON schemas, developer guides, and license/notice files. The handbook is copied from the current workspace together with its referenced files; local links are adapted to the package layout. `docs/DOCUMENTS.json` records source and packaged document hashes so the release can be checked against the latest sources. Version 0.8.0 includes the distributed scheduling contract, Stream replica
runtime and recovery/scale-in acceptance records, together with maintained VLA,
reception arbitration, service lifecycle and developer API examples. The
runtime package does not include the separate Studio frontend; Studio source is
available in the source distribution.

The script leaves `certs/` without deployment credentials. It preserves public CA
bundles needed by pip TLS, and rejects private key contents. Licensing material
includes project/Zenoh notices, each Python interpreter's license, target
system-library package copyright texts and supplemental OpenSSL 1.1 notices.

## Relocation and offline verification

Create the default and named environments after extracting the package to its
final location. They link to the packaged interpreters. After moving an installed
package, recreate its virtual environments and reinstall their application dependencies.

Extract the ZIP to a new location and verify on a clean, disconnected system:

```bash
unzip r2r-0.8.0-linux-x86_64.zip
cd r2r-0.8.0-linux-x86_64
./setup.sh
for version in 3.9 3.10 3.11 3.12; do
  ./python/$version/bin/python$version -I -c \
    'import ssl, ctypes, sqlite3, bz2, lzma, zlib, venv, ensurepip'
  ./r2r env create "py${version//./}" --python "$version"
done
./run.sh examples/multi_task_runtime/config/node.yaml
```

Use an independent terminal to run `policy_once` and `policy_service`. For each
Python version, also execute a mock primitive in its named environment and two
calls to one service instance. Check the reported Python ABI, completion status
and service PID reuse. Import the matching `bridge/r2r_worker_zenoh` module using
each interpreter and `lib/r2r_py` using the default interpreter.

For the quickstart and reception regression, use a fresh, network-disabled container
with only the extracted package and the source file `packaging/smoke_installed.py`
(mounted read-only as `/smoke.py`). From the package root, run `./setup.sh`,
then `./venv/bin/python /smoke.py`. The probe creates a named environment outside the package, reads `result.sum`
from the quickstart session through both the direct binary and `run.sh`, with
host Python variables deliberately pointing at invalid locations. It also checks
order deduplication and cancellation over the HTTP API.

Run the startup compatibility probe using a separate writable extraction:

```bash
python3 packaging/test_runtime_startup.py --package /path/to/extracted-runtime
```

The probe starts the packaged Workers for every full Python environment, then
routes real tasks through named environments with the Worker environment allowlist
enabled. It checks dependency paths, standard library extensions, SDK imports,
executable symlinks, host variable isolation and startup diagnostics. To exercise
relocation, move the setup-initialized extraction to a path with spaces before
running it. The probe temporarily renames required package files and restores
them when checking incomplete-package errors; use an idle test extraction.

`run.sh` follows pool sizing in the chosen node configuration. An explicit
`R2R_PROCESS_POOL_SIZE` remains an override; the launcher does not inject a fixed
pool size. Installation can therefore use fixed or demand-based pools from the
node config.

## 0.8.0 release gate and persistent builds

From the complete workspace root, run `bash scripts/release_gate.sh`. The same
entrypoint is used by the root `Jenkinsfile` for Linux x86_64 and aarch64 agents.
Configure those agent labels, repository credentials and the webhook in Jenkins.
The repository supplies the pipeline definition; the CI service is operated by
the repository maintainer. Release gates require CTest >=3.21 for JUnit output
and PyYAML and websockets in the selected Python interpreter. Studio checks
require Node.js >=22.12 and the system libraries for Playwright Chromium. On a
fresh runner, install the browser libraries with `npx playwright install-deps chromium`
from `r2r/studio/web` after `npm ci`. Enable ROS checks with `R2R_RELEASE_ROS=1` after
sourcing ROS 2 Humble.

`packaging/Dockerfile.build` provides the native build/test system dependencies.
Build it for the target architecture and bind the complete workspace into the
container. Full four-ABI release packaging additionally requires CPython
3.9–3.12 built with shared libraries under `/usr/local`, Rust 1.91.1 for Zenoh,
and Node.js for Studio. `scripts/build_python_version.sh` in the workspace
builds a requested CPython version. Docker build layers and project build
output can be reused independently. CPython source and object files default to
`artifacts/python-build`; `R2R_PYTHON_BUILD_ROOT` overrides that directory.
Install the system libraries matching each interpreter before packaging; the
preflight checks every standard-library extension for unresolved dependencies.

The default gate output is `artifacts/release-<version>-<arch>/` inside the
workspace, including build output and caches. `R2R_RELEASE_WORK`,
`R2R_BUILD_DIR`, `R2R_RELEASE_JOBS`, `R2R_RELEASE_PYTHON` and
`R2R_PYBIND11_SOURCE` provide explicit overrides. Preserve separate directories
for each architecture and Python ABI. The Zenoh patch build also defaults to a
persistent project directory and reuses verified archives and compiled crates.

Before binary packaging, generate metadata for the actual target and collect
its locked Cargo materials:

```bash
cargo metadata --locked --offline --format-version 1 \
  --filter-platform aarch64-unknown-linux-gnu \
  --manifest-path "$ZENOH_SOURCE/zenoh-c-0.11.0/Cargo.toml" > "$RELEASE_WORK/cargo-metadata.json"
python3 r2r/packaging/collect_cargo_materials.py \
  --metadata "$RELEASE_WORK/cargo-metadata.json" --target aarch64-unknown-linux-gnu \
  --zenoh-sources "$ZENOH_SOURCE" --output "$RELEASE_WORK/cargo-materials"
R2R_CARGO_MATERIALS="$RELEASE_WORK/cargo-materials" \
  R2R_RELEASE_PACKAGE=1 bash scripts/release_gate.sh
```

The collector preserves the production/build dependency graph, checksum-verified
crate source archives, pinned Zenoh archives, patches, license texts and source
references for supplemental notices. A populated material directory can be
reused with `--offline`. Binary packaging requires `R2R_CARGO_MATERIALS` and
verifies each listed license/source hash, maps native libraries to package
versions, and creates `licenses/INVENTORY.json` and `licenses/SBOM.cdx.json`.
The final offline-link gate runs against the actual package layout. Maintained
examples are discovered from public source files, keeping task files, mock
primitives and scripts together.


The complete workspace [release procedure](../../docs/guides/releases.md) covers
artifact identity checks and anonymous clone verification.

From a clean checkout at the repository root, run
`python3 scripts/build_source_release.py --output artifacts/releases`.
It reads one commit using `git archive`, observes export exclusions and records
the same ID in both commit fields alongside the archive checksum. Build the SDK
wheel from that checkout with `python3 -m pip wheel --no-deps ./r2r/python_sdk -w artifacts/releases`.
