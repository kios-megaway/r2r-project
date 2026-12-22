cmake_minimum_required(VERSION 3.8)
project(r2r_msgs)

# R2R extended message type ROS2 interface. msg/ refers to a symbol link to r2r/msgs/r2r_msgs/msg:
# R2R runs the same .msg, the structure (RIHS01 Hash) naturally, and bridge is only able to byte.
find_package(ament_cmake REQUIRED)
find_package(rosidl_default_generators REQUIRED)
find_package(builtin_interfaces REQUIRED)
find_package(std_msgs REQUIRED)
find_package(sensor_msgs REQUIRED)

file(GLOB _msg_files RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} msg/*.msg)
list(SORT _msg_files)
rosidl_generate_interfaces(${PROJECT_NAME}
  ${_msg_files}
  DEPENDENCIES builtin_interfaces std_msgs sensor_msgs)

ament_export_dependencies(rosidl_default_runtime)
ament_package()
