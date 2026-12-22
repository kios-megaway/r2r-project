# --- module test ---
# Catch2 v2.13.10 single-headed file version with the warehouse in deps/catch2 (not available in offline environment FetchContent)

add_library(catch2_main STATIC catch_main.cpp)
target_include_directories(catch2_main PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")

# Worker bridge is no longer part of libr2r_core (multi-ABI Worker split).
# It is Python-neutral; compile it directly into its existing tests.
add_executable(test_worker_zenoh_bridge test_worker_zenoh_bridge.cpp
    ../src/core/worker_zenoh_bridge.cpp)
target_link_libraries(test_worker_zenoh_bridge PRIVATE catch2_main r2r_core)
target_include_directories(test_worker_zenoh_bridge PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_worker_zenoh_bridge PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_worker_cancel test_worker_cancel.cpp)
target_link_libraries(test_worker_cancel PRIVATE catch2_main r2r_core)
target_include_directories(test_worker_cancel PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_worker_cancel PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_shm_ring_buffer test_shm_ring_buffer.cpp)
target_link_libraries(test_shm_ring_buffer PRIVATE catch2_main r2r_core)
target_include_directories(test_shm_ring_buffer PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_shm_ring_buffer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_blob_transfer test_blob_transfer.cpp)
target_link_libraries(test_blob_transfer PRIVATE catch2_main r2r_core)
target_include_directories(test_blob_transfer PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_blob_transfer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_worker_pipe_codec test_worker_pipe_codec.cpp)
target_link_libraries(test_worker_pipe_codec PRIVATE catch2_main r2r_core)
target_include_directories(test_worker_pipe_codec PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_worker_pipe_codec PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_time_barrier test_time_barrier.cpp)
target_link_libraries(test_time_barrier PRIVATE catch2_main r2r_core)
target_include_directories(test_time_barrier PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_time_barrier PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_plan_validator test_plan_validator.cpp)
target_link_libraries(test_plan_validator PRIVATE catch2_main r2r_core)
target_include_directories(test_plan_validator PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_plan_validator PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_msg_types test_msg_types.cpp)
target_link_libraries(test_msg_types PRIVATE catch2_main r2r_core)
target_include_directories(test_msg_types PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
target_compile_definitions(test_msg_types PRIVATE
    R2R_TEST_DATA_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/data\"
    R2R_TEST_MSGS_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/../../msgs\")
set_target_properties(test_msg_types PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_task_journal test_task_journal.cpp)
target_link_libraries(test_task_journal PRIVATE catch2_main r2r_core)
target_include_directories(test_task_journal PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_task_journal PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_test(NAME worker_cancel COMMAND test_worker_cancel)

add_test(NAME time_barrier COMMAND test_time_barrier)

# Planner and Capability Catalogue. Pure Logic: The Catalogue uses the injection of a fake spec extractor.
# No Worker pool, no Python interpreter, so you can run without conditions.
add_test(NAME plan_validator COMMAND test_plan_validator)

# Port Type Registration Form: .msg parsing + RIHS01 against the official rosidl reference Hashi
add_test(NAME msg_types COMMAND test_msg_types)

# Session log. JSONL will be read and written in a temporary directory without touching the network and Python.
add_test(NAME task_journal COMMAND test_task_journal)

add_test(NAME blob_transfer COMMAND test_blob_transfer)

add_test(NAME worker_pipe_codec COMMAND test_worker_pipe_codec)

# Stream file transfer: StreamSha256 incremental Hash + FileTransferRegistry life cycle + recursive symlink.
# Pure logic (not touch Zenoh), read and write in a temporary catalogue.
add_executable(test_streaming_file_transfer test_streaming_file_transfer.cpp)
target_link_libraries(test_streaming_file_transfer PRIVATE catch2_main r2r_core)
target_include_directories(test_streaming_file_transfer PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_streaming_file_transfer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME streaming_file_transfer COMMAND test_streaming_file_transfer)
set_tests_properties(streaming_file_transfer
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# fork sub-processes and SIGKILL, and /dev/shm,
# RUN_SERIAL is therefore used in a series of other examples to avoid sweep deletions.
add_test(NAME shm_ring_buffer COMMAND test_shm_ring_buffer)

# No purely logical example for Zenoh sessions: fast, run unconditionally
add_test(NAME worker_zenoh_bridge_unit
         COMMAND test_worker_zenoh_bridge "~[zenoh]")

# You need to actually open the loop for Zenoh sessions: it involves a web stack, and it's easy to group in one group.
# Skipped (cest-E zenoh_loopback)
add_test(NAME worker_zenoh_bridge_loopback
         COMMAND test_worker_zenoh_bridge "[zenoh]")

# libzenohc.so needs to be found when testing under lib in the build directory.
# shm_ring_buffer does not itself use Zenoh, but it links to r2r_core, and the loading period also requires the path.
set_tests_properties(worker_zenoh_bridge_unit worker_zenoh_bridge_loopback worker_cancel
                     shm_ring_buffer blob_transfer worker_pipe_codec time_barrier
                     plan_validator task_journal
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# sweep_stale travels through /dev/shm and is judged by PID, and interferes with each other in parallel with other examples.
set_tests_properties(shm_ring_buffer PROPERTIES RUN_SERIAL TRUE)

# --- Add: task configuration enabler test ---
add_executable(test_task_config_enhancer test_task_config_enhancer.cpp)
target_link_libraries(test_task_config_enhancer PRIVATE catch2_main r2r_core)
target_include_directories(test_task_config_enhancer PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_task_config_enhancer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_test(NAME task_config_enhancer COMMAND test_task_config_enhancer)

set_tests_properties(task_config_enhancer
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# --- Add: signal router test ---
add_executable(test_signal_router test_signal_router.cpp)
target_link_libraries(test_signal_router PRIVATE catch2_main r2r_core)
target_include_directories(test_signal_router PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_signal_router PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# --- Add: signal compiler test ---
add_executable(test_signal_compiler test_signal_compiler.cpp)
target_link_libraries(test_signal_compiler PRIVATE catch2_main r2r_core)
target_include_directories(test_signal_compiler PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_signal_compiler PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Register Signal Test
add_test(NAME signal_router COMMAND test_signal_router)
add_test(NAME signal_compiler COMMAND test_signal_compiler)

set_tests_properties(signal_router signal_compiler
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# --- New: Task Scheduler Test ---
add_executable(test_task_scheduler test_task_scheduler.cpp)
target_link_libraries(test_task_scheduler PRIVATE catch2_main r2r_core)
target_include_directories(test_task_scheduler PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_task_scheduler PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Registered Task Scheduler Test
add_test(NAME task_scheduler COMMAND test_task_scheduler)

set_tests_properties(task_scheduler
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# --- New: Collaboration Manager Test ---
add_executable(test_collaboration_manager test_collaboration_manager.cpp)
target_link_libraries(test_collaboration_manager PRIVATE catch2_main r2r_core)
target_include_directories(test_collaboration_manager PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_collaboration_manager PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Register Collaboration Manager Test
add_test(NAME collaboration_manager COMMAND test_collaboration_manager)

set_tests_properties(collaboration_manager
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# --- crypto module test (AES-GCM / KEK / encryption frame)---
add_executable(test_crypto test_crypto.cpp)
target_link_libraries(test_crypto PRIVATE catch2_main r2r_core)
target_include_directories(test_crypto PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_crypto PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME crypto COMMAND test_crypto)
set_tests_properties(crypto
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# --- Add: Blob Manager Test ---
add_executable(test_blob_manager test_blob_manager.cpp ../src/core/worker_blob_store.cpp)
target_link_libraries(test_blob_manager PRIVATE catch2_main r2r_core)
target_include_directories(test_blob_manager PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_blob_manager PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Registered Blob Manager Test
add_test(NAME blob_manager COMMAND test_blob_manager)

set_tests_properties(blob_manager
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# --- New: Transfer Manager Test ---
add_executable(test_transport_manager test_transport_manager.cpp)
target_link_libraries(test_transport_manager PRIVATE catch2_main r2r_core)
target_include_directories(test_transport_manager PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_transport_manager PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Registered Transfer Manager Test
add_test(NAME transport_manager COMMAND test_transport_manager)

set_tests_properties(transport_manager
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# --- New: Guardian Security Surveillance Test ---
add_executable(test_guardian test_guardian.cpp)
target_link_libraries(test_guardian PRIVATE catch2_main r2r_core)
target_include_directories(test_guardian PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_guardian PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Registered Guardian Test
add_test(NAME guardian COMMAND test_guardian)

set_tests_properties(guardian
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# --- Add: TaskRegistry Test ---
add_executable(test_task_registry test_task_registry.cpp)
target_link_libraries(test_task_registry PRIVATE catch2_main r2r_core)
target_include_directories(test_task_registry PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_task_registry PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Registered TaskRegistry Test
add_test(NAME task_registry COMMAND test_task_registry)

set_tests_properties(task_registry
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# --- Add: PrimitiveRegistry Test ---
add_executable(test_primitive_registry test_primitive_registry.cpp)
target_link_libraries(test_primitive_registry PRIVATE catch2_main r2r_core)
target_include_directories(test_primitive_registry PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_primitive_registry PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Registered PrimitiveRegistry Test
add_test(NAME primitive_registry COMMAND test_primitive_registry)

set_tests_properties(primitive_registry
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# --- Add: signal system integration testing ---
add_executable(test_signal_integration test_signal_integration.cpp)
target_link_libraries(test_signal_integration PRIVATE catch2_main r2r_core)
target_include_directories(test_signal_integration PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_signal_integration PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Registration signal integration test
add_test(NAME signal_integration COMMAND test_signal_integration)

set_tests_properties(signal_integration
    PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# Stream-only optional step gate: pure lowering contract, no daemon/model required.
add_executable(test_milestone_plan test_milestone_plan.cpp)
target_link_libraries(test_milestone_plan PRIVATE catch2_main r2r_core)
set_target_properties(test_milestone_plan PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME milestone_plan COMMAND test_milestone_plan)

add_executable(test_foreach_plan test_foreach_plan.cpp)
target_link_libraries(test_foreach_plan PRIVATE catch2_main r2r_core)
set_target_properties(test_foreach_plan PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME foreach_plan COMMAND test_foreach_plan)

add_executable(test_operation_observation test_operation_observation.cpp)
target_link_libraries(test_operation_observation PRIVATE catch2_main r2r_core)
set_target_properties(test_operation_observation PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME operation_observation COMMAND test_operation_observation)
set_tests_properties(operation_observation PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

add_executable(test_flow_asset test_flow_asset.cpp)
target_link_libraries(test_flow_asset PRIVATE catch2_main r2r_core)
target_compile_definitions(test_flow_asset PRIVATE FLOW_GOLDEN_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../../llm_agent/tests/fixtures/flow-assets-v1.json")
set_target_properties(test_flow_asset PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME flow_asset COMMAND test_flow_asset)
set_tests_properties(flow_asset PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

add_executable(test_task_goal test_task_goal.cpp)
target_link_libraries(test_task_goal PRIVATE catch2_main r2r_core)
set_target_properties(test_task_goal PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME task_goal COMMAND test_task_goal)
set_tests_properties(task_goal PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# Run the real generated CLI and PTY wizard; fail rather than silently skip if
# ctest is invoked before building r2r_cli. Python test dependency: PyYAML.
add_test(NAME cli_operation_scaffold
    COMMAND ${CMAKE_COMMAND} -E env
        "R2R_TEST_CLI=$<TARGET_FILE:r2r_cli>"
        "R2R_REQUIRE_CLI_TESTS=1"
        ${Python3_EXECUTABLE} -m unittest discover
        -s "${CMAKE_CURRENT_SOURCE_DIR}/../../llm_agent/tests"
        -p test_cli_scaffold.py -v)
set_tests_properties(cli_operation_scaffold PROPERTIES ENVIRONMENT "R2R_LANG=zh" TIMEOUT 120)

add_test(NAME blob_port_routing_python
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_blob_routing.py")

# Linux power_supply ABI fixtures and real low-SOC scheduling contract.
add_executable(test_linux_battery test_linux_battery.cpp)
target_link_libraries(test_linux_battery PRIVATE catch2_main r2r_core)
target_include_directories(test_linux_battery PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_linux_battery PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME linux_battery COMMAND test_linux_battery)
set_tests_properties(linux_battery PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

add_executable(test_rpc_readiness test_rpc_readiness.cpp)
target_link_libraries(test_rpc_readiness PRIVATE catch2_main r2r_core)
set_target_properties(test_rpc_readiness PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME rpc_readiness COMMAND test_rpc_readiness)
set_tests_properties(rpc_readiness PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_BINARY_DIR}/lib")

# Process management (Job Layer): Injecting clock + false scheduler without touching the network and Python.
add_executable(test_job_manager test_job_manager.cpp)
target_link_libraries(test_job_manager PRIVATE catch2_main r2r_core)
target_include_directories(test_job_manager PRIVATE ${CMAKE_SOURCE_DIR}/r2r_core/include)
add_test(NAME job_manager COMMAND test_job_manager)

# Real subprocess/pipe tests, independent of Python, Zenoh discovery, and model weights.
add_executable(worker_pool_test_worker worker_pool_test_worker.cpp)
target_link_libraries(worker_pool_test_worker PRIVATE r2r_core)
add_executable(test_python_process_pool test_python_process_pool.cpp)
target_link_libraries(test_python_process_pool PRIVATE catch2_main r2r_core)
target_compile_definitions(test_python_process_pool PRIVATE
    R2R_POOL_TEST_WORKER="$<TARGET_FILE:worker_pool_test_worker>")
add_dependencies(test_python_process_pool worker_pool_test_worker)
add_test(NAME python_process_pool COMMAND test_python_process_pool)
set_tests_properties(python_process_pool PROPERTIES TIMEOUT 60)
add_test(NAME primitive_instance_pool_python
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_primitive_instance_pool.py")

set(_pool_test_python_home "${R2R_DEFAULT_PYTHON_HOME}")
add_test(NAME worker_affinity_runtime_python
    COMMAND ${CMAKE_COMMAND} -E env
        "R2R_TEST_WORKER=$<TARGET_FILE:r2r_worker>"
        "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
        ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_worker_affinity_runtime.py")
set_tests_properties(worker_affinity_runtime_python PROPERTIES TIMEOUT 40)

add_test(NAME worker_cpu_affinity_e2e
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/worker_cpu_affinity_e2e/run.py"
        --daemon "$<TARGET_FILE:r2r_daemon>" --python-home "${_pool_test_python_home}")
set_tests_properties(worker_cpu_affinity_e2e PROPERTIES TIMEOUT 60)

add_test(NAME daemon_worker_cpu_allocation_e2e
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/worker_cpu_affinity_e2e/test_allocations.py"
        --daemon "$<TARGET_FILE:r2r_daemon>" --python-home "${_pool_test_python_home}")
set_tests_properties(daemon_worker_cpu_allocation_e2e PROPERTIES TIMEOUT 120)


add_test(NAME native_primitive_e2e
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/native_primitive_e2e/run.py"
        --build "${CMAKE_BINARY_DIR}" --python-home "${_pool_test_python_home}")
set_tests_properties(native_primitive_e2e PROPERTIES TIMEOUT 180)

add_executable(test_native_message_codec test_native_message_codec.cpp)
target_include_directories(test_native_message_codec PRIVATE "${CMAKE_SOURCE_DIR}/cpp_sdk/include")
target_link_libraries(test_native_message_codec PRIVATE catch2_main r2r_core)
set_target_properties(test_native_message_codec PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME native_message_codec COMMAND test_native_message_codec)

add_test(NAME native_mock_inference_e2e
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../../examples/native_mock_inference/tests/run_e2e.py"
        --build "${CMAKE_BINARY_DIR}" --python-home "${_pool_test_python_home}")
set_tests_properties(native_mock_inference_e2e PROPERTIES TIMEOUT 180)

add_executable(spec_validation_probe spec_validation_probe.cpp)
target_link_libraries(spec_validation_probe PRIVATE r2r_core)
add_test(NAME primitive_spec_contract
    COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}"
        ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_spec_validation.py")
set_tests_properties(primitive_spec_contract PROPERTIES TIMEOUT 90)

add_executable(test_cli_completion test_cli_completion.cpp ../src/cli_completion.cpp)
target_link_libraries(test_cli_completion PRIVATE catch2_main r2r_core)
add_test(NAME cli_completion COMMAND test_cli_completion)
add_test(NAME cli_completion_pty
    COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_CLI=$<TARGET_FILE:r2r_cli>"
        ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_cli_completion_pty.py")
set_tests_properties(cli_completion_pty PROPERTIES TIMEOUT 30)

# Standalone resource SDK: no daemon link dependency.
add_executable(test_resources test_resources.cpp)
target_compile_definitions(test_resources PRIVATE R2R_RESOURCE_CONTRACT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/resource_contract.json")
target_include_directories(test_resources PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../cpp_sdk/include")
target_link_libraries(test_resources PRIVATE catch2_main nlohmann_json::nlohmann_json Threads::Threads ${CMAKE_DL_LIBS})
set_target_properties(test_resources PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME resources_cpp COMMAND test_resources)
set_tests_properties(resources_cpp PROPERTIES TIMEOUT 30)
add_test(NAME resources_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_resources.py")
set_tests_properties(resources_python PROPERTIES TIMEOUT 30)
add_test(NAME resource_inference_python
    COMMAND ${Python3_EXECUTABLE} -m unittest discover
        -s "${CMAKE_CURRENT_SOURCE_DIR}/../../examples/resource_inference/tests" -p test_inference.py -v)
set_tests_properties(resource_inference_python PROPERTIES TIMEOUT 30)
add_test(NAME resource_inference_workers
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../../examples/resource_inference/tests/run_workers.py"
        --build "${CMAKE_BINARY_DIR}" --python-home "${_pool_test_python_home}")
set_tests_properties(resource_inference_workers PROPERTIES TIMEOUT 180)

add_test(NAME cli_resource_scaffold
    COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_CLI=$<TARGET_FILE:r2r_cli>"
        ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_resource_scaffold.py")
set_tests_properties(cli_resource_scaffold PROPERTIES ENVIRONMENT "R2R_LANG=zh" TIMEOUT 180)

add_test(NAME cli_scaffold_safety
    COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_CLI=$<TARGET_FILE:r2r_cli>"
        ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_scaffold_safety.py" -v)
set_tests_properties(cli_scaffold_safety PROPERTIES ENVIRONMENT "R2R_LANG=zh" TIMEOUT 180)

# Workflow compiler/interpreter, effect boundaries and process-crash journal recovery.
add_test(NAME workflow_python
    COMMAND ${Python3_EXECUTABLE} -m unittest discover
        -s "${CMAKE_SOURCE_DIR}/workflow/tests" -p "test_*.py" -v)
set_tests_properties(workflow_python PROPERTIES TIMEOUT 30)

add_test(NAME workflow_daemon
    COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}"
        ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_workflow_daemon.py")
set_tests_properties(workflow_daemon PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)

add_executable(test_task_control test_task_control.cpp test_conversation.cpp)
target_include_directories(test_task_control PRIVATE "${CMAKE_SOURCE_DIR}/cpp_sdk/include")
target_link_libraries(test_task_control PRIVATE catch2_main r2r_core)
set_target_properties(test_task_control PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME task_control COMMAND test_task_control)
set_tests_properties(task_control PROPERTIES TIMEOUT 30)
add_test(NAME resident_service_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_resident_service.py")
set_tests_properties(resident_service_python PROPERTIES TIMEOUT 30)
add_test(NAME task_control_e2e COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}" ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_task_control_e2e.py")
set_tests_properties(task_control_e2e PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
add_test(NAME resident_session_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_resident_session_e2e.py")
set_tests_properties(resident_session_e2e PROPERTIES TIMEOUT 100 RUN_SERIAL TRUE)
set(_distributed_fault_env)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(test_drop_task_receipt MODULE drop_task_receipt.cpp)
    target_link_libraries(test_drop_task_receipt PRIVATE zenohc_lib nlohmann_json::nlohmann_json Threads::Threads ${CMAKE_DL_LIBS})
    set(_distributed_fault_env "R2R_TEST_DROP_RECEIPT=$<TARGET_FILE:test_drop_task_receipt>")
endif()
add_test(NAME distributed_results_e2e COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}"
    "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}" ${_distributed_fault_env} ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_distributed_results_e2e.py")
set_tests_properties(distributed_results_e2e PROPERTIES TIMEOUT 140 RUN_SERIAL TRUE)
add_test(NAME task_control_scaffold COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_CLI=$<TARGET_FILE:r2r_cli>" ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_task_control_scaffold.py")
set_tests_properties(task_control_scaffold PROPERTIES TIMEOUT 30)

add_executable(test_device_authority test_device_authority.cpp)
target_link_libraries(test_device_authority PRIVATE catch2_main r2r_core)
set_target_properties(test_device_authority PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
add_test(NAME device_authority COMMAND test_device_authority)
add_test(NAME device_authority_e2e COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}" ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_device_authority_e2e.py")
set_tests_properties(device_authority_e2e PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)

add_test(NAME invocation_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_invocation.py")
add_test(NAME invocation_sdk COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_PYTHON_PACKAGE=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_invocation.py")
set_tests_properties(invocation_python invocation_sdk PROPERTIES TIMEOUT 30)
add_test(NAME task_graph_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_task_graph.py")
add_test(NAME task_graph_sdk COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_PYTHON_PACKAGE=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_task_graph.py")
set_tests_properties(task_graph_python task_graph_sdk PROPERTIES TIMEOUT 30)

add_test(NAME vla_task_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_vla_task.py")
set_tests_properties(vla_task_python PROPERTIES TIMEOUT 30)

add_test(NAME stream_policy_sdk COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_SOURCE_DIR}/examples/stream_policy/test_stream_policy.py")
add_test(NAME stream_policy_python COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_PYTHON_PACKAGE=${CMAKE_SOURCE_DIR}/r2r_core/python_runtime"
    ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/examples/stream_policy/test_stream_policy.py")
set_tests_properties(stream_policy_sdk stream_policy_python PROPERTIES TIMEOUT 30)

add_test(NAME model_arbitration_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_model_arbitration.py")
add_test(NAME model_arbitration_standalone COMMAND ${CMAKE_COMMAND} -E env "PYTHONPATH=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_model_arbitration.py" --standalone)
set_tests_properties(model_arbitration_python model_arbitration_standalone PROPERTIES TIMEOUT 30)
add_test(NAME arbitration_sdk_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_arbitration_sdk.py")
add_test(NAME arbitration_sdk_standalone COMMAND ${CMAKE_COMMAND} -E env "PYTHONPATH=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_arbitration_sdk.py" --standalone)
set_tests_properties(arbitration_sdk_python arbitration_sdk_standalone PROPERTIES TIMEOUT 30)
add_test(NAME arbitration_e2e COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_arbitration_e2e.py")
set_tests_properties(arbitration_e2e PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)

add_test(NAME composition_e2e COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_composition_e2e.py")
set_tests_properties(composition_e2e PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)

add_test(NAME step_lifecycle_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_step_lifecycle.py")
add_test(NAME step_lifecycle_sdk COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_PYTHON_PACKAGE=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_step_lifecycle.py")
set_tests_properties(step_lifecycle_python step_lifecycle_sdk PROPERTIES TIMEOUT 30)
add_test(NAME step_management_e2e COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}"
    "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}" ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_step_management_e2e.py")
set_tests_properties(step_management_e2e PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)

add_executable(test_resource_store test_resource_store.cpp)
target_include_directories(test_resource_store PRIVATE "${CMAKE_SOURCE_DIR}/cpp_sdk/include")
target_link_libraries(test_resource_store PRIVATE catch2_main r2r_core)
add_test(NAME resource_store COMMAND test_resource_store)

add_test(NAME task_management_e2e COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}"
    "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}" ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_task_management_e2e.py")
set_tests_properties(task_management_e2e PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)

add_test(NAME developer_api_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_developer_api.py")
add_test(NAME developer_api_sdk COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_PYTHON_PACKAGE=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_developer_api.py")
set_tests_properties(developer_api_python developer_api_sdk PROPERTIES TIMEOUT 30)

# One distribution contract for single-file and directory Python primitives.
add_test(NAME python_primitive_package
    COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_CLI=$<TARGET_FILE:r2r_cli>"
        ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_python_package.py")
set_tests_properties(python_primitive_package PROPERTIES TIMEOUT 60)
add_test(NAME python_primitive_package_runtime
    COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}"
        "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
        ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_python_package_runtime.py")
set_tests_properties(python_primitive_package_runtime PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)

add_test(NAME session_debug_e2e COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}"
    "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}" ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_session_debug_e2e.py")
set_tests_properties(session_debug_e2e PROPERTIES TIMEOUT 100 RUN_SERIAL TRUE)

# Authoring helpers are verified against standalone SDK and embedded runtime.
add_test(NAME authoring_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_authoring.py")
add_test(NAME authoring_sdk COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_PYTHON_PACKAGE=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_authoring.py")
set_tests_properties(authoring_python authoring_sdk PROPERTIES TIMEOUT 30)

add_executable(test_runtime_resources test_runtime_resources.cpp)
target_link_libraries(test_runtime_resources PRIVATE catch2_main r2r_core)
target_include_directories(test_runtime_resources PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/catch2")
set_target_properties(test_runtime_resources PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME runtime_resources COMMAND test_runtime_resources)

add_executable(test_stream_capture test_stream_capture.cpp)
target_link_libraries(test_stream_capture PRIVATE catch2_main r2r_core)
add_test(NAME stream_capture COMMAND test_stream_capture)
add_test(NAME channel_capture_e2e COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}"
    "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}" ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_channel_capture_e2e.py")
set_tests_properties(channel_capture_e2e PROPERTIES TIMEOUT 150 RUN_SERIAL TRUE)

add_test(NAME developer_contracts COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_SOURCE_DIR}/test_developer_contracts.py")
set_tests_properties(developer_contracts PROPERTIES TIMEOUT 30)

add_executable(test_worker_policy test_worker_policy.cpp)
target_link_libraries(test_worker_policy PRIVATE catch2_main r2r_core)
set_target_properties(test_worker_policy PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME worker_policy COMMAND test_worker_policy)
set_tests_properties(worker_policy PROPERTIES TIMEOUT 10)

add_test(NAME native_handlers_e2e
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/native_handlers_e2e/run.py"
        --build "${CMAKE_BINARY_DIR}" --python-home "${_pool_test_python_home}")
set_tests_properties(native_handlers_e2e PROPERTIES TIMEOUT 180)

add_executable(test_network_transport test_network_transport.cpp)
target_link_libraries(test_network_transport PRIVATE catch2_main r2r_core)
set_target_properties(test_network_transport PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME network_transport_unit COMMAND test_network_transport "[network][unit]")
add_test(NAME network_transport_integration COMMAND test_network_transport "[network][integration]")
set_tests_properties(network_transport_integration PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)

add_executable(test_ros_contracts test_ros_contracts.cpp)
target_include_directories(test_ros_contracts PRIVATE "${CMAKE_SOURCE_DIR}/cpp_sdk/include")
target_link_libraries(test_ros_contracts PRIVATE catch2_main r2r_core)
set_target_properties(test_ros_contracts PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME ros_sdk_contracts COMMAND test_ros_contracts)
target_compile_definitions(test_ros_contracts PRIVATE R2R_PRIMITIVE_ID="R2R.Test.RosContracts")

add_executable(test_memory_store test_memory_store.cpp)
target_link_libraries(test_memory_store PRIVATE catch2_main r2r_core)
set_target_properties(test_memory_store PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME memory_store COMMAND test_memory_store)
add_test(NAME memory_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_memory_e2e.py" -v)
add_test(NAME memory_standalone_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_memory_e2e.py" --standalone -v)
set_tests_properties(memory_e2e memory_standalone_e2e PROPERTIES TIMEOUT 150 RUN_SERIAL TRUE)

add_test(NAME interaction_p0_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_interaction_p0.py")
set_tests_properties(interaction_p0_python PROPERTIES TIMEOUT 60)

add_test(NAME interaction_task_config COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_interaction_config.py")
set_tests_properties(interaction_task_config PROPERTIES TIMEOUT 30)

add_test(NAME camera_stream_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_camera_stream.py")
add_test(NAME camera_stream_standalone COMMAND ${CMAKE_COMMAND} -E env "PYTHONPATH=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_camera_stream.py" --standalone)
set_tests_properties(camera_stream_python camera_stream_standalone PROPERTIES TIMEOUT 30)

add_test(NAME standard_perception_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_standard_perception.py")
add_test(NAME standard_perception_standalone COMMAND ${CMAKE_COMMAND} -E env "PYTHONPATH=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_standard_perception.py" --standalone)
set_tests_properties(standard_perception_python standard_perception_standalone PROPERTIES TIMEOUT 30)

add_test(NAME arbitrator_monitor_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_arbitrator_monitor.py")
add_test(NAME arbitrator_monitor_standalone COMMAND ${CMAKE_COMMAND} -E env "PYTHONPATH=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_arbitrator_monitor.py" --standalone)
set_tests_properties(arbitrator_monitor_python arbitrator_monitor_standalone PROPERTIES TIMEOUT 30)

add_test(NAME schema_driven_arbitration_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/examples/schema_driven_arbitration/tests/test_e2e.py")
set_tests_properties(schema_driven_arbitration_e2e PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)

add_test(NAME scaffold_capabilities COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_CLI=$<TARGET_FILE:r2r_cli>" ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_SOURCE_DIR}/test_scaffold_capabilities.py" -v)
set_tests_properties(scaffold_capabilities PROPERTIES ENVIRONMENT "R2R_LANG=zh" TIMEOUT 120)

add_test(NAME scaffold_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_CLI=$<TARGET_FILE:r2r_cli>"
    "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}" ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_SOURCE_DIR}/test_scaffold_e2e.py")
set_tests_properties(scaffold_e2e PROPERTIES TIMEOUT 120)

add_test(NAME stream_feedback_e2e COMMAND ${CMAKE_COMMAND} -E env
    "PYTHONPATH=${CMAKE_SOURCE_DIR}/python_sdk" "PYTHONHOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/examples/stream_feedback/run_demo.py"
    --build "${CMAKE_BINARY_DIR}")
set_tests_properties(stream_feedback_e2e PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE)

add_test(NAME comprehensive_reception_python COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_SOURCE_DIR}/examples/comprehensive_reception/tests/test_primitives.py")
set_tests_properties(comprehensive_reception_python PROPERTIES TIMEOUT 30)

add_test(NAME comprehensive_reception_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/examples/comprehensive_reception/tests/test_e2e.py")
set_tests_properties(comprehensive_reception_e2e PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)

add_test(NAME dynamic_distributed_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${_distributed_fault_env} ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_dynamic_distributed_e2e.py")
set_tests_properties(dynamic_distributed_e2e PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)
add_test(NAME harness_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_harness.py")
add_test(NAME harness_sdk COMMAND ${CMAKE_COMMAND} -E env "R2R_TEST_PYTHON_PACKAGE=${CMAKE_SOURCE_DIR}/python_sdk"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_harness.py")
set_tests_properties(harness_python harness_sdk PROPERTIES TIMEOUT 30)

add_test(NAME advanced_distributed_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${_distributed_fault_env} ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_advanced_distributed_e2e.py")
set_tests_properties(advanced_distributed_e2e PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE)

add_test(NAME release_materials COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_SOURCE_DIR}/packaging/test_release_materials.py")
set_tests_properties(release_materials PROPERTIES TIMEOUT 60)

add_executable(test_topic_value test_topic_value.cpp)
target_include_directories(test_topic_value PRIVATE "${CMAKE_SOURCE_DIR}/cpp_sdk/include")
target_link_libraries(test_topic_value PRIVATE catch2_main nlohmann_json::nlohmann_json Threads::Threads)
set_target_properties(test_topic_value PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
target_compile_definitions(test_topic_value PRIVATE R2R_PRIMITIVE_ID="R2R.Test.TopicValue")
add_test(NAME topic_value_abi COMMAND test_topic_value)

add_executable(test_native_rpc test_native_rpc.cpp)
target_include_directories(test_native_rpc PRIVATE "${CMAKE_SOURCE_DIR}/cpp_sdk/include")
target_link_libraries(test_native_rpc PRIVATE catch2_main r2r_core)
target_compile_definitions(test_native_rpc PRIVATE R2R_PRIMITIVE_ID="R2R.Test.NativeRpc")
set_target_properties(test_native_rpc PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME native_rpc_contracts COMMAND test_native_rpc)

add_executable(test_local_rpc test_local_rpc.cpp ../src/core/worker_zenoh_bridge.cpp)
target_link_libraries(test_local_rpc PRIVATE catch2_main r2r_core)
set_target_properties(test_local_rpc PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME local_rpc_contracts COMMAND test_local_rpc)
set_tests_properties(local_rpc_contracts PROPERTIES TIMEOUT 60)

add_executable(test_packaged_runtime test_packaged_runtime.cpp)
target_link_libraries(test_packaged_runtime PRIVATE catch2_main r2r_core)
add_test(NAME packaged_runtime COMMAND test_packaged_runtime)
set_tests_properties(packaged_runtime PROPERTIES TIMEOUT 10)

add_executable(runtime_libraries_probe runtime_libraries_probe.cpp)
target_link_libraries(runtime_libraries_probe PRIVATE r2r_core)
add_test(NAME runtime_libraries COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_SOURCE_DIR}/packaging/test_runtime_libraries.py"
    --probe $<TARGET_FILE:runtime_libraries_probe>)
set_tests_properties(runtime_libraries PROPERTIES TIMEOUT 90)

add_test(NAME management_defaults COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_SOURCE_DIR}/test_management_defaults.py")
set_tests_properties(management_defaults PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)

add_test(NAME cli_internationalization
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_cli_i18n.py $<TARGET_FILE:r2r_cli>)
add_test(NAME cli_translation_catalog
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../locales/compile_catalog.py --check)

add_test(NAME task_authoring_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_task_authoring_e2e.py")
set_tests_properties(task_authoring_e2e PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)

add_executable(test_primitive_distribution test_primitive_distribution.cpp)
target_link_libraries(test_primitive_distribution PRIVATE catch2_main r2r_core)
set_target_properties(test_primitive_distribution PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
target_compile_definitions(test_primitive_distribution PRIVATE R2R_DISTRIBUTION_PYTHON_HOME="${_pool_test_python_home}")
add_dependencies(test_primitive_distribution r2r_worker)
add_test(NAME primitive_distribution COMMAND test_primitive_distribution)
set_tests_properties(primitive_distribution PROPERTIES TIMEOUT 60)

add_test(NAME primitive_distribution_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_primitive_distribution_e2e.py")
set_tests_properties(primitive_distribution_e2e PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE)

add_executable(test_scheduling_runtime test_scheduling_runtime.cpp)
target_link_libraries(test_scheduling_runtime PRIVATE catch2_main r2r_core)
set_target_properties(test_scheduling_runtime PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_test(NAME scheduling_runtime COMMAND test_scheduling_runtime)

add_test(NAME scheduling_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_scheduling_e2e.py")
set_tests_properties(scheduling_e2e PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)

add_test(NAME replica_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_replica_e2e.py")
set_tests_properties(replica_e2e PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)

add_test(NAME native_replica_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_native_replica_e2e.py")
set_tests_properties(native_replica_e2e PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
add_test(NAME native_adapter COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_native_adapter.py")
set_tests_properties(native_adapter PROPERTIES TIMEOUT 90)

add_test(NAME stream_processing_python COMMAND ${CMAKE_COMMAND} -E env
    "PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/../python_runtime"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_stream_processing.py")
set_tests_properties(stream_processing_python PROPERTIES TIMEOUT 30)

add_test(NAME replica_stream_python COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_replica_stream.py")
set_tests_properties(replica_stream_python PROPERTIES TIMEOUT 30)

foreach(_stage_package python_runtime sdk)
    if(_stage_package STREQUAL "sdk")
        set(_stage_path "${CMAKE_SOURCE_DIR}/python_sdk")
    else()
        set(_stage_path "${CMAKE_CURRENT_SOURCE_DIR}/../python_runtime")
    endif()
    add_test(NAME replica_stage_${_stage_package} COMMAND ${CMAKE_COMMAND} -E env
        "PYTHONPATH=${_stage_path}" ${Python3_EXECUTABLE} -m pytest -q
        "${CMAKE_CURRENT_SOURCE_DIR}/test_replica_stage.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_replica_stage_protocol.py")
    set_tests_properties(replica_stage_${_stage_package} PROPERTIES TIMEOUT 30)
endforeach()
add_test(NAME replica_stage_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}"
    ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_replica_stage_e2e.py")
set_tests_properties(replica_stage_e2e PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)

add_test(NAME reentrant_example_e2e COMMAND ${CMAKE_COMMAND} -E env
    "R2R_TEST_BUILD=${CMAKE_BINARY_DIR}" "R2R_TEST_CLI=$<TARGET_FILE:r2r_cli>"
    "R2R_TEST_PYTHON_HOME=${_pool_test_python_home}" ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_SOURCE_DIR}/test_reentrant_example_e2e.py")
set_tests_properties(reentrant_example_e2e PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
