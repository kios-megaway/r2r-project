#!/usr/bin/env python3
"""Orchestrator for R2R vs. ROS 2 Communication Benchmarks (Plans A1, A2, E1, E2).

Features aligned with existing R2R benchmark discipline:
  - Separate OS processes per producer/worker/consumer; no intra-process shortcuts
  - Explicit CPU core affinity via taskset (default: 4,6,8,10 for A1/E; 4,6,8,10,12,14 for A2)
  - Randomized execution order across backends per repeat
  - Both rmw_cyclonedds_cpp and rmw_fastrtps_cpp (using verified overlay if needed)
  - Per-run statistics only (never pooling raw latencies across repeats)
  - Full SHA-256 source/binary fingerprints, aggregate CPU% & RSS, and resume support
"""
import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import time
import uuid

HERE = Path(__file__).resolve().parent
R2R_ROOT = HERE.parents[1]
PROJECT_ROOT = R2R_ROOT.parent
DEFAULT_FASTDDS_OVERLAY = (
    PROJECT_ROOT / 'artifacts/verification/cpp-communication-2026-11-30/fastdds-overlay/opt/ros/humble'
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def save_json(path: Path, obj):
    tmp = path.with_suffix(path.suffix + '.pending')
    tmp.write_text(json.dumps(obj, indent=2, ensure_ascii=False) + '\n')
    tmp.replace(path)


def free_port() -> int:
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def stop_proc(proc):
    if proc is None or proc.poll() is not None:
        return
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    try:
        proc.wait(timeout=6)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            pass


def wait_file(path: Path, procs, timeout_s=25.0):
    deadline = time.monotonic() + timeout_s
    while not path.exists():
        for name, p in procs:
            if p.poll() is not None:
                raise RuntimeError(f'Process {name} exited early with code {p.returncode}')
        if time.monotonic() >= deadline:
            raise TimeoutError(f'Readiness timeout waiting for {path}')
        time.sleep(0.02)


def cleanup_shm_prefix(prefix: str):
    """Best-effort cleanup of any leftover /dev/shm/r2r.* entries from aborted runs."""
    shm_dir = Path('/dev/shm')
    if not shm_dir.is_dir():
        return
    for entry in shm_dir.glob('r2r.*'):
        if prefix in entry.name:
            try:
                entry.unlink()
            except OSError:
                pass


def build_base_env(r2r_build: Path, bench_build: Path, domain_id: int, fastdds_overlay: Path):
    env = dict(os.environ)
    env['ROS_DOMAIN_ID'] = str(domain_id)
    env['ROS_LOCALHOST_ONLY'] = '1'
    env['SPDLOG_LEVEL'] = 'warn'
    env['RCUTILS_LOGGING_SEVERITY_THRESHOLD'] = 'WARN'
    env['R2R_MSGS_DIR'] = str(R2R_ROOT / 'msgs')
    # Strip any custom DDS profiles or R2R security keys for clean default comparisons
    for k in ('R2R_KEY_FILE', 'R2R_ROS_SECRET_FILE', 'CYCLONEDDS_URI',
              'FASTRTPS_DEFAULT_PROFILES_FILE', 'FASTDDS_DEFAULT_PROFILES_FILE',
              'R2R_BENCH_TX_BACKOFF_NS'):
        env.pop(k, None)

    ld_parts = [str(r2r_build / 'lib'), str(bench_build)]
    if fastdds_overlay.is_dir():
        ld_parts.append(str(fastdds_overlay / 'lib'))
        env['AMENT_PREFIX_PATH'] = str(fastdds_overlay) + ':' + env.get('AMENT_PREFIX_PATH', '')
    if env.get('LD_LIBRARY_PATH'):
        ld_parts.append(env['LD_LIBRARY_PATH'])
    env['LD_LIBRARY_PATH'] = ':'.join(ld_parts)

    py_parts = [str(r2r_build / 'bridge'), str(R2R_ROOT / 'r2r_core/python_runtime')]
    if env.get('PYTHONPATH'):
        py_parts.append(env['PYTHONPATH'])
    env['PYTHONPATH'] = ':'.join(py_parts)
    return env


def taskset_wrap(cmd, cpus: str):
    if cpus:
        return ['taskset', '-c', cpus] + cmd
    return cmd


def run_a1_rtt(job, args, base_env, run_dir: Path):
    bin_path = str(args.bench_build / 'stream_fanout_benchmark')
    stack = job['stack']
    size = job['bytes']
    samples = job['samples']
    warmup = job['warmup']
    prefix = 'ae_a1r_' + uuid.uuid4().hex[:12]
    endpoint = f'tcp/127.0.0.1:{free_port()}'

    transport = 'shm' if stack == 'r2r_shm' else ('zenoh' if stack == 'r2r_zenoh' else 'ros')
    env = dict(base_env)
    if stack == 'ros_cyclonedds':
        env['RMW_IMPLEMENTATION'] = 'rmw_cyclonedds_cpp'
    elif stack == 'ros_fastrtps':
        env['RMW_IMPLEMENTATION'] = 'rmw_fastrtps_cpp'

    ready_path = run_dir / 'consumer.ready'
    cons_out = run_dir / 'consumer.json'
    prod_out = run_dir / 'producer.json'

    common = ['--transport', transport, '--mode', 'rtt', '--prefix', prefix,
              '--bytes', str(size), '--samples', str(samples), '--warmup', str(warmup),
              '--topic-congestion', 'block']
    if transport == 'zenoh':
        common += ['--endpoint', endpoint]

    cons_cmd = taskset_wrap([bin_path] + common + ['--role', 'consumer', '--ready', str(ready_path), '--out', str(cons_out)], args.cpus_a1)
    prod_cmd = taskset_wrap([bin_path] + common + ['--role', 'producer', '--out', str(prod_out)], args.cpus_a1)

    cons = prod = None
    try:
        with (run_dir / 'consumer.log').open('w') as clog, (run_dir / 'producer.log').open('w') as plog:
            cons = subprocess.Popen(cons_cmd, env=env, stdout=clog, stderr=subprocess.STDOUT, start_new_session=True)
            wait_file(ready_path, [('consumer', cons)], timeout_s=25)
            prod = subprocess.Popen(prod_cmd, env=env, stdout=plog, stderr=subprocess.STDOUT, start_new_session=True)
            rc = prod.wait(timeout=180)
            if rc != 0:
                raise RuntimeError(f'Producer failed rc={rc}: {(run_dir / "producer.log").read_text()[-500:]}')
            try:
                cons.wait(timeout=15)
            except subprocess.TimeoutExpired:
                stop_proc(cons)
    finally:
        stop_proc(prod)
        stop_proc(cons)
        cleanup_shm_prefix(prefix)

    p_data = json.loads(prod_out.read_text())
    c_data = json.loads(cons_out.read_text()) if cons_out.exists() else {'cpu_s': 0.0, 'elapsed_s': 0.0, 'rss_before_mib': 0.0, 'rss_after_mib': 0.0}
    elapsed = max(p_data['elapsed_s'], 1e-9)
    # Normalize each process's CPU against its own measurement window to avoid warmup skew
    p_cpu_pct = p_data['cpu_s'] / elapsed * 100.0
    c_elapsed = max(c_data.get('elapsed_s', 0.0), elapsed)
    c_cpu_pct = c_data.get('cpu_s', 0.0) / c_elapsed * 100.0
    agg_cpu_pct = p_cpu_pct + c_cpu_pct
    agg_rss_mib = p_data['rss_after_mib'] + c_data.get('rss_after_mib', 0.0)
    if p_data['corrupted_count'] != 0 or p_data['received_count'] != samples:
        raise RuntimeError(f'Validation failed: corrupted={p_data["corrupted_count"]} recv={p_data["received_count"]}/{samples}')

    return {
        'experiment': 'A1_rtt',
        'stack': stack,
        'bytes': size,
        'samples': samples,
        'warmup': warmup,
        'sent_count': p_data['sent_count'],
        'received_count': p_data['received_count'],
        'corrupted_count': p_data['corrupted_count'],
        'half_rtt_us_mean': p_data['half_rtt_us_mean'],
        'half_rtt_us_p50': p_data['half_rtt_us_p50'],
        'half_rtt_us_p95': p_data['half_rtt_us_p95'],
        'half_rtt_us_p99': p_data['half_rtt_us_p99'],
        'half_rtt_us_p999': p_data['half_rtt_us_p999'],
        'half_rtt_us_max': p_data['half_rtt_us_max'],
        'throughput_mib_s': p_data['throughput_mib_s'],
        'elapsed_s': p_data['elapsed_s'],
        'aggregate_cpu_core_percent': agg_cpu_pct,
        'aggregate_rss_mib': agg_rss_mib,
        'shm_capacity': p_data.get('shm_capacity', 0),
        'producer': p_data,
        'consumer': c_data,
    }


def run_periodic_fanout(job, args, base_env, run_dir: Path):
    """Handles both A1-b (fanout=1, 30/60 Hz) and A2 (fanout=1,2,4,8, 30 Hz)."""
    bin_path = str(args.bench_build / 'stream_fanout_benchmark')
    stack = job['stack']
    size = job['bytes']
    rate_hz = job['rate_hz']
    fanout = job['fanout']
    samples = job['samples']
    warmup = job['warmup']
    cpus = args.cpus_a2 if job['experiment'] == 'A2_fanout' else args.cpus_a1

    prefix = 'ae_per_' + uuid.uuid4().hex[:12]
    endpoint = f'tcp/127.0.0.1:{free_port()}'
    transport = 'shm' if stack == 'r2r_shm' else ('zenoh' if stack == 'r2r_zenoh' else 'ros')
    env = dict(base_env)
    if stack == 'ros_cyclonedds':
        env['RMW_IMPLEMENTATION'] = 'rmw_cyclonedds_cpp'
    elif stack == 'ros_fastrtps':
        env['RMW_IMPLEMENTATION'] = 'rmw_fastrtps_cpp'

    common = ['--transport', transport, '--mode', 'periodic', '--prefix', prefix,
              '--bytes', str(size), '--samples', str(samples), '--warmup', str(warmup),
              '--rate-hz', str(rate_hz), '--fanout', str(fanout), '--topic-congestion', 'block']
    if transport == 'zenoh':
        common += ['--endpoint', endpoint]

    prod_ready = run_dir / 'producer.ready'
    prod_out = run_dir / 'producer.json'
    consumers = []
    prod = None
    log_files = []

    try:
        if transport == 'zenoh':
            # For Zenoh periodic, producer listens first so all N consumers can connect to it.
            plog = (run_dir / 'producer.log').open('w')
            log_files.append(plog)
            prod_cmd = taskset_wrap([bin_path] + common + ['--role', 'producer', '--ready', str(prod_ready), '--out', str(prod_out)], cpus)
            prod = subprocess.Popen(prod_cmd, env=env, stdout=plog, stderr=subprocess.STDOUT, start_new_session=True)
            wait_file(prod_ready, [('producer', prod)], timeout_s=25)

        for idx in range(fanout):
            cready = run_dir / f'consumer_{idx}.ready'
            cout = run_dir / f'consumer_{idx}.json'
            clog = (run_dir / f'consumer_{idx}.log').open('w')
            log_files.append(clog)
            ccmd = taskset_wrap(
                [bin_path] + common + ['--role', 'consumer', '--consumer-index', str(idx),
                                       '--ready', str(cready), '--out', str(cout)],
                cpus,
            )
            cproc = subprocess.Popen(ccmd, env=env, stdout=clog, stderr=subprocess.STDOUT, start_new_session=True)
            consumers.append((idx, cproc, cready, cout))

        for idx, cproc, cready, _ in consumers:
            wait_file(cready, [(f'consumer_{idx}', cproc)], timeout_s=25)

        if transport != 'zenoh':
            plog = (run_dir / 'producer.log').open('w')
            log_files.append(plog)
            prod_cmd = taskset_wrap([bin_path] + common + ['--role', 'producer', '--out', str(prod_out)], cpus)
            prod = subprocess.Popen(prod_cmd, env=env, stdout=plog, stderr=subprocess.STDOUT, start_new_session=True)

        expected_dur = (warmup + samples) / rate_hz
        rc = prod.wait(timeout=max(90, int(expected_dur * 3 + 45)))
        if rc != 0:
            raise RuntimeError(f'Producer failed rc={rc}: {(run_dir / "producer.log").read_text()[-500:]}')

        for idx, cproc, _, _ in consumers:
            try:
                crc = cproc.wait(timeout=20)
                if crc != 0:
                    raise RuntimeError(f'Consumer {idx} failed rc={crc}: {(run_dir / f"consumer_{idx}.log").read_text()[-500:]}')
            except subprocess.TimeoutExpired:
                stop_proc(cproc)
                raise RuntimeError(f'Consumer {idx} drain timeout')
    finally:
        stop_proc(prod)
        for _, cproc, _, _ in consumers:
            stop_proc(cproc)
        for lf in log_files:
            lf.close()
        cleanup_shm_prefix(prefix)

    p_data = json.loads(prod_out.read_text())
    c_list = [json.loads(cout.read_text()) for _, _, _, cout in consumers]

    # Straggler metrics (worst consumer across all N consumers)
    straggler_p50 = max(c['one_way_us_p50'] for c in c_list)
    straggler_p95 = max(c['one_way_us_p95'] for c in c_list)
    straggler_p99 = max(c['one_way_us_p99'] for c in c_list)
    straggler_p999 = max(c['one_way_us_p999'] for c in c_list)
    straggler_max = max(c['one_way_us_max'] for c in c_list)
    straggler_jitter_p99 = max(c['jitter_us_p99'] for c in c_list)
    min_received = min(c['received_count'] for c in c_list)
    total_dropped = sum(c['dropped_count'] for c in c_list)
    total_corrupted = sum(c['corrupted_count'] for c in c_list)
    total_deadline_miss = sum(c['deadline_miss_count'] for c in c_list)
    worst_drop_rate = max(c['dropped_count'] / samples for c in c_list)
    worst_on_time_rate = min(c['on_time_rate'] for c in c_list)
    mean_fps = statistics.mean(c['effective_fps'] for c in c_list)
    mean_mib_s = statistics.mean(c['effective_mib_s'] for c in c_list)
    elapsed = max(p_data['elapsed_s'], 1e-9)
    agg_cpu_pct = (p_data['cpu_s'] + sum(c['cpu_s'] for c in c_list)) / elapsed * 100.0
    agg_rss_mib = p_data['rss_after_mib'] + sum(c['rss_after_mib'] for c in c_list)

    return {
        'experiment': job['experiment'],
        'stack': stack,
        'bytes': size,
        'rate_hz': rate_hz,
        'fanout': fanout,
        'samples': samples,
        'warmup': warmup,
        'sent_count': p_data['sent_count'],
        'min_received_count': min_received,
        'total_dropped_count': total_dropped,
        'worst_drop_rate': worst_drop_rate,
        'total_corrupted_count': total_corrupted,
        'total_deadline_miss_count': total_deadline_miss,
        'worst_on_time_rate': worst_on_time_rate,
        'one_way_us_p50': straggler_p50,
        'one_way_us_p95': straggler_p95,
        'one_way_us_p99': straggler_p99,
        'one_way_us_p999': straggler_p999,
        'one_way_us_max': straggler_max,
        'jitter_us_p99': straggler_jitter_p99,
        'effective_fps': mean_fps,
        'effective_mib_s': mean_mib_s,
        'elapsed_s': p_data['elapsed_s'],
        'aggregate_cpu_core_percent': agg_cpu_pct,
        'aggregate_rss_mib': agg_rss_mib,
        'shm_capacity': p_data.get('shm_capacity', 0),
        'producer': p_data,
        'consumers': c_list,
    }


def run_e_pipeline(job, args, base_env, run_dir: Path):
    cpp_bin = str(args.bench_build / 'pipeline_cpp_endpoints')
    py_script = str(HERE / 'pipeline_3hop_benchmark.py')
    stack = job['stack']
    size = job['bytes']
    mode = job['mode']       # window | periodic
    window = job['window']
    rate_hz = job['rate_hz']
    deadline_ms = job['deadline_ms']
    infer_ms = job['infer_ms']
    real_op = job.get('real_op', False)
    samples = job['samples']
    warmup = job['warmup']

    prefix = 'ae_e_' + uuid.uuid4().hex[:12]
    endpoint_p3 = f'tcp/127.0.0.1:{free_port()}'
    endpoint_p2 = f'tcp/127.0.0.1:{free_port()}'
    backend = 'r2r_shm' if stack == 'r2r_shm' else ('r2r_zenoh' if stack == 'r2r_zenoh' else 'ros')

    env = dict(base_env)
    if stack == 'ros_cyclonedds':
        env['RMW_IMPLEMENTATION'] = 'rmw_cyclonedds_cpp'
    elif stack == 'ros_fastrtps':
        env['RMW_IMPLEMENTATION'] = 'rmw_fastrtps_cpp'

    p3_ready = run_dir / 'p3.ready'
    p2_ready = run_dir / 'p2.ready'
    p1_out = run_dir / 'p1.json'
    p2_out = run_dir / 'p2.json'
    p3_out = run_dir / 'p3.json'

    cpp_common = ['--backend', backend, '--mode', mode, '--prefix', prefix,
                  '--bytes', str(size), '--samples', str(samples), '--warmup', str(warmup),
                  '--window', str(window), '--rate-hz', str(rate_hz),
                  '--deadline-ms', str(deadline_ms), '--topic-congestion', 'block']
    if backend == 'r2r_zenoh':
        cpp_common += ['--endpoint', endpoint_p3, '--endpoint2', endpoint_p2]

    p3_cmd = taskset_wrap([cpp_bin] + cpp_common + ['--role', 'p3', '--ready', str(p3_ready), '--out', str(p3_out)], args.cpus_e)
    p2_cmd = taskset_wrap(
        [args.python, py_script, '--backend', backend, '--prefix', prefix,
         '--bytes', str(size), '--infer-ms', str(infer_ms),
         '--ready', str(p2_ready), '--out', str(p2_out)]
        + (['--endpoint', endpoint_p3, '--listen-endpoint', endpoint_p2] if backend == 'r2r_zenoh' else [])
        + (['--real-op'] if real_op else []),
        args.cpus_e,
    )
    p1_cmd = taskset_wrap([cpp_bin] + cpp_common + ['--role', 'p1', '--out', str(p1_out)], args.cpus_e)

    p3 = p2 = p1 = None
    try:
        with (run_dir / 'p3.log').open('w') as l3, (run_dir / 'p2.log').open('w') as l2, (run_dir / 'p1.log').open('w') as l1:
            p3 = subprocess.Popen(p3_cmd, env=env, stdout=l3, stderr=subprocess.STDOUT, start_new_session=True)
            wait_file(p3_ready, [('p3', p3)], timeout_s=25)
            p2 = subprocess.Popen(p2_cmd, env=env, stdout=l2, stderr=subprocess.STDOUT, start_new_session=True)
            wait_file(p2_ready, [('p3', p3), ('p2', p2)], timeout_s=25)
            p1 = subprocess.Popen(p1_cmd, env=env, stdout=l1, stderr=subprocess.STDOUT, start_new_session=True)
            timeout_s = max(120, int((warmup + samples) / max(rate_hz, 5.0) * 4 + 60))
            rc = p1.wait(timeout=timeout_s)
            if rc != 0:
                raise RuntimeError(f'P1 failed rc={rc}: {(run_dir / "p1.log").read_text()[-500:]}')
            for name, proc in [('p2', p2), ('p3', p3)]:
                try:
                    proc.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    stop_proc(proc)
    finally:
        stop_proc(p1)
        stop_proc(p2)
        stop_proc(p3)
        cleanup_shm_prefix(prefix)

    d1 = json.loads(p1_out.read_text())
    d2 = json.loads(p2_out.read_text()) if p2_out.exists() else {'cpu_s': 0.0, 'rss_after_mib': 0.0}
    d3 = json.loads(p3_out.read_text()) if p3_out.exists() else {'cpu_s': 0.0, 'rss_after_mib': 0.0}
    if d1['corrupted_count'] != 0:
        raise RuntimeError(f'Corrupted frames detected in E pipeline: {d1["corrupted_count"]}')
    if mode == 'window' and d1['received_count'] != samples:
        raise RuntimeError(f'Incomplete window samples: {d1["received_count"]}/{samples}')

    elapsed = max(d1['elapsed_s'], 1e-9)
    p1_cpu_pct = d1['cpu_s'] / elapsed * 100.0
    p2_cpu_pct = d2.get('cpu_s', 0.0) / max(d2.get('elapsed_s', 0.0), elapsed) * 100.0
    p3_cpu_pct = d3.get('cpu_s', 0.0) / max(d3.get('elapsed_s', 0.0), elapsed) * 100.0
    agg_cpu_pct = p1_cpu_pct + p2_cpu_pct + p3_cpu_pct
    agg_rss_mib = d1['rss_after_mib'] + d2.get('rss_after_mib', 0.0) + d3.get('rss_after_mib', 0.0)

    return {
        'experiment': job['experiment'],
        'subcase': job['subcase'],
        'stack': stack,
        'bytes': size,
        'mode': mode,
        'window': window,
        'rate_hz': rate_hz,
        'deadline_ms': deadline_ms,
        'infer_ms': infer_ms,
        'real_op': real_op,
        'samples': samples,
        'warmup': warmup,
        'sent_count': d1['sent_count'],
        'received_count': d1['received_count'],
        'dropped_count': d1['dropped_count'],
        'corrupted_count': d1['corrupted_count'],
        'deadline_miss_count': d1['deadline_miss_count'],
        'on_time_rate': d1['on_time_rate'],
        'loops_per_s': d1['loops_per_s'],
        'upstream_mib_s': d1['upstream_mib_s'],
        'loop_us_mean': d1['loop_us_mean'],
        'loop_us_p50': d1['loop_us_p50'],
        'loop_us_p95': d1['loop_us_p95'],
        'loop_us_p99': d1['loop_us_p99'],
        'loop_us_p999': d1['loop_us_p999'],
        'loop_us_max': d1['loop_us_max'],
        'stage_p1_to_p2_us_p50': d1['stage_p1_to_p2_us_p50'],
        'stage_p1_to_p2_us_p99': d1['stage_p1_to_p2_us_p99'],
        'stage_p1_to_p2_us_mean': d1['stage_p1_to_p2_us_mean'],
        'stage_p2_proc_us_p50': d1['stage_p2_proc_us_p50'],
        'stage_p2_proc_us_p99': d1['stage_p2_proc_us_p99'],
        'stage_p2_proc_us_mean': d1['stage_p2_proc_us_mean'],
        'stage_p2_to_p3_to_p1_us_p50': d1['stage_p2_to_p3_to_p1_us_p50'],
        'stage_p2_to_p3_to_p1_us_p99': d1['stage_p2_to_p3_to_p1_us_p99'],
        'stage_p2_to_p3_to_p1_us_mean': d1['stage_p2_to_p3_to_p1_us_mean'],
        'elapsed_s': d1['elapsed_s'],
        'aggregate_cpu_core_percent': agg_cpu_pct,
        'aggregate_rss_mib': agg_rss_mib,
        'p1': d1,
        'p2': d2,
        'p3': d3,
    }


def build_jobs(args):
    jobs = []
    suites = set(args.suites)
    a1_stacks = ['r2r_shm', 'r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds']
    a2_stacks = ['r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds']
    e_stacks = ['r2r_shm', 'r2r_zenoh', 'ros_fastrtps', 'ros_cyclonedds']

    if 'a1_rtt' in suites:
        a1_rtt_sizes = [
            (65536, 1000, 100),
            (1048576, 300, 50),
            (4194304, 300, 50),
            (12582912, 150, 30),
        ]
        if args.smoke:
            a1_rtt_sizes = [(65536, 30, 10), (1048576, 20, 5)]
        for rep in range(1, args.repeats + 1):
            for size, samples, warmup in a1_rtt_sizes:
                for stack in a1_stacks:
                    jobs.append({
                        'id': f'A1_rtt/{stack}/{size}/rep{rep}',
                        'key': f'A1_rtt/{stack}/{size}',
                        'experiment': 'A1_rtt',
                        'repeat': rep,
                        'stack': stack,
                        'bytes': size,
                        'samples': samples,
                        'warmup': warmup,
                    })

    if 'a1_periodic' in suites:
        sizes = [65536, 1048576, 4194304, 12582912]
        rates = [(30.0, 300, 30), (60.0, 600, 60)]
        if args.smoke:
            sizes = [1048576]
            rates = [(30.0, 30, 5)]
        for rep in range(1, args.repeats + 1):
            for size in sizes:
                for rate_hz, samples, warmup in rates:
                    for stack in a1_stacks:
                        jobs.append({
                            'id': f'A1_periodic/{stack}/{size}/{int(rate_hz)}Hz/rep{rep}',
                            'key': f'A1_periodic/{stack}/{size}/{int(rate_hz)}Hz',
                            'experiment': 'A1_periodic',
                            'repeat': rep,
                            'stack': stack,
                            'bytes': size,
                            'rate_hz': rate_hz,
                            'fanout': 1,
                            'samples': samples,
                            'warmup': warmup,
                        })

    if 'a2_fanout' in suites:
        sizes = [1048576, 4194304]
        fanouts = [1, 2, 4, 8]
        samples, warmup = 300, 30
        if args.smoke:
            sizes = [1048576]
            fanouts = [1, 4]
            samples, warmup = 30, 5
        for rep in range(1, args.repeats + 1):
            for size in sizes:
                for fanout in fanouts:
                    for stack in a2_stacks:
                        jobs.append({
                            'id': f'A2_fanout/{stack}/{size}/N{fanout}/30Hz/rep{rep}',
                            'key': f'A2_fanout/{stack}/{size}/N{fanout}/30Hz',
                            'experiment': 'A2_fanout',
                            'repeat': rep,
                            'stack': stack,
                            'bytes': size,
                            'rate_hz': 30.0,
                            'fanout': fanout,
                            'samples': samples,
                            'warmup': warmup,
                        })

    if 'e1' in suites:
        e1_configs = [
            (65536, 1, 300, 30),
            (65536, 4, 300, 30),
            (1048576, 1, 200, 20),
            (1048576, 4, 200, 20),
            (4194304, 1, 100, 15),
            (4194304, 4, 100, 15),
        ]
        if args.smoke:
            e1_configs = [(65536, 1, 20, 5), (1048576, 4, 20, 5)]
        for rep in range(1, args.repeats + 1):
            for size, window, samples, warmup in e1_configs:
                for stack in e_stacks:
                    jobs.append({
                        'id': f'E1/{stack}/{size}/w{window}/rep{rep}',
                        'key': f'E1/{stack}/{size}/w{window}',
                        'experiment': 'E1_pipeline',
                        'subcase': f'w{window}',
                        'repeat': rep,
                        'stack': stack,
                        'bytes': size,
                        'mode': 'window',
                        'window': window,
                        'rate_hz': 30.0,
                        'deadline_ms': 33.3333,
                        'infer_ms': 0.0,
                        'real_op': False,
                        'samples': samples,
                        'warmup': warmup,
                    })

    if 'e2' in suites:
        # Realistic periodic AI closed-loop:
        #   - 30 Hz (D=33.33 ms) with T_infer=10 ms across 64 KiB, 1 MiB, 4 MiB
        #   - 30 Hz (D=33.33 ms) with T_infer=20 ms across 1 MiB, 4 MiB
        #   - 50 Hz (D=20.00 ms) with T_infer=10 ms across 1 MiB, 4 MiB
        #   - Plus E3 real NumPy MLP tensor op at 30 Hz (1 MiB, 4 MiB)
        e2_configs = [
            ('30Hz_inf10ms', 65536, 30.0, 33.3333, 10.0, False, 300, 30),
            ('30Hz_inf10ms', 1048576, 30.0, 33.3333, 10.0, False, 300, 30),
            ('30Hz_inf10ms', 4194304, 30.0, 33.3333, 10.0, False, 300, 30),
            ('30Hz_inf20ms', 1048576, 30.0, 33.3333, 20.0, False, 300, 30),
            ('30Hz_inf20ms', 4194304, 30.0, 33.3333, 20.0, False, 300, 30),
            ('50Hz_inf10ms', 1048576, 50.0, 20.0, 10.0, False, 300, 30),
            ('50Hz_inf10ms', 4194304, 50.0, 20.0, 10.0, False, 300, 30),
            ('30Hz_realmlp_inf10ms', 1048576, 30.0, 33.3333, 10.0, True, 300, 30),
            ('30Hz_realmlp_inf10ms', 4194304, 30.0, 33.3333, 10.0, True, 300, 30),
        ]
        if args.smoke:
            e2_configs = [('30Hz_inf10ms', 1048576, 30.0, 33.3333, 10.0, True, 20, 5)]
        for rep in range(1, args.repeats + 1):
            for subcase, size, rate_hz, deadline_ms, infer_ms, real_op, samples, warmup in e2_configs:
                for stack in e_stacks:
                    jobs.append({
                        'id': f'E2/{stack}/{size}/{subcase}/rep{rep}',
                        'key': f'E2/{stack}/{size}/{subcase}',
                        'experiment': 'E2_periodic',
                        'subcase': subcase,
                        'repeat': rep,
                        'stack': stack,
                        'bytes': size,
                        'mode': 'periodic',
                        'window': 1,
                        'rate_hz': rate_hz,
                        'deadline_ms': deadline_ms,
                        'infer_ms': infer_ms,
                        'real_op': real_op,
                        'samples': samples,
                        'warmup': warmup,
                    })

    # Randomize job order per repeat (alternating R2R/ROS stacks fairly)
    rng = random.Random(args.seed)
    by_rep = {}
    for j in jobs:
        by_rep.setdefault(j['repeat'], []).append(j)
    ordered = []
    for rep in sorted(by_rep):
        bucket = by_rep[rep]
        rng.shuffle(bucket)
        ordered.extend(bucket)
    return ordered


def aggregate_summary(manifest, out_dir: Path):
    groups = {}
    for run in manifest['runs']:
        if run.get('status') != 'passed':
            continue
        res = json.loads((out_dir / run['result']).read_text())
        groups.setdefault(run['key'], []).append(res)

    summary_metrics = [
        'half_rtt_us_mean', 'half_rtt_us_p50', 'half_rtt_us_p95', 'half_rtt_us_p99', 'half_rtt_us_p999', 'half_rtt_us_max',
        'throughput_mib_s',
        'one_way_us_p50', 'one_way_us_p95', 'one_way_us_p99', 'one_way_us_p999', 'one_way_us_max',
        'jitter_us_p99', 'effective_fps', 'effective_mib_s',
        'worst_drop_rate', 'worst_on_time_rate', 'total_dropped_count', 'total_deadline_miss_count',
        'on_time_rate', 'loops_per_s', 'upstream_mib_s',
        'loop_us_mean', 'loop_us_p50', 'loop_us_p95', 'loop_us_p99', 'loop_us_p999', 'loop_us_max',
        'stage_p1_to_p2_us_p50', 'stage_p1_to_p2_us_p99', 'stage_p1_to_p2_us_mean',
        'stage_p2_proc_us_p50', 'stage_p2_proc_us_p99', 'stage_p2_proc_us_mean',
        'stage_p2_to_p3_to_p1_us_p50', 'stage_p2_to_p3_to_p1_us_p99', 'stage_p2_to_p3_to_p1_us_mean',
        'aggregate_cpu_core_percent', 'aggregate_rss_mib',
    ]

    cases = {}
    for key, rows in sorted(groups.items()):
        entry = {
            'experiment': rows[0]['experiment'],
            'stack': rows[0]['stack'],
            'bytes': rows[0]['bytes'],
            'repeats': len(rows),
            'samples_per_repeat': rows[0]['samples'],
            'meta': {k: rows[0][k] for k in ('rate_hz', 'fanout', 'mode', 'window', 'infer_ms', 'deadline_ms', 'subcase', 'real_op') if k in rows[0]},
            'metrics': {},
        }
        for m in summary_metrics:
            if m in rows[0]:
                vals = [float(r[m]) for r in rows]
                entry['metrics'][m] = {
                    'median': statistics.median(vals),
                    'min': min(vals),
                    'max': max(vals),
                }
        cases[key] = entry

    passed = sum(1 for r in manifest['runs'] if r.get('status') == 'passed')
    summary = {
        'aggregation': 'median/min/max of per-run statistics; percentiles are never pooled across repeats',
        'expected_runs': manifest['expected_runs'],
        'passed_runs': passed,
        'complete': passed == manifest['expected_runs'],
        'cases': cases,
    }
    save_json(out_dir / 'summary.json', summary)
    return summary


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--bench-build', type=Path, required=True)
    p.add_argument('--r2r-build', type=Path, default=R2R_ROOT / 'build')
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--fastdds-overlay', type=Path, default=DEFAULT_FASTDDS_OVERLAY)
    p.add_argument('--suites', nargs='+', choices=['a1_rtt', 'a1_periodic', 'a2_fanout', 'e1', 'e2'],
                   default=['a1_rtt', 'a1_periodic', 'a2_fanout', 'e1', 'e2'])
    p.add_argument('--repeats', type=int, default=3)
    p.add_argument('--cpus-a1', default='4,6,8,10')
    p.add_argument('--cpus-a2', default='4,6,8,10,12,14')
    p.add_argument('--cpus-e', default='4,6,8,10')
    p.add_argument('--domain', type=int, default=179)
    p.add_argument('--seed', type=int, default=20261209)
    p.add_argument('--python', default='/usr/bin/python3')
    p.add_argument('--retries', type=int, default=1)
    p.add_argument('--resume', action='store_true')
    p.add_argument('--smoke', action='store_true')
    args = p.parse_args()

    args.bench_build = args.bench_build.resolve()
    args.r2r_build = args.r2r_build.resolve()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)

    for bin_name in ('stream_fanout_benchmark', 'pipeline_cpp_endpoints'):
        if not (args.bench_build / bin_name).is_file():
            raise RuntimeError(f'Missing compiled binary: {args.bench_build / bin_name}')

    base_env = build_base_env(args.r2r_build, args.bench_build, args.domain, args.fastdds_overlay)
    jobs = build_jobs(args)

    manifest_path = args.out / 'manifest.json'
    completed_ids = set()
    if manifest_path.exists():
        if not args.resume:
            raise RuntimeError(f'{manifest_path} exists; pass --resume or pick a fresh --out directory')
        manifest = json.loads(manifest_path.read_text())
        for r in manifest.get('runs', []):
            if r.get('status') == 'passed':
                completed_ids.add(r['id'])
        manifest['status'] = 'running'
        manifest['expected_runs'] = len(jobs)
    else:
        src_files = [
            HERE / 'cpp/stream_fanout_benchmark.cpp',
            HERE / 'cpp/pipeline_cpp_endpoints.cpp',
            HERE / 'pipeline_3hop_benchmark.py',
            Path(__file__),
            R2R_ROOT / 'r2r_core/src/core/shm_ring_buffer.cpp',
            R2R_ROOT / 'r2r_core/src/core/worker_zenoh_bridge.cpp',
        ]
        bin_files = [
            args.bench_build / 'stream_fanout_benchmark',
            args.bench_build / 'pipeline_cpp_endpoints',
            args.r2r_build / 'lib/libr2r_core.so',
            args.r2r_build / 'lib/libzenohc.so',
            args.r2r_build / 'bridge/r2r_worker_zenoh.cpython-310-x86_64-linux-gnu.so',
        ]
        manifest = {
            'status': 'running',
            'plan': 'COMM-AE-BENCHMARK-PLAN v1.0',
            'started_at_utc': datetime.datetime.now(datetime.timezone.utc).isoformat(),
            'platform': platform.platform(),
            'cpu_model': next((l.split(':', 1)[1].strip() for l in Path('/proc/cpuinfo').read_text().splitlines()
                               if l.startswith('model name')), platform.machine()),
            'cpu_affinity': {'a1': args.cpus_a1, 'a2': args.cpus_a2, 'e': args.cpus_e},
            'ros_distro': os.environ.get('ROS_DISTRO', 'humble'),
            'ros_domain_id': args.domain,
            'fastdds_overlay': str(args.fastdds_overlay),
            'suites': args.suites,
            'repeats': args.repeats,
            'seed': args.seed,
            'smoke': args.smoke,
            'source_sha256': {str(p.relative_to(R2R_ROOT)): sha256_file(p) for p in src_files if p.is_file()},
            'binary_sha256': {p.name: sha256_file(p) for p in bin_files if p.is_file()},
            'expected_runs': len(jobs),
            'runs': [],
            'failed_attempts': [],
        }
        save_json(manifest_path, manifest)

    remaining = [j for j in jobs if j['id'] not in completed_ids]
    print(f'Total jobs: {len(jobs)}, already passed: {len(completed_ids)}, remaining: {len(remaining)}', flush=True)

    t_all = time.monotonic()
    try:
        for idx, job in enumerate(remaining, 1):
            done_now = len(completed_ids) + idx
            safe_name = job['id'].replace('/', '-')
            print(f'[{done_now}/{len(jobs)}] {job["id"]} ...', flush=True)

            passed_record = None
            for attempt in range(1, args.retries + 2):
                run_dir = args.out / 'runs' / f'{safe_name}-try{attempt}'
                if run_dir.exists():
                    shutil.rmtree(run_dir)
                run_dir.mkdir(parents=True)
                t0 = time.monotonic()
                rec = {
                    'id': job['id'],
                    'key': job['key'],
                    'experiment': job['experiment'],
                    'repeat': job['repeat'],
                    'attempt': attempt,
                    'status': 'running',
                    'result': str((run_dir / 'result.json').relative_to(args.out)),
                }
                try:
                    if job['experiment'] == 'A1_rtt':
                        res = run_a1_rtt(job, args, base_env, run_dir)
                    elif job['experiment'] in ('A1_periodic', 'A2_fanout'):
                        res = run_periodic_fanout(job, args, base_env, run_dir)
                    else:
                        res = run_e_pipeline(job, args, base_env, run_dir)
                    save_json(run_dir / 'result.json', res)
                    rec['status'] = 'passed'
                    rec['elapsed_s'] = round(time.monotonic() - t0, 3)
                    passed_record = rec
                    # Concise progress line
                    if job['experiment'] == 'A1_rtt':
                        print(f'    OK p50={res["half_rtt_us_p50"]:.1f}us p99={res["half_rtt_us_p99"]:.1f}us ({rec["elapsed_s"]}s)', flush=True)
                    elif job['experiment'] in ('A1_periodic', 'A2_fanout'):
                        print(f'    OK p50={res["one_way_us_p50"]:.1f}us p99={res["one_way_us_p99"]:.1f}us on_time={res["worst_on_time_rate"]*100:.1f}% drop={res["worst_drop_rate"]*100:.1f}% ({rec["elapsed_s"]}s)', flush=True)
                    else:
                        print(f'    OK loop_p50={res["loop_us_p50"]/1000:.2f}ms loop_p99={res["loop_us_p99"]/1000:.2f}ms fps={res["loops_per_s"]:.1f} on_time={res["on_time_rate"]*100:.1f}% ({rec["elapsed_s"]}s)', flush=True)
                    break
                except Exception as err:
                    rec['status'] = 'failed'
                    rec['error'] = str(err)
                    rec['elapsed_s'] = round(time.monotonic() - t0, 3)
                    manifest['failed_attempts'].append(rec)
                    save_json(manifest_path, manifest)
                    print(f'    WARN attempt {attempt} failed: {err}', flush=True)
                    time.sleep(1.0)

            if passed_record is None:
                raise RuntimeError(f'Job exhausted retries: {job["id"]}')
            manifest['runs'].append(passed_record)
            save_json(manifest_path, manifest)
            aggregate_summary(manifest, args.out)
            # Short cooldown between runs so sockets/DDS discovery settle cleanly
            time.sleep(0.3)

        summary = aggregate_summary(manifest, args.out)
        manifest['status'] = 'passed' if summary['complete'] else 'incomplete'
        manifest['total_wall_s'] = round(time.monotonic() - t_all, 2)
    except BaseException as err:
        manifest['status'] = 'failed'
        manifest['error'] = str(err)
        raise
    finally:
        manifest['finished_at_utc'] = datetime.datetime.now(datetime.timezone.utc).isoformat()
        save_json(manifest_path, manifest)


if __name__ == '__main__':
    main()
