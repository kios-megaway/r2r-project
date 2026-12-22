"""Forwarder failure/stop tests; no ROS installation or network is required."""
import importlib.util
from pathlib import Path
import sys
import time
import types

import pytest

from ros2_r2r_bridge.convert import BridgeDrop


@pytest.fixture
def Mapping(monkeypatch):
    packages = {}
    for name in ('rclpy', 'rclpy.executors', 'rclpy.node', 'rclpy.qos',
                 'ament_index_python', 'ament_index_python.packages',
                 'rosidl_runtime_py', 'rosidl_runtime_py.utilities'):
        packages[name] = types.ModuleType(name)
        monkeypatch.setitem(sys.modules, name, packages[name])
    packages['rclpy.executors'].ExternalShutdownException = type('ExternalShutdownException', (Exception,), {})
    packages['rclpy.node'].Node = object
    qos = packages['rclpy.qos']
    for name in ('DurabilityPolicy', 'HistoryPolicy', 'QoSProfile', 'ReliabilityPolicy'):
        setattr(qos, name, lambda **kwargs: kwargs)
    qos.qos_profile_sensor_data = object()
    packages['ament_index_python.packages'].get_package_share_directory = lambda package: ''
    packages['rosidl_runtime_py.utilities'].get_message = lambda name: object
    path = Path(__file__).parents[1] / 'ros2_r2r_bridge/node.py'
    spec = importlib.util.spec_from_file_location('ros2_r2r_bridge.test_node', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.Mapping


class Logger:
    def warning(self, message):
        pass


class Node:
    def __init__(self):
        self.published = []
    def create_publisher(self, *args):
        return types.SimpleNamespace(publish=self.published.append)
    def create_subscription(self, *args, **kwargs):
        pass
    def get_logger(self):
        return Logger()


class Zenoh:
    def __init__(self):
        self.sent = []
        self.fail = True
    def declare_subscriber(self, *args, **kwargs):
        self.options = kwargs
    def declare_publisher(self, *args):
        pass
    def publish(self, stream, data):
        if self.fail:
            self.fail = False
            raise RuntimeError('temporary publish failure')
        self.sent.append(data)
        return True
    def read(self, *args):
        time.sleep(.001)
        return None
    def input_queue_stats(self):
        return {}


def test_ros_callback_only_enqueues_and_forwarder_survives_errors(Mapping):
    from collections import Counter
    converter = types.SimpleNamespace(type_name='std_msgs/msg/String', stats=Counter(),
                                      ros_to_r2r=lambda value: value, r2r_to_ros=lambda value: value)
    zenoh = Zenoh()
    mapping = Mapping(Node(), 0, dict(ros='/test', r2r='test', direction='both',
        queue=dict(max_messages=3, max_bytes=1024, overflow_policy='drop_oldest')), converter, zenoh)
    mapping._on_ros(b'failed')
    assert not zenoh.sent and not converter.stats
    mapping.start()
    deadline = time.monotonic() + 1
    while not converter.stats['dropped'] and time.monotonic() < deadline:
        time.sleep(.001)
    assert converter.stats['dropped'] == 1
    assert not mapping.r2r_echo.is_echo(b'failed')
    mapping._on_ros(b'second')
    while not zenoh.sent and time.monotonic() < deadline:
        time.sleep(.001)
    assert zenoh.sent == [b'second']
    assert zenoh.options['queue_max_messages'] == 3
    mapping.stop()
    assert not any(thread.is_alive() for thread in mapping._threads)
