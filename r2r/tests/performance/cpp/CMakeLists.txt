cmake_minimum_required(VERSION 3.16)
project(r2r_benchmark_interfaces LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(ament_cmake REQUIRED)
find_package(rosidl_default_generators REQUIRED)
find_package(rclcpp REQUIRED)
find_package(rclcpp_action REQUIRED)
find_package(std_msgs REQUIRED)
find_package(spdlog REQUIRED)
find_package(OpenSSL REQUIRED)
if(NOT R2R_BUILD OR NOT R2R_SOURCE)
  message(FATAL_ERROR "Pass -DR2R_BUILD=... -DR2R_SOURCE=...")
endif()
if(NOT CMAKE_BUILD_TYPE STREQUAL "Release")
  message(FATAL_ERROR "Build benchmarks with -DCMAKE_BUILD_TYPE=Release")
endif()
rosidl_generate_interfaces(${PROJECT_NAME} "srv/Echo.srv" "action/Run.action")
rosidl_get_typesupport_target(benchmark_typesupport ${PROJECT_NAME} "rosidl_typesupport_cpp")
add_executable(communication_benchmark communication_benchmark.cpp
  "${R2R_SOURCE}/r2r_core/src/core/worker_zenoh_bridge.cpp"
  "${R2R_SOURCE}/r2r_core/src/core/shm_ring_buffer.cpp")
ament_target_dependencies(communication_benchmark rclcpp rclcpp_action std_msgs)
target_include_directories(communication_benchmark PRIVATE
  "${R2R_SOURCE}/cpp_sdk/include" "${R2R_SOURCE}/r2r_core/include"
  "${R2R_SOURCE}/deps/zenoh-c/include" "${R2R_SOURCE}/deps/zenoh-cpp/include")
target_compile_definitions(communication_benchmark PRIVATE
  ZENOHCXX_ZENOHC ZENOH_UNSTABLE_API ZENOHC_UNSTABLE_API
  R2R_PRIMITIVE_ID="R2R.Benchmark.Communication")
target_link_libraries(communication_benchmark "${benchmark_typesupport}" spdlog::spdlog OpenSSL::Crypto
  "${R2R_BUILD}/lib/libr2r_core.so" "${R2R_BUILD}/lib/libzenohc.so")
add_library(communication_primitive MODULE communication_benchmark.cpp
  "${R2R_SOURCE}/r2r_core/src/core/worker_zenoh_bridge.cpp"
  "${R2R_SOURCE}/r2r_core/src/core/shm_ring_buffer.cpp")
target_include_directories(communication_primitive PRIVATE
  "${R2R_SOURCE}/cpp_sdk/include" "${R2R_SOURCE}/r2r_core/include"
  "${R2R_SOURCE}/deps/zenoh-c/include" "${R2R_SOURCE}/deps/zenoh-cpp/include")
target_compile_definitions(communication_primitive PRIVATE
  ZENOHCXX_ZENOHC ZENOH_UNSTABLE_API ZENOHC_UNSTABLE_API R2R_BENCHMARK_WORKER=1
  R2R_PRIMITIVE_ID="R2R.Benchmark.Communication")
target_link_libraries(communication_primitive spdlog::spdlog OpenSSL::Crypto
  "${R2R_BUILD}/lib/libr2r_core.so" "${R2R_BUILD}/lib/libzenohc.so")
set_target_properties(communication_primitive PROPERTIES PREFIX "")

add_executable(stream_fanout_benchmark stream_fanout_benchmark.cpp
  "${R2R_SOURCE}/r2r_core/src/core/worker_zenoh_bridge.cpp"
  "${R2R_SOURCE}/r2r_core/src/core/shm_ring_buffer.cpp")
ament_target_dependencies(stream_fanout_benchmark rclcpp std_msgs)
target_include_directories(stream_fanout_benchmark PRIVATE
  "${R2R_SOURCE}/r2r_core/include"
  "${R2R_SOURCE}/deps/zenoh-c/include" "${R2R_SOURCE}/deps/zenoh-cpp/include")
target_compile_definitions(stream_fanout_benchmark PRIVATE
  ZENOHCXX_ZENOHC ZENOH_UNSTABLE_API ZENOHC_UNSTABLE_API)
target_link_libraries(stream_fanout_benchmark spdlog::spdlog OpenSSL::Crypto
  "${R2R_BUILD}/lib/libr2r_core.so" "${R2R_BUILD}/lib/libzenohc.so")

add_executable(pipeline_cpp_endpoints pipeline_cpp_endpoints.cpp
  "${R2R_SOURCE}/r2r_core/src/core/worker_zenoh_bridge.cpp"
  "${R2R_SOURCE}/r2r_core/src/core/shm_ring_buffer.cpp")
ament_target_dependencies(pipeline_cpp_endpoints rclcpp std_msgs)
target_include_directories(pipeline_cpp_endpoints PRIVATE
  "${R2R_SOURCE}/r2r_core/include"
  "${R2R_SOURCE}/deps/zenoh-c/include" "${R2R_SOURCE}/deps/zenoh-cpp/include")
target_compile_definitions(pipeline_cpp_endpoints PRIVATE
  ZENOHCXX_ZENOHC ZENOH_UNSTABLE_API ZENOHC_UNSTABLE_API)
target_link_libraries(pipeline_cpp_endpoints spdlog::spdlog OpenSSL::Crypto
  "${R2R_BUILD}/lib/libr2r_core.so" "${R2R_BUILD}/lib/libzenohc.so")

ament_package()
