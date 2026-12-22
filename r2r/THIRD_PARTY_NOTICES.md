# Third-party notices

The Apache-2.0 license at the repository root applies to R2R original code.
Existing third-party notices and licenses remain in force.

| Component | Source location | License and attribution |
| --- | --- | --- |
| Eclipse Zenoh C / C++ | `deps/zenoh-c`, `deps/zenoh-cpp` | EPL-2.0 OR Apache-2.0; distributed here under the Apache-2.0 option. Preserve the adjacent `LICENSE-APACHE` and `NOTICE.md`, and source header notices. |
| R2R Zenoh patches | `deps/patches/zenoh-0.11-r2r` | R2R changes use Apache-2.0. The README, patches, Cargo lock and provenance record identify the upstream revision and modifications. Upstream and Rust dependency licenses continue to apply. |
| Catch2 2.13.10 | `deps/catch2/catch.hpp` | Boost Software License 1.0, copyright 2022 Two Blue Cubes Ltd. See `deps/catch2/LICENSE_1_0.txt`. |
| ROS 2 message definitions | `msgs` | Apache-2.0; see `msgs/LICENSE.ros2` and the original message notices. |

System/build dependencies include Eigen, Boost, spdlog, nlohmann-json, yaml-cpp,
websocketpp, Protobuf, gRPC, libwebsockets, OpenSSL, SQLite, readline, Python and
pybind11. They are not relicensed by R2R. Studio dependencies are recorded in
`studio/web/package-lock.json`; their packages retain their licenses.

Optional YOLO examples refer to Ultralytics code, models and sample media under
their original terms; the workspace keeps `LICENSE.YOLOv8.AGPL-3.0` and provenance
records. Real model binaries are excluded from the default source release and
Python SDK. Obtain and license models separately; Apache-2.0 does not relicense
them. JSON mock parameters and hardware-free examples remain available.

## Binary distributions

Runtime archives include `licenses/INVENTORY.json`, a CycloneDX component list
`licenses/SBOM.cdx.json`, and `licenses/cargo/COMPONENTS.json` for the locked
Zenoh production/build dependency graph. `licenses/cargo/` preserves original
crate archives, upstream Zenoh source archives, R2R patches, license texts and
notices. System library records include distribution package/source versions
and copyright files; Python interpreters and offline wheels preserve their
own license material.

Some upstream crate archives declare their license in the Cargo manifest and
omit a standalone license file. The release supplies the corresponding standard
license text from SPDX license-list-data v3.25.0, retaining the original manifest,
author attribution and complete source archive. The `NOTICE.json` in the
component's text directory records this provenance. EPL-2.0 components retain
their declared license and complete source. Apache-2.0 is selected for the
explicit dual MIT/Apache supplemental cases.

The source release, SDK wheel, runtime archives and Studio source are distinct
artifacts. Studio's installed dependency licenses belong to its npm packages;
its lockfile identifies the packages used to build the frontend. Runtime ZIPs
ship the runtime and ROS bridge source, while Studio is included in the source
archive. The release gate verifies component records against the actual staged
payload for each architecture.
