cmake_minimum_required(VERSION 3.16)
project(NativeMockInference LANGUAGES CXX)
find_package(R2RPrimitiveSDK CONFIG REQUIRED)
add_subdirectory(vendor)
r2r_add_primitive(NativeMockInference
    SOURCES primitive.cpp
    MANIFEST r2r_package.yaml
    LIBRARIES mock_engine
    RUNTIME_LIBRARIES mock_engine mock_score)
