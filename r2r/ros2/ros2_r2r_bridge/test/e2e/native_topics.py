#!/usr/bin/env python3
"""Real ROS/Daemon/Native topics; only processes created here are stopped.

Build the ROS workspace first, then pass its install/setup.bash with --ros-install.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[4]
HERE = Path(__file__).resolve().parent
ID = 'R2R.Test.RosTopics__tests'


def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def wait(check, timeout=30):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        value = check()
        if value:
            return value
        time.sleep(.05)
    raise TimeoutError('ROS topic test condition timed out')


def ros_probe(root):
    sys.path.insert(0, str(ROOT / 'ros2/ros2_r2r_bridge'))
    import rclpy
    from rclpy.node import Node
    from geometry_msgs.msg import Twist
    from r2r_msgs.msg import Tensor
    from ros2_r2r_bridge.node import BridgeNode
    from rclpy.executors import SingleThreadedExecutor
    import statistics
    rclpy.init(args=['--ros-args', '-p', 'config:=' + str(root / 'bridge.yaml'), '-p', 'stats_period_s:=1.0'])
    bridge = BridgeNode()
    probe = Node('native_topic_probe')
    counts = dict(twists=0, tensors=0, looped=0)
    latencies = []
    def twist(message):
        assert message.linear.x == 1.5
        counts['twists'] += 1
        latencies.append((time.monotonic() - message.linear.y) * 1000)
    def tensor(message):
        assert bytes(message.data) == bytes(range(256)) * 256
        counts['tensors'] += 1
    def loop(message):
        assert message.linear.x == .75
        counts['looped'] += 1
    probe.create_subscription(Twist, '/native_out', twist, 32)
    probe.create_subscription(Tensor, '/native_tensor_out', tensor, 32)
    probe.create_subscription(Twist, '/native_loop', loop, 32)
    outgoing = probe.create_publisher(Twist, '/native_in', 32)
    large = probe.create_publisher(Tensor, '/native_tensor_in', 32)
    def publish():
        message = Twist()
        message.linear.x, message.linear.y = 1.5, time.monotonic()
        outgoing.publish(message)
    probe.create_timer(.05, publish)
    probe.create_timer(.25, lambda: large.publish(Tensor(dtype='uint8', shape=[65536], strides=[1], data=bytes(range(256)) * 256)))
    executor = SingleThreadedExecutor()
    executor.add_node(bridge)
    executor.add_node(probe)
    try:
        until = time.monotonic() + 20
        (root / 'ros_ready').touch()
        while time.monotonic() < until:
            executor.spin_once(timeout_sec=.05)
            if (root / 'finish').exists():
                break
        for _ in range(5):
            executor.spin_once(timeout_sec=.05)
        assert counts['twists'] >= 5 and counts['tensors'] >= 2 and 5 <= counts['looped'] <= 20, counts
        result = dict(counts, roundtrip_median_ms=statistics.median(latencies),
                      roundtrip_p95_ms=sorted(latencies)[int((len(latencies)-1)*.95)], stats=bridge.stats())
        (root / 'ros_result.json').write_text(json.dumps(result))
    finally:
        bridge.shutdown()
        executor.shutdown()
        probe.destroy_node()
        bridge.destroy_node()
        rclpy.shutdown()


def main(args):
    build = args.build.resolve()
    sys.path.insert(0, str(ROOT / 'python_sdk'))
    from r2r import DaemonClient, SessionClient
    with tempfile.TemporaryDirectory(prefix='r2r-native-ros-') as directory:
        root = Path(directory)
        log = (root / 'test.log').open('w+')
        processes = []
        env = dict(os.environ, LD_LIBRARY_PATH=str(build / 'lib') + ':' + os.environ.get('LD_LIBRARY_PATH', ''),
                   PYTHONHOME=args.python_home, R2R_ZENOH_ISOLATED='1', R2R_STATE_FILE=str(root / 'state.json'),
                   XDG_CONFIG_HOME=str(root / 'config'), XDG_STATE_HOME=str(root / 'state'))
        env.pop('PYTHONPATH', None)
        def run(*command):
            subprocess.run([str(x) for x in command], env=env, stdout=log, stderr=log, check=True, timeout=90)
        def start(command, environment):
            process = subprocess.Popen(command, env=environment, stdout=log, stderr=log, start_new_session=True)
            processes.append(process)
            return process
        try:
            cli = build / 'bin/r2r_cli'
            run(cli, 'new', 'primitive', 'R2R.Test.RosTopics', '--lang', 'cpp', '--author', 'tests', '--dir', root / 'source')
            package = root / 'source/R2R_Test_RosTopics__tests'
            shutil.copyfile(HERE / 'native_topic_fixture.cpp', package / 'primitive.cpp')
            (package / 'r2r_package.yaml').write_text('id: ' + ID + '\n' + '\n'.join(k + ': ' + json.dumps(v) for k, v in dict(
                lang='cpp', version='1.0.0', author='tests', summary='Native ROS topic integration', args=[], inputs=[], outputs=[], waits=[], emits=[]).items()))
            run(cli, 'build', package, '--sdk', build / 'sdk')
            run(cli, 'pack', package, '--out', root / 'primitive.tar.gz')
            run(cli, 'install', root / 'primitive.tar.gz', '--dir', root / 'installed')
            (root / 'manifest.json').write_text(json.dumps(dict(uuid='ros_native_' + root.name, morphology=dict(type='Generic'), capabilities=[dict(
                id=ID, implementations=[dict(name='default', profiles=[dict(name='default', quality=1, costs=dict(latency=.01, energy=0, compute=.01))])])])))
            (root / 'tasks.json').write_text('{"tasks": []}')
            endpoint = 'tcp/127.0.0.1:' + str(port())
            configuration = dict(node=dict(manifest_path='manifest.json', log_level='info'),
                network=dict(interface_ip='127.0.0.1', zenoh=dict(mode='peer', listen_port=int(endpoint.rsplit(':', 1)[1])), visualization=dict(port=port())),
                tasks=dict(config_path='tasks.json', journal_dir=str(root / 'sessions')),
                extensions=dict(cpp_primitive_dir=str(root / 'installed'), worker_pool_size=1, worker_pool_min=1, worker_pool_max=1),
                collaboration=dict(bidding_window_ms=20, silent_threshold=0, safety=dict(min_battery_soc=0)),
                security=dict(local_auth=False), time_sync=dict(enabled=False), daemon=dict(socket_path=str(root / 'daemon.sock')))
            (root / 'node.json').write_text(json.dumps(configuration))
            daemon = start([str(build / 'bin/r2r_daemon'), str(root / 'node.json')], env)
            wait(lambda: (root / 'daemon.sock').exists() or daemon.poll() is not None)
            assert daemon.poll() is None
            mappings = [dict(ros=ros, r2r='native_ros/' + topic, type=kind, direction=direction) for ros, topic, kind, direction in [
                ('/native_in', 'in', 'geometry_msgs/msg/Twist', 'ros_to_r2r'),
                ('/native_out', 'out', 'geometry_msgs/msg/Twist', 'r2r_to_ros'),
                ('/native_tensor_in', 'tensor_in', 'r2r_msgs/msg/Tensor', 'ros_to_r2r'),
                ('/native_tensor_out', 'tensor_out', 'r2r_msgs/msg/Tensor', 'r2r_to_ros'),
                ('/native_loop', 'loop', 'geometry_msgs/msg/Twist', 'both')]]
            (root / 'bridge.yaml').write_text(json.dumps(dict(r2r=dict(connect=[endpoint], blob_threshold_kb=1), mappings=mappings)))
            ros_env = dict(os.environ, R2R_ROOT=str(ROOT), R2R_BRIDGE_EXT_DIR=str(build / 'bridge'), ROS_DOMAIN_ID=str(args.domain))
            ros_env.pop('PYTHONHOME', None)
            ros = start(['bash', '-c', 'source "$1" && source "$2" && exec /usr/bin/python3 "$3" --probe "$4"',
                'r2r-ros-test', str(args.ros_setup), str(args.ros_install), str(Path(__file__).resolve()), str(root)], ros_env)
            wait(lambda: (root / 'ros_ready').exists() or ros.poll() is not None)
            assert ros.poll() is None
            client = DaemonClient(socket_path=str(root / 'daemon.sock'))
            sessions = SessionClient(socket_path=str(root / 'daemon.sock'))
            # Give DDS publishers/subscriptions time to match before the finite task.
            time.sleep(.5)
            client.call('inject_plan', dict(plan=dict(steps=[dict(step_id='exchange', action=ID)])))
            summary = wait(lambda: next((s for s in sessions.list()['sessions'] if s['status'] in ('COMPLETED', 'FAILED')), None))
            report = sessions.get(summary['session_id'])
            (root / 'finish').touch()
            ros_status = ros.wait(timeout=15)
            assert summary['status'] == 'COMPLETED', report
            assert ros_status == 0
            result = json.loads((root / 'ros_result.json').read_text())
            assert result['looped'] <= 20
            print(json.dumps(dict(ros=result, native=sessions.events(summary['session_id'])['events'][-2:]), indent=2))
            print('PASS: ROS↔Native CDR topics, external Blob materialization and identical-message loop suppression')
        except BaseException:
            log.flush()
            log.seek(0)
            print(log.read()[-14000:], file=sys.stderr)
            raise
        finally:
            for process in reversed(processes):
                if process.poll() is None:
                    os.killpg(process.pid, signal.SIGTERM)
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        os.killpg(process.pid, signal.SIGKILL)
                        process.wait()
            log.close()


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == '--probe':
        ros_probe(Path(sys.argv[2]))
    else:
        parser = argparse.ArgumentParser()
        parser.add_argument('--build', type=Path, required=True)
        parser.add_argument('--ros-setup', type=Path, default=Path('/opt/ros/humble/setup.bash'))
        parser.add_argument('--ros-install', type=Path, required=True)
        parser.add_argument('--python-home', default='/usr/local')
        parser.add_argument('--domain', type=int, default=173)
        main(parser.parse_args())
