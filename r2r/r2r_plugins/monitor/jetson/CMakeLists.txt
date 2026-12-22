cmake_minimum_required(VERSION 3.16)
project(r2r_jetson_monitor LANGUAGES CXX)

# Standalone monitor plugin; reuse the exact production Linux battery reader.
get_filename_component(R2R_CORE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../../r2r_core" ABSOLUTE)
add_library(jetson_monitor SHARED jetson_backend.cpp
    "${R2R_CORE_PATH}/src/hardware/linux_battery.cpp")
target_compile_features(jetson_monitor PRIVATE cxx_std_17)
target_include_directories(jetson_monitor PRIVATE "${R2R_CORE_PATH}/include")
install(TARGETS jetson_monitor DESTINATION lib/plugins/monitors)
