#!/usr/bin/env python3
"""Run repeatable sequential transport probes. Requires a ROS-sourced shell."""
import argparse
import json
import os
from pathlib import Path
import platform
import socket
import subprocess
import tempfile
import time
import uuid


def free_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def main(args):
    result = {'host': platform.platform(), 'cpu_affinity': sorted(os.sched_getaffinity(0)),
              'ros_distro': os.environ.get('ROS_DISTRO'), 'samples': args.samples,
              'warmup': 100, 'interval_us': args.interval_us, 'runs': [], 'skipped': [], 'notes': [
                  'Median and tails are RTT/2, not synchronized one-way latency.',
                  'Sequential stop-and-wait payload rate is not saturation throughput.',
                  'SHM and Zenoh use opaque bytes; ROS uses UInt8MultiArray serialization.',
                  'ros_intra uses one process and ownership transfer; all other modes use two processes.',
                  'R2R daemon/Worker scheduling, CDR envelope, encryption and Python are excluded.',
                  'Per-exchange sequence and full payload content are validated inside the RTT interval.',
                  'Probe and R2R ring/bridge source files are compiled in Release; helpers use the existing R2R library.']}
    with tempfile.TemporaryDirectory(prefix='r2r-transport-probe-') as tmp:
        log_path = Path(tmp)/'echo.log'
        for middleware, mode in [('none', 'shm'), ('none', 'zenoh'),
                                 ('rmw_cyclonedds_cpp', 'ros'), ('rmw_fastrtps_cpp', 'ros'),
                                 ('rmw_cyclonedds_cpp', 'ros_intra'),
                                 ('rmw_fastrtps_cpp', 'ros_intra')]:
            if args.modes and mode not in args.modes:
                continue
            if middleware != 'none':
                from ament_index_python.packages import get_package_prefix, PackageNotFoundError
                try:
                    get_package_prefix(middleware)
                except PackageNotFoundError:
                    result['skipped'].append(middleware+' is not installed')
                    continue
            for size in args.sizes:
                for repeat in range(args.repeats):
                    name = 'probe'+uuid.uuid4().hex
                    prefix = '/'+name if mode.startswith('ros') else name
                    port = free_port()
                    env = dict(os.environ, ROS_DOMAIN_ID=str(args.domain), ROS_LOCALHOST_ONLY='1')
                    if middleware != 'none':
                        env['RMW_IMPLEMENTATION'] = middleware
                    env.pop('CYCLONEDDS_URI', None)
                    count = args.samples if size < 1024*1024 else max(100, args.samples//4)
                    base = [str(args.binary.resolve()), mode, 'ping', prefix, str(size), str(count), str(port), str(args.interval_us)]
                    peer = None
                    with log_path.open('w+') as log:
                        try:
                            if mode != 'ros_intra':
                                echo = list(base)
                                echo[2] = 'echo'
                                peer = subprocess.Popen(echo, env=env, stdout=log, stderr=log)
                                time.sleep(.2)
                            proc = subprocess.run(base, env=env, capture_output=True, text=True, timeout=45)
                            if proc.returncode:
                                log.flush()
                                raise RuntimeError(f'{middleware}/{mode}/{size}: {proc.stdout}\n{proc.stderr}\n{log_path.read_text()}')
                            record = json.loads(next(s for s in proc.stdout.splitlines() if s.startswith('{')))
                            record.update(middleware=middleware, repeat=repeat, interval_us=args.interval_us)
                            result['runs'].append(record)
                            print(json.dumps(record), flush=True)
                        finally:
                            if peer:
                                peer.terminate()
                                try:
                                    peer.wait(timeout=3)
                                except subprocess.TimeoutExpired:
                                    peer.kill()
                                    peer.wait()
                    args.out.write_text(json.dumps(result, indent=2)+'\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--samples', type=int, default=1000)
    parser.add_argument('--repeats', type=int, default=3)
    parser.add_argument('--sizes', type=int, nargs='+', default=[64, 4096, 1048576])
    parser.add_argument('--modes', nargs='+', choices=['shm', 'zenoh', 'ros', 'ros_intra'])
    parser.add_argument('--interval-us', type=int, default=0)
    parser.add_argument('--domain', type=int, default=173)
    main(parser.parse_args())
