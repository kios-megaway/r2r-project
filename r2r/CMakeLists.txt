cmake_minimum_required(VERSION 3.16)
project(r2r_project VERSION 0.8.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Set Output Directory
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# --- Finds dependent ---
# 1. Basement dependency
find_package(Threads REQUIRED)
find_package(Eigen3 3.3 REQUIRED)
find_package(spdlog REQUIRED)
find_package(nlohmann_json 3.7.3 REQUIRED)
find_package(yaml-cpp REQUIRED)

# 2. Reliance on communications (WebSocket)
find_package(Boost REQUIRED COMPONENTS system thread)
find_package(websocketpp CONFIG REQUIRED)

# 3. RPC relies on (Protobuf & gRPC) - [ to repair priority ]
find_package(Protobuf REQUIRED)

# Try Standard CONFIG Mode Find gRPC
find_package(gRPC CONFIG)

if (NOT gRPC_FOUND)
    message(STATUS "gRPC CONFIG not found, trying PkgConfig...")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GRPC REQUIRED grpc++ grpc)

    # Create gRPC::grpc++ alias target manually to accommodate r2r_core/CMakeLists.txt
    if (NOT TARGET gRPC::grpc++)
        add_library(gRPC::grpc++ INTERFACE IMPORTED)
        target_include_directories(gRPC::grpc++ INTERFACE ${GRPC_INCLUDE_DIRS})
        target_link_libraries(gRPC::grpc++ INTERFACE ${GRPC_LIBRARIES} ${GRPC_LDFLAGS})
        # Link to pthread e. g. library
        find_package(Threads REQUIRED)
        target_link_libraries(gRPC::grpc++ INTERFACE Threads::Threads)
    endif()

    # Manually search plugins
    find_program(_gRPC_CPP_PLUGIN_EXECUTABLE grpc_cpp_plugin)
else()
    message(STATUS "gRPC found via CONFIG mode")
endif()

# Export plugin path for subdirectories
if (NOT _gRPC_CPP_PLUGIN_EXECUTABLE)
    find_program(_gRPC_CPP_PLUGIN_EXECUTABLE grpc_cpp_plugin)
endif()
if (NOT _gRPC_CPP_PLUGIN_EXECUTABLE)
    message(FATAL_ERROR "Could not find grpc_cpp_plugin")
else()
    message(STATUS "Using grpc_cpp_plugin: ${_gRPC_CPP_PLUGIN_EXECUTABLE}")
endif()

# ---testing--
# default start;add -DR2R_BUILD_TESTS=OFF when configured to close
option(R2R_BUILD_TESTS "Build unit tests" ON)
if(R2R_BUILD_TESTS)
    enable_testing()
endif()

# --- Add subdirectories ---
add_subdirectory(r2r_core)
add_subdirectory(cpp_sdk)
