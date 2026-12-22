# SDK is available directly from the build tree and via cmake --install.
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/sdk/lib/cmake/R2RPrimitiveSDK")
file(COPY include/ DESTINATION "${CMAKE_BINARY_DIR}/sdk/include")
configure_file(cmake/R2RPrimitiveSDKConfig.cmake
    "${CMAKE_BINARY_DIR}/sdk/lib/cmake/R2RPrimitiveSDK/R2RPrimitiveSDKConfig.cmake" COPYONLY)
install(DIRECTORY include/ DESTINATION include)
configure_file(cmake/R2RBundleRuntime.cmake
    "${CMAKE_BINARY_DIR}/sdk/lib/cmake/R2RPrimitiveSDK/R2RBundleRuntime.cmake" COPYONLY)
install(FILES cmake/R2RPrimitiveSDKConfig.cmake cmake/R2RBundleRuntime.cmake DESTINATION lib/cmake/R2RPrimitiveSDK)

# Bundle the header-only JSON dependency: installed SDK users need only a C++17
# compiler and CMake, not any daemon/Eigen/spdlog development packages.
get_target_property(_r2r_json_includes nlohmann_json::nlohmann_json INTERFACE_INCLUDE_DIRECTORIES)
foreach(_r2r_json_root IN LISTS _r2r_json_includes)
    if(IS_DIRECTORY "${_r2r_json_root}/nlohmann")
        file(COPY "${_r2r_json_root}/nlohmann" DESTINATION "${CMAKE_BINARY_DIR}/sdk/include")
        install(DIRECTORY "${_r2r_json_root}/nlohmann" DESTINATION include)
        break()
    endif()
endforeach()
if(NOT EXISTS "${CMAKE_BINARY_DIR}/sdk/include/nlohmann/json.hpp")
    message(FATAL_ERROR "Cannot locate nlohmann/json.hpp to package the C++ SDK")
endif()
