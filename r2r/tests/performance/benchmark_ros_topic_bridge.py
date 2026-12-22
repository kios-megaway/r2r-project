#!/usr/bin/env python3
"""Measure conversion and queue handoff cost, optionally against a Git revision."""
import argparse
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import threading
import time
import types

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / 'r2r_core/python_runtime'), str(ROOT / 'ros2/ros2_r2r_bridge')]
from r2r.msg import default_registry, encode_cdr, geometry_msgs, sensor_msgs
from ros2_r2r_bridge.queues import ForwardQueue


def module(ref):
    source = 'ros2/ros2_r2r_bridge/ros2_r2r_bridge/convert.py'
    if ref:
        text = subprocess.check_output(['git', '-C', str(ROOT), 'show', ref + ':' + source], text=True)
        result = types.ModuleType('baseline_convert')
        exec(compile(text, source, 'exec'), result.__dict__)
        return result
    from ros2_r2r_bridge import convert
    return convert


def measure(function, iterations, samples):
    for _ in range(min(iterations, 100)):
        function()
    timings = []
    for _ in range(samples):
        start = time.perf_counter_ns()
        for _ in range(iterations):
            function()
        timings.append((time.perf_counter_ns() - start) / iterations / 1000)
    return dict(median_us=statistics.median(timings), min_us=min(timings), max_us=max(timings))


def main(args):
    os.environ['R2R_TYPE_CHECK'] = 'strict'
    os.environ['R2R_BLOB_THRESHOLD_KB'] = '0'
    reg = default_registry()
    inputs = [('twist', 'geometry_msgs/msg/Twist', geometry_msgs.Twist(linear=geometry_msgs.Vector3(x=1.25)), args.iterations),
              ('image_1MiB', 'sensor_msgs/msg/Image', sensor_msgs.Image(height=1024, width=1024, encoding='mono8', step=1024, data=b'x' * 1048576), max(10, args.iterations // 100))]
    result = dict(samples=args.samples, iterations=args.iterations, modes={})
    for name, ref in ([('baseline', args.baseline_ref)] if args.baseline_ref else []) + [('current', None)]:
        implementation = module(ref)
        rows = {}
        for label, type_name, message, iterations in inputs:
            converter = implementation.Converter(type_name, reg)
            cdr = encode_cdr(type_name, message)
            frame = converter.ros_to_r2r(cdr)
            rows[label] = dict(bytes=len(cdr),
                ros_to_r2r=measure(lambda: converter.ros_to_r2r(cdr), iterations, args.samples),
                r2r_to_ros=measure(lambda: converter.r2r_to_ros(frame), iterations, args.samples))
            guard = implementation.EchoGuard()
            def echo():
                guard.mark(cdr)
                assert guard.is_echo(cdr)
            rows[label]['both_echo_mark_check'] = measure(echo, iterations, args.samples)
        result['modes'][name] = rows
    # One producer and one forwarding worker, mirroring the ROS callback handoff.
    queue = ForwardQueue(max_messages=1024)
    delays = []
    def receive():
        while True:
            stamp = queue.get()
            if stamp is None:
                break
            delays.append((time.perf_counter_ns() - int.from_bytes(stamp, 'little')) / 1000)
    thread = threading.Thread(target=receive)
    thread.start()
    for _ in range(1000):
        queue.put(time.perf_counter_ns().to_bytes(8, 'little'))
        time.sleep(.0001)
    end = time.monotonic() + 2
    while len(delays) < 1000 and time.monotonic() < end:
        time.sleep(.001)
    queue.close()
    thread.join()
    result['queue_handoff'] = dict(samples=len(delays), median_us=statistics.median(delays), p95_us=sorted(delays)[int((len(delays)-1)*.95)])
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--baseline-ref')
    parser.add_argument('--samples', type=int, default=9)
    parser.add_argument('--iterations', type=int, default=10000)
    args = parser.parse_args()
    if args.samples < 1 or args.iterations < 1:
        parser.error('samples and iterations must be positive')
    main(args)
