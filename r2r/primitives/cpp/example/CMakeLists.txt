cmake_minimum_required(VERSION 3.16)
project(CppEcho LANGUAGES CXX)
find_package(R2RPrimitiveSDK CONFIG REQUIRED)
r2r_add_primitive(CppEcho SOURCES R2R_Example_CppEcho.cpp MANIFEST r2r_package.yaml)
