from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument
from launch.substitutions import LaunchConfiguration
from launch_ros.actions import Node


def generate_launch_description():
    return LaunchDescription([
        DeclareLaunchArgument("config", default_value="", description="bridge YAML（空=包内示例）"),
        DeclareLaunchArgument("r2r_root", default_value="", description="R2R 目录（空=配置或 R2R_ROOT）"),
        Node(package="ros2_r2r_bridge", executable="bridge", name="ros2_r2r_bridge", output="screen",
             parameters=[{"config": LaunchConfiguration("config"),
                          "r2r_root": LaunchConfiguration("r2r_root")}]),
    ])
