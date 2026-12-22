# R2R Runtime Source

The runtime contains Daemon, CLI, Python and Native Workers, SDKs, communication support, and examples. Start application development with the [English handbook](../developer-guide/README.md). Runtime contributors also need the repository's build dependencies and pinned Zenoh materials.

The source uses C++17 and CMake. Build dependencies include Eigen3, spdlog, nlohmann-json, yaml-cpp, Boost, Protobuf/gRPC, libwebsockets, OpenSSL, SQLite, readline, and Python development headers/shared libraries. Check the source build/container instructions for exact packages and architecture-specific Zenoh 0.11 preparation.

From the runtime source directory, configure a build against the selected matching dependencies and interpreter, then build and run CTest. Release checks additionally verify public source boundaries, document links, SDK/runtime parity, packaging materials, and the executable developer guide.

CLI presentation strings are compiled from the reviewed English catalog. `--locale` changes interface text independently of primitive `--lang`. Protocol identifiers and business data retain their contract spelling.

See [platform requirements](platform-support.md), [CLI language maintenance](../developer-guide/system/cli-internationalization.md), and the workspace README for source acquisition and contribution checks.
