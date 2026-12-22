from glob import glob

from setuptools import setup

package_name = "ros2_r2r_bridge"

setup(
    name=package_name,
    version="0.8.0",
    packages=[package_name],
    data_files=[
        ("share/ament_index/resource_index/packages", ["resource/" + package_name]),
        ("share/" + package_name, ["package.xml"]),
        ("share/" + package_name + "/config", glob("config/*.yaml")),
        ("share/" + package_name + "/launch", glob("launch/*.py")),
    ],
    install_requires=["setuptools"],
    zip_safe=True,
    maintainer="R2R Team",
    maintainer_email="dev@megaway.tech",
    description="ROS 2 and R2R topic, service, action, clock and TF bridge",
    license="Apache-2.0",
    tests_require=["pytest"],
    entry_points={"console_scripts": ["bridge = ros2_r2r_bridge.node:main"]},
)
