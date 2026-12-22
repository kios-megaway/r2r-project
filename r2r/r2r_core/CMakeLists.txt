cmake_minimum_required(VERSION 3.16)
project(r2r_core)

# --- 0. Foundation Dependence ---
include(FetchContent)
FetchContent_Declare(pybind11 GIT_REPOSITORY https://github.com/pybind/pybind11.git GIT_TAG v2.11.1 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(pybind11)

find_package(Protobuf REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
execute_process(COMMAND "${Python3_EXECUTABLE}" -c "import sys; print(sys.base_prefix)"
    RESULT_VARIABLE _prefix_status OUTPUT_VARIABLE R2R_DEFAULT_PYTHON_HOME OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT _prefix_status EQUAL 0 OR NOT IS_DIRECTORY "${R2R_DEFAULT_PYTHON_HOME}")
    message(FATAL_ERROR "Cannot determine the Python installation prefix for ${Python3_EXECUTABLE}")
endif()
find_package(Threads REQUIRED)
find_package(Eigen3 3.3 REQUIRED)
find_package(spdlog REQUIRED)
find_package(nlohmann_json 3.7.3 REQUIRED)
find_package(yaml-cpp REQUIRED)
find_package(Boost REQUIRED COMPONENTS system thread)

# libwebsockets (for WebSocket server support)
find_package(PkgConfig)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(LIBWEBSOCKETS libwebsockets)
endif()

# --- 1. Manual Configuration Zenoh (0.11.0) ---
set(DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../deps")

if(NOT EXISTS "${DEPS_DIR}/zenoh-c")
    message(FATAL_ERROR "Missing zenoh-c in ${DEPS_DIR}")
endif()
if(NOT EXISTS "${DEPS_DIR}/zenoh-cpp")
    message(FATAL_ERROR "Missing zenoh-cpp in ${DEPS_DIR}")
endif()

# 1.1 Configuration Zenoh-C ( Dynamic Bank )
if(APPLE)
    set(ZENOHC_LIB_NAME "libzenohc.dylib")
else()
    set(ZENOHC_LIB_NAME "libzenohc.so")
endif()

# The warehouse default library is the mainframe structure; cross-cutting/container construction must provide the target architecture library in a visible manner.
# Can't copy x86_64 .so until aarch64's release has been exposed to error in the target machine.
set(R2R_ZENOHC_LIB "${DEPS_DIR}/zenoh-c/lib/${ZENOHC_LIB_NAME}" CACHE FILEPATH
    "Target-architecture zenoh-c shared library")
if(NOT EXISTS "${R2R_ZENOHC_LIB}")
    message(FATAL_ERROR "Missing target Zenoh library: ${R2R_ZENOHC_LIB}")
endif()
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
file(COPY "${R2R_ZENOHC_LIB}" DESTINATION ${CMAKE_BINARY_DIR}/lib)

# Add Library Search Path
link_directories(${CMAKE_BINARY_DIR}/lib)

# Create an interface library to manage zenoh
add_library(zenohc_lib INTERFACE)
target_include_directories(zenohc_lib INTERFACE "${DEPS_DIR}/zenoh-c/include")
target_link_libraries(zenohc_lib INTERFACE zenohc)

# 1.2 Configure Zenoh-CPP ( header file library )
add_library(zenohcxx INTERFACE)
target_include_directories(zenohcxx INTERFACE "${DEPS_DIR}/zenoh-cpp/include")
target_link_libraries(zenohcxx INTERFACE zenohc_lib)

# [Key fixation!!] Evident binding macros defined to zenohxx interface
# So all linked zenohcxx targets automatically get these macros.
target_compile_definitions(zenohcxx INTERFACE
    ZENOHCXX_ZENOHC
    ZENOH_UNSTABLE_API
    ZENOHC_UNSTABLE_API
)

# Create aliases for references in compatible codes
add_library(zenohcxx::zenohc ALIAS zenohcxx)

message(STATUS ">>> Manual Zenoh 0.11.0 configuration ready.")

# ---2. Protobuf generation ---
set(PROTO_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/protos)
set(PROTO_BINARY_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${PROTO_BINARY_DIR})
set(R2R_PROTO ${PROTO_SRC_DIR}/r2r.proto)

add_custom_command(
    OUTPUT "${PROTO_BINARY_DIR}/r2r.pb.cc" "${PROTO_BINARY_DIR}/r2r.pb.h"
    COMMAND ${Protobuf_PROTOC_EXECUTABLE} ARGS --cpp_out=${PROTO_BINARY_DIR} -I${PROTO_SRC_DIR} ${R2R_PROTO}
    DEPENDS ${R2R_PROTO}
    COMMENT "Generating C++ code from r2r.proto"
)

add_library(r2r_proto SHARED "${PROTO_BINARY_DIR}/r2r.pb.cc")
set_target_properties(r2r_proto PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
target_link_libraries(r2r_proto PUBLIC protobuf::libprotobuf)
target_include_directories(r2r_proto PUBLIC ${PROTO_BINARY_DIR})

# - 3. Building the Core Library -- -
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../schemas/task-plan-v2.schema.json")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../schemas/task-plan-v2.schema.json" R2R_TASK_AUTHORING_SCHEMA)
configure_file(src/collab/task_authoring_schema.inc.in generated/task_authoring_schema.inc @ONLY)

file(GLOB_RECURSE SOURCES "src/*.cpp")
list(FILTER SOURCES EXCLUDE REGEX ".*/cli_capture\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*/cli_top\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*/cli_resource\\.cpp$")
# Excludes the previous file and the executable source that contains the main function
list(FILTER SOURCES EXCLUDE REGEX ".*transport_layer\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*grpc_transport\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*stream_transport\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*websocket_transport\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*main\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*bindings\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*daemon_main\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_main\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_lint\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_scaffold\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_scaffold_tui\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_env\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_env_pkg\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_project\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*native_worker\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_native\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_pack\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_secret\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_doctor\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*cli_msg\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*/server\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*test_data_throughput\\.cpp$")

# --- worker Run out of libr2r_core ---
# ABI-specific workingr side source (embedded CPython / head file with py:) does not enter libr2r_core, otherwise it will
# Damon crucifies in a single Python version. They are compiled by the ABI under r2r_add_worker.
set(WORKER_ABI_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/worker_run_loop.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/worker_zenoh_module.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/worker_zenoh_bridge.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/worker_blob_store.cpp)
list(FILTER SOURCES EXCLUDE REGEX ".*worker_run_loop\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*worker_zenoh_module\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*worker_zenoh_bridge\\.cpp$")
list(FILTER SOURCES EXCLUDE REGEX ".*worker_blob_store\\.cpp$")
# Excludes the Python adaptor from the old process and avoids libr2r_core relying on libpython.
list(FILTER SOURCES EXCLUDE REGEX ".*python_primitive_adapter\\.cpp$")

# ABI neutral C++ module is compiled by core and Worker, respectively.
# Share memory layouts must be consistent. See workker_run_loop.hpp.
set(WORKER_SHARED_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/runtime_libraries.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/packaged_runtime.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/msg_types.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/native_message_codec.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/local_rpc_transport.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/auth_manager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/worker_cancel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/worker_time.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/signal_statistics.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/shm_signal_queue.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/shm_ring_buffer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/worker_pipe_codec.cpp
    # WorkerZenohBridge uses OpenSSL to process cross-node load encryption.
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/crypto.cpp)

message(STATUS "Core library sources: ${SOURCES}")

file(GLOB_RECURSE HEADERS "include/*.hpp")

add_library(r2r_core SHARED ${SOURCES} ${HEADERS})
find_path(R2R_NVML_INCLUDE_DIR nvml.h HINTS /usr/local/cuda/include)
if(R2R_NVML_INCLUDE_DIR)
    target_include_directories(r2r_core PRIVATE ${R2R_NVML_INCLUDE_DIR})
    target_compile_definitions(r2r_core PRIVATE R2R_HAVE_NVML=1)
endif()
target_link_libraries(r2r_core PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(r2r_core PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

target_include_directories(r2r_core PRIVATE "${CMAKE_SOURCE_DIR}/cpp_sdk/include" "${CMAKE_CURRENT_BINARY_DIR}/generated")

target_include_directories(r2r_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
    ${EIGEN3_INCLUDE_DIR} ${OPENSSL_INCLUDE_DIR} ${PROTO_BINARY_DIR}
)

# libr2r_core is not linked to Python; WORKER_ABI_SRCS by ABI into r2r_worker.
target_link_libraries(r2r_core PUBLIC
    r2r_proto spdlog::spdlog yaml-cpp nlohmann_json::nlohmann_json
    Boost::system Boost::thread readline dl OpenSSL::SSL OpenSSL::Crypto SQLite::SQLite3
    zenohcxx # [链接] 会自动带入 ZENOHCXX_ZENOHC 宏
)

# Inline .msg-type directory (end of msg_types.cpp; priority for running R2R_MSGS_DIR and <exe>/../msgs)
target_compile_definitions(r2r_core PRIVATE
    R2R_MSGS_DIR_DEFAULT=\"${CMAKE_CURRENT_SOURCE_DIR}/../msgs\")

# glibc < 2.34 's shm_open/shm_unlink is located in librt; the test is also called directly and requires a PUBLIC link.
find_library(RT_LIBRARY rt)
if(RT_LIBRARY)
    target_link_libraries(r2r_core PUBLIC ${RT_LIBRARY})
endif()

# Worker default run-time path; can be covered by R2R_PYTHON_RUNTIME_DIR environment variables.
set(R2R_PYTHON_RUNTIME_DIR "${CMAKE_CURRENT_SOURCE_DIR}/python_runtime")
if(NOT EXISTS "${R2R_PYTHON_RUNTIME_DIR}/r2r_worker_stream.py")
    message(FATAL_ERROR "Missing r2r_worker_stream.py in ${R2R_PYTHON_RUNTIME_DIR}")
endif()
message(STATUS ">>> Worker Python runtime dir: ${R2R_PYTHON_RUNTIME_DIR}")

# If libwebsockets are found, link to it
if(LIBWEBSOCKETS_FOUND)
    target_link_libraries(r2r_core PUBLIC ${LIBWEBSOCKETS_LIBRARIES})
    target_include_directories(r2r_core PUBLIC ${LIBWEBSOCKETS_INCLUDE_DIRS})
else()
    # Try direct link
    target_link_libraries(r2r_core PUBLIC websockets)
endif()

# - 4. Executable documents -- -
# 4.1 r2r_node (reserve backward compatibility)
add_executable(r2r_node src/main.cpp)
target_include_directories(r2r_node PRIVATE ${Python3_INCLUDE_DIRS})
target_link_libraries(r2r_node PRIVATE r2r_core pybind11::headers ${Python3_LIBRARIES})

# 4.2 r2r_server
add_executable(r2r_server src/server.cpp)
target_include_directories(r2r_server PRIVATE ${Python3_INCLUDE_DIRS})
target_link_libraries(r2r_server PRIVATE r2r_core pybind11::headers ${Python3_LIBRARIES})

# 4.3 r2r_daemon (core service daemon)
add_executable(r2r_daemon src/daemon_main.cpp)
target_compile_definitions(r2r_daemon PRIVATE
    R2R_WORKFLOW_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    R2R_RUNTIME_VERSION="${r2r_project_VERSION}")
target_link_libraries(r2r_daemon PRIVATE r2r_core)

# 4.4 r2r_cli (command line client: REPL + one-time command mode + offline Lint sub-command)
add_executable(r2r_cli src/cli_native.cpp src/cli_main.cpp src/cli_top.cpp src/cli_capture.cpp src/cli_lint.cpp src/cli_scaffold.cpp src/cli_resource.cpp src/cli_scaffold_tui.cpp src/cli_env.cpp src/cli_env_pkg.cpp src/cli_project.cpp src/cli_pack.cpp src/cli_secret.cpp src/cli_doctor.cpp src/cli_msg.cpp)
target_link_libraries(r2r_cli PRIVATE r2r_core)

# Each Python ABI is constructed separately for Worker, with a direct link to libpython and no link to libr2r_core.
# r2r_add_worker(<target> <py_include_dir> <py_library> <py_home>)
function(r2r_add_worker TGT PY_INCLUDE PY_LIBRARY PY_HOME)
    add_executable(${TGT}
        ${CMAKE_CURRENT_SOURCE_DIR}/src/worker_launcher_main.cpp
        ${WORKER_ABI_SRCS}
        ${WORKER_SHARED_SRCS})
    target_include_directories(${TGT} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/cpp_sdk/include
        ${PROTO_BINARY_DIR}
        ${pybind11_SOURCE_DIR}/include
        ${EIGEN3_INCLUDE_DIR}   # types.hpp 引 Eigen/Dense
        ${OPENSSL_INCLUDE_DIR}  # crypto.cpp 用 OpenSSL EVP/HMAC
        ${PY_INCLUDE})
    # The head/ library of a chain other than Python relies on + target libpython + libzenohc + libbrt. No r2r_core.
    # crypto.cpp (at WORKER_SHARED_SRCS) needs OpenSSL::Crypto.
    target_link_libraries(${TGT} PRIVATE
        spdlog::spdlog nlohmann_json::nlohmann_json zenohcxx
        OpenSSL::Crypto
        ${PY_LIBRARY} Threads::Threads)
    if(RT_LIBRARY)
        target_link_libraries(${TGT} PRIVATE ${RT_LIBRARY})
    endif()
    list(GET PY_LIBRARY 0 _python_library)
    get_filename_component(_python_libdir "${_python_library}" DIRECTORY)
    set_property(TARGET ${TGT} APPEND PROPERTY BUILD_RPATH "${_python_libdir}")
    target_compile_definitions(${TGT} PRIVATE
        R2R_WORKER_PYTHON_HOME="${PY_HOME}"
        R2R_MSGS_DIR_DEFAULT="${CMAKE_CURRENT_SOURCE_DIR}/../msgs"
        R2R_PYTHON_RUNTIME_DIR_DEFAULT=\"${R2R_PYTHON_RUNTIME_DIR}\"
        R2R_PY_MODULE_DIR_DEFAULT=\"${CMAKE_BINARY_DIR}/lib\")
endfunction()

# Default Worker uses the find_package(Python3) selected interpreter.
r2r_add_worker(r2r_worker "${Python3_INCLUDE_DIRS}" "${Python3_LIBRARIES}" "${R2R_DEFAULT_PYTHON_HOME}")

# Additional ABI uses Python installation under R2R_MULTIVERSION_ROOT; missing version skips construction.
# R2R_MULTIVERSION_PY specifies the list of small versions to be tested.
set(R2R_MULTIVERSION_ROOT "/usr/local" CACHE PATH "额外 Python 版本的安装前缀（多版本 Worker）")
set(R2R_MULTIVERSION_PY "3.9;3.10;3.11;3.12" CACHE STRING "要构建的额外 Python 版本（minor 号，分号分隔）")
foreach(_pyver IN LISTS R2R_MULTIVERSION_PY)
    string(REPLACE "." "" _pytag "${_pyver}")   # 3.11 → 311
    set(_inc "${R2R_MULTIVERSION_ROOT}/include/python${_pyver}/Python.h")
    set(_lib "${R2R_MULTIVERSION_ROOT}/lib/libpython${_pyver}.so")
    if(EXISTS "${_inc}" AND EXISTS "${_lib}")
        r2r_add_worker(r2r_worker_py${_pytag}
            "${R2R_MULTIVERSION_ROOT}/include/python${_pyver}"
            "${_lib}" "${R2R_MULTIVERSION_ROOT}")
        message(STATUS ">>> 多版本 Worker：r2r_worker_py${_pytag} 将构建（Python ${_pyver} @ ${R2R_MULTIVERSION_ROOT}）")
    else()
        message(STATUS ">>> 未检测到 Python ${_pyver}（${R2R_MULTIVERSION_ROOT}），跳过 r2r_worker_py${_pytag}")
    endif()
endforeach()

# ---5. Python binding ---
pybind11_add_module(r2r_py src/python/bindings.cpp)
target_link_libraries(r2r_py PRIVATE r2r_core)
set_target_properties(r2r_py PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# Zenoh Extension Module for --- 5b. ros2_r2r_bridge ---
# The same source code as the Worker embedded r2r_worker_zenoh (a session that / encrypts /blob by side), only made up
# Normal extension module for Python report on ROS side. Output to bild/bridge/, not bild/lib,
# Do not mix with the module search path of Worker. The ROS host requires the same version of Python as rclpy.
option(R2R_BUILD_BRIDGE_EXT "构建 ros2_r2r_bridge 用的 r2r_worker_zenoh 扩展模块" ON)
# The extended module is not chained to libpython (the symbol is provided by the host interpreter) and requires only the target version's head file.
# ABI, one by one, and build/bridge/: Python, the one with the same suffix.
# (Humble=cpython-310, Jazzy=cpython-312), no interference.
function(r2r_add_bridge_ext TGT PY_INCLUDE EXT_SUFFIX)
    add_library(${TGT} MODULE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core/worker_zenoh_module.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core/worker_zenoh_bridge.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core/worker_blob_store.cpp
        ${WORKER_SHARED_SRCS})
    target_include_directories(${TGT} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/cpp_sdk/include ${PROTO_BINARY_DIR} ${pybind11_SOURCE_DIR}/include
        ${EIGEN3_INCLUDE_DIR} ${OPENSSL_INCLUDE_DIR} ${PY_INCLUDE})
    # spdlog compiles modules with header-only (signs not exported by visibility=hidden): ROS process
    # rcl_loging_spdlog loaded system libspdlog.so.1,soname is the same but different version (packer 1.5,
    # Humble 1.9, the chain-sharing library will be replaced by another version of ABI.
    target_link_libraries(${TGT} PRIVATE
        spdlog::spdlog_header_only nlohmann_json::nlohmann_json zenohcxx OpenSSL::Crypto Threads::Threads)
    if(RT_LIBRARY)
        target_link_libraries(${TGT} PRIVATE ${RT_LIBRARY})
    endif()
    target_compile_definitions(${TGT} PRIVATE R2R_WORKER_ZENOH_EXTENSION=1
        R2R_MSGS_DIR_DEFAULT="${CMAKE_CURRENT_SOURCE_DIR}/../msgs")
    target_link_options(${TGT} PRIVATE -Wl,--exclude-libs,ALL)
    set_target_properties(${TGT} PROPERTIES
        PREFIX "" OUTPUT_NAME r2r_worker_zenoh SUFFIX "${EXT_SUFFIX}"
        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON POSITION_INDEPENDENT_CODE ON
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bridge)
endfunction()

if(R2R_BUILD_BRIDGE_EXT)
    set(_bridge_targets "")
    # The default Worker bridge extension must also be constructed and cannot contain only extra ABI.
    set(_bridge_default "${Python3_VERSION_MAJOR}.${Python3_VERSION_MINOR}")
    set(_bridge_versions "${_bridge_default}" 3.8 ${R2R_MULTIVERSION_PY})
    list(REMOVE_DUPLICATES _bridge_versions)
    foreach(_pyver IN LISTS _bridge_versions)
        string(REPLACE "." "" _pytag "${_pyver}")
        set(_inc "")
        if(_pyver STREQUAL _bridge_default)
            set(_inc "${Python3_INCLUDE_DIRS}")
        elseif(EXISTS "${R2R_MULTIVERSION_ROOT}/include/python${_pyver}/Python.h")
            set(_inc "${R2R_MULTIVERSION_ROOT}/include/python${_pyver}")
        elseif(EXISTS "/usr/include/python${_pyver}/Python.h")
            set(_inc "/usr/include/python${_pyver}")
        endif()
        if(_inc)
            r2r_add_bridge_ext(r2r_bridge_zenoh_py${_pytag} "${_inc}"
                ".cpython-${_pytag}-${CMAKE_SYSTEM_PROCESSOR}-linux-gnu.so")
            list(APPEND _bridge_targets r2r_bridge_zenoh_py${_pytag})
        endif()
    endforeach()
    # Summarized target: cmake --build build --target r2r_bridge_zenoh complete version at once
    add_custom_target(r2r_bridge_zenoh DEPENDS ${_bridge_targets})
    message(STATUS ">>> bridge 扩展模块: ${_bridge_targets}")
endif()

# --- 6. module test ---
if(R2R_BUILD_TESTS)
    add_subdirectory(tests)
endif()
# Native worker shares process supervision and transport, without CPython.
add_executable(r2r_native_worker src/worker_launcher_main.cpp src/native_worker.cpp src/core/worker_zenoh_bridge.cpp)
target_compile_definitions(r2r_native_worker PRIVATE R2R_NATIVE_WORKER)
target_include_directories(r2r_native_worker PRIVATE "${CMAKE_SOURCE_DIR}/cpp_sdk/include")
target_link_libraries(r2r_native_worker PRIVATE r2r_core)
set_target_properties(r2r_native_worker PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
