cmake_minimum_required(VERSION 3.16)
project(ResourceInference LANGUAGES CXX)
find_package(R2RPrimitiveSDK CONFIG REQUIRED)
r2r_add_primitive(ResourceInference SOURCES primitive.cpp MANIFEST r2r_package.yaml)
