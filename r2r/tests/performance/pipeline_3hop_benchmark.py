#!/usr/bin/env python3
"""Stage 2 (Python AI Inference Worker) for the 3-hop Embodied AI Closed-Loop Pipeline (Experiment E).

Receives upstream binary sensor frame from P1 (C++), accesses its bytes via zero-copy
memoryview / numpy.frombuffer view, validates header & 16-point deterministic checksum,
simulates controllable AI inference latency T_infer (or lightweight NumPy tensor op),
and publishes a 256-byte structured control/action frame to P3 (C++).

Supports 3 backends:
  - r2r_shm   : r2r_worker_zenoh with transport="shm" (Task-Graph 1-to-1 same-node SHM)
  - r2r_zenoh : r2r_worker_zenoh with transport="zenoh" (free Topic over Zenoh TCP)
  - ros       : rclpy with std_msgs/msg/UInt8MultiArray (Reliable + Volatile QoS)
"""
import argparse
import ctypes
import json
import os
from pathlib import Path
import resource
import signal
import struct
import threading
import time

import numpy as np

FLAG_DATA = 0
FLAG_PROBE = 1
FLAG_STOP = 2
UP_HDR_FMT = '<QqQQ'
UP_HDR_SIZE = struct.calcsize(UP_HDR_FMT)  # 32 bytes
DOWN_HDR_FMT = '<QqqqQQ'
DOWN_HDR_SIZE = struct.calcsize(DOWN_HDR_FMT)  # 48 bytes
DOWNSTREAM_BYTES = 256
DOWN_TAIL_PAD = b'\x00' * (DOWNSTREAM_BYTES - DOWN_HDR_SIZE)

stopping = threading.Event()


def monotonic_ns():
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC)


def read_proc_resources():
    ru = resource.getrusage(resource.RUSAGE_SELF)
    cpu_s = ru.ru_utime + ru.ru_stime
    text = Path(f'/proc/{os.getpid()}/stat').read_text()
    fields = text[text.rfind(')') + 2:].split()
    rss_mib = int(fields[21]) * os.sysconf('SC_PAGESIZE') / (1024.0 * 1024.0)
    return cpu_s, rss_mib


def write_ready(path):
    if not path:
        return
    p = Path(path)
    tmp = p.with_suffix(p.suffix + '.tmp')
    tmp.write_text(f'{os.getpid()}\n')
    tmp.replace(p)


def write_json(path, obj):
    text = json.dumps(obj, indent=2) + '\n'
    if not path:
        print(text, flush=True)
        return
    p = Path(path)
    tmp = p.with_suffix(p.suffix + '.tmp')
    tmp.write_text(text)
    tmp.replace(p)


def compute_sample_offsets(size):
    """Precompute the exact 16 byte offsets validated identically to C++."""
    if size <= UP_HDR_SIZE:
        return np.array([], dtype=np.int64)
    body = size - UP_HDR_SIZE
    offsets = [UP_HDR_SIZE, size - 1]
    for k in range(1, 15):
        pos = UP_HDR_SIZE + (body * k) // 15
        if pos < size:
            offsets.append(pos)
    return np.array(offsets, dtype=np.int64)


def sleep_precise_ms(ms):
    if ms <= 0.0:
        return
    target = monotonic_ns() + int(round(ms * 1e6))
    # Sleep coarse portion, then spin final 150us for repeatable inference pacing
    coarse_ns = target - 150_000
    now = monotonic_ns()
    if coarse_ns > now:
        time.sleep((coarse_ns - now) / 1e9)
    while monotonic_ns() < target:
        pass


def build_down_frame(seq, t0_ns, t1_ns, t2_ns, flags, checksum):
    return struct.pack(DOWN_HDR_FMT, seq, t0_ns, t1_ns, t2_ns, flags, checksum) + DOWN_TAIL_PAD


def process_frame_view(buf_view, expected_size, offsets, infer_ms, real_op_weights=None):
    """Inspect upstream bytes via memoryview / np.frombuffer without copying the payload."""
    arr = np.frombuffer(buf_view, dtype=np.uint8)
    if arr.size < UP_HDR_SIZE:
        return None
    seq, t0_ns, flags, _ = struct.unpack_from(UP_HDR_FMT, buf_view, 0)
    if flags == FLAG_STOP:
        return (seq, t0_ns, flags, 0)
    if arr.size != expected_size:
        return (seq, t0_ns, flags, 0xDEAD)
    checksum = int(arr[offsets].sum(dtype=np.uint64)) if offsets.size else 0
    if flags == FLAG_DATA:
        if real_op_weights is not None:
            # Lightweight deterministic tensor normalization + tiny MLP forward pass (E3 optional)
            sample = arr[UP_HDR_SIZE:UP_HDR_SIZE + 4096].astype(np.float32) * (1.0 / 255.0)
            h = np.maximum(0.0, sample @ real_op_weights[0])
            _ = h @ real_op_weights[1]
        if infer_ms > 0.0:
            sleep_precise_ms(infer_ms)
    return (seq, t0_ns, flags, checksum)


def run_r2r(args, offsets, weights):
    import r2r_worker_zenoh as transport

    use_shm = (args.backend == 'r2r_shm')
    if use_shm:
        # Ensure SHM capacity matches C++ P1 (16 MiB for 4 MiB frames, 64 MiB for >=8 MiB)
        if args.shm_capacity_mb > 0:
            cap_mb = args.shm_capacity_mb
        elif args.bytes >= (8 << 20):
            cap_mb = 64
        elif args.bytes >= (2 << 20):
            cap_mb = 16
        elif args.bytes >= (512 << 10):
            cap_mb = 8
        else:
            cap_mb = 4
        os.environ['R2R_SHM_CAPACITY_MB'] = str(cap_mb)
        transport.declare_subscriber('up', f'{args.prefix}/p1_to_p2', 'shm')
        transport.declare_publisher('down', f'{args.prefix}/p2_to_p3', 'shm')
        # Verify actual transport did not silently fall back to Zenoh
        actual_up = transport.transport_of('up')
        actual_down = transport.transport_of('down')
        if actual_up != 'shm' or actual_down != 'shm':
            raise RuntimeError(f'SHM fallback detected: up={actual_up}, down={actual_down}')
    else:
        cfg = {
            'mode': 'peer',
            'scouting': {'multicast': {'enabled': False}, 'gossip': {'enabled': False}, 'delay': 0},
            'connect': {'endpoints': [args.endpoint]},
            'listen': {'endpoints': [args.listen_endpoint] if args.listen_endpoint else []},
        }
        transport.open(json.dumps(cfg))
        q_bytes = max(128 << 20, args.bytes * 16)
        transport.declare_subscriber('up', f'r2r/pipe/{args.prefix}/p1_to_p2', 'zenoh', 64, q_bytes, 'drop_oldest', '')
        transport.declare_publisher('down', f'r2r/pipe/{args.prefix}/p2_to_p3', 'zenoh')

    write_ready(args.ready)
    cpu0, rss0 = read_proc_resources()
    t_start = monotonic_ns()
    processed = 0
    read_fn = getattr(transport, 'read_view', transport.read)

    try:
        while not stopping.is_set():
            frame = read_fn('up', 200)
            if frame is None:
                continue
            t1_ns = monotonic_ns()
            res = process_frame_view(memoryview(frame), args.bytes, offsets, args.infer_ms, weights)
            if res is None:
                continue
            seq, t0_ns, flags, checksum = res
            t2_ns = monotonic_ns()
            down = build_down_frame(seq, t0_ns, t1_ns, t2_ns, flags, checksum)
            transport.publish('down', down)
            if flags == FLAG_STOP:
                break
            if flags == FLAG_DATA:
                processed += 1
    finally:
        cpu1, rss1 = read_proc_resources()
        elapsed_s = (monotonic_ns() - t_start) / 1e9
        out = {
            'role': 'p2',
            'backend': args.backend,
            'transport_up': transport.transport_of('up'),
            'transport_down': transport.transport_of('down'),
            'bytes': args.bytes,
            'infer_ms': args.infer_ms,
            'real_op': args.real_op,
            'processed': processed,
            'elapsed_s': elapsed_s,
            'cpu_s': cpu1 - cpu0,
            'rss_before_mib': rss0,
            'rss_after_mib': rss1,
            'pid': os.getpid(),
        }
        write_json(args.out, out)
        time.sleep(0.1)
        transport.close()


def run_ros(args, offsets, weights):
    import rclpy
    from rclpy.executors import SingleThreadedExecutor
    from rclpy.qos import DurabilityPolicy, QoSProfile, ReliabilityPolicy
    from rclpy.signals import SignalHandlerOptions
    from rclpy.utilities import get_rmw_implementation_identifier
    from std_msgs.msg import UInt8MultiArray

    rclpy.init(signal_handler_options=SignalHandlerOptions.NO)
    node = rclpy.create_node(f'pipe_{args.prefix}_p2')
    qos = QoSProfile(depth=16, reliability=ReliabilityPolicy.RELIABLE, durability=DurabilityPolicy.VOLATILE)
    pub = node.create_publisher(UInt8MultiArray, f'/{args.prefix}/p2_to_p3', qos)

    stop_seen = threading.Event()
    processed = [0]
    cpu0, rss0 = read_proc_resources()
    t_start = monotonic_ns()

    def on_msg(msg):
        t1_ns = monotonic_ns()
        # msg.data in rclpy UInt8MultiArray is array('B') which supports buffer protocol (memoryview)
        res = process_frame_view(memoryview(msg.data), args.bytes, offsets, args.infer_ms, weights)
        if res is None:
            return
        seq, t0_ns, flags, checksum = res
        t2_ns = monotonic_ns()
        down_bytes = build_down_frame(seq, t0_ns, t1_ns, t2_ns, flags, checksum)
        out_msg = UInt8MultiArray()
        out_msg.data = down_bytes
        pub.publish(out_msg)
        if flags == FLAG_STOP:
            stop_seen.set()
            return
        if flags == FLAG_DATA:
            processed[0] += 1

    sub = node.create_subscription(UInt8MultiArray, f'/{args.prefix}/p1_to_p2', on_msg, qos)
    executor = SingleThreadedExecutor()
    executor.add_node(node)
    spin_thread = threading.Thread(target=executor.spin, daemon=True)
    spin_thread.start()
    write_ready(args.ready)

    rmw_id = get_rmw_implementation_identifier()
    try:
        while not stopping.is_set() and not stop_seen.is_set():
            stop_seen.wait(timeout=0.05)
    finally:
        cpu1, rss1 = read_proc_resources()
        elapsed_s = (monotonic_ns() - t_start) / 1e9
        out = {
            'role': 'p2',
            'backend': 'ros',
            'rmw': rmw_id,
            'bytes': args.bytes,
            'infer_ms': args.infer_ms,
            'real_op': args.real_op,
            'processed': processed[0],
            'elapsed_s': elapsed_s,
            'cpu_s': cpu1 - cpu0,
            'rss_before_mib': rss0,
            'rss_after_mib': rss1,
            'pid': os.getpid(),
        }
        write_json(args.out, out)
        time.sleep(0.1)
        executor.shutdown(timeout_sec=3)
        spin_thread.join(timeout=3)
        node.destroy_subscription(sub)
        node.destroy_node()
        rclpy.shutdown()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--backend', required=True, choices=['r2r_shm', 'r2r_zenoh', 'ros'])
    p.add_argument('--prefix', required=True)
    p.add_argument('--endpoint', default='')
    p.add_argument('--listen-endpoint', default='')
    p.add_argument('--bytes', type=int, required=True)
    p.add_argument('--infer-ms', type=float, default=0.0)
    p.add_argument('--real-op', action='store_true')
    p.add_argument('--shm-capacity-mb', type=int, default=0)
    p.add_argument('--ready', default='')
    p.add_argument('--out', default='')
    args = p.parse_args()

    signal.signal(signal.SIGTERM, lambda *_: stopping.set())
    signal.signal(signal.SIGINT, lambda *_: stopping.set())

    offsets = compute_sample_offsets(args.bytes)
    weights = None
    if args.real_op:
        rng = np.random.default_rng(20261209)
        w1 = rng.standard_normal((4096, 128), dtype=np.float32) * 0.02
        w2 = rng.standard_normal((128, 16), dtype=np.float32) * 0.05
        weights = (w1, w2)

    if args.backend in ('r2r_shm', 'r2r_zenoh'):
        run_r2r(args, offsets, weights)
    else:
        run_ros(args, offsets, weights)


if __name__ == '__main__':
    main()
