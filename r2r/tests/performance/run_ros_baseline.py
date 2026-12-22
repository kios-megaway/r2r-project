#!/usr/bin/env python3
"""Run repeatable latency and bounded-window throughput suites sequentially.

Source ROS and select a Release Python bridge extension before running. The
manifest fingerprints the local worktree and binary; no task daemon is tested.
"""
import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def command(*args):
    return subprocess.check_output(args, text=True, stderr=subprocess.STDOUT).strip()


def fingerprint(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def snapshot():
    return dict(loadavg=os.getloadavg(), cpu_affinity=sorted(os.sched_getaffinity(0)))


def main(args):
    if sys.flags.optimize:
        raise RuntimeError('Run without -O: payload validation uses assertions')
    extension_dir = Path(os.environ['R2R_BRIDGE_EXT_DIR']).resolve()
    modules = list(extension_dir.glob('r2r_worker_zenoh*.so'))
    if len(modules) != 1:
        raise RuntimeError('R2R_BRIDGE_EXT_DIR must contain exactly one bridge extension')
    destination = Path(args.out).resolve()
    destination.mkdir(parents=True, exist_ok=True)
    if (destination/'manifest.json').exists():
        raise RuntimeError('Choose a new output directory to preserve the existing baseline')
    source_paths = []
    for directory in ('r2r_core/python_runtime/r2r', 'ros2/ros2_r2r_bridge/ros2_r2r_bridge', 'tests/performance'):
        source_paths.extend((ROOT/directory).rglob('*.py'))
    source_paths.extend((ROOT/'r2r_core/src/core'/name) for name in ('worker_zenoh_bridge.cpp','worker_zenoh_module.cpp'))
    source_paths.extend((ROOT/'r2r_core/include/r2r/core/worker_zenoh_bridge.hpp', ROOT/'cpp_sdk/include/r2r/ros.hpp'))
    source_paths.extend((ROOT/'deps/patches/zenoh-0.11-r2r').glob('*.patch'))
    cpu_model = next((line.split(':',1)[1].strip() for line in Path('/proc/cpuinfo').read_text().splitlines() if line.startswith('model name')), platform.machine())
    env = dict(os.environ, ROS_DOMAIN_ID=str(args.domain), ROS_LOCALHOST_ONLY='1',
               RMW_IMPLEMENTATION=os.getenv('RMW_IMPLEMENTATION','rmw_cyclonedds_cpp'))
    # Diagnostic-only settings must never silently affect a baseline.
    env.pop('R2R_BENCH_TX_BACKOFF_NS', None)
    env.pop('R2R_BENCH_BRIDGE_THREADS', None)
    manifest = dict(status='running', date=args.date, started_at_utc=datetime.datetime.now(datetime.timezone.utc).isoformat(),
        scope='Python SDK communication; no Daemon/task scheduler; local TCP R2R; ROS RMW local defaults',
        platform=platform.platform(), cpu_model=cpu_model, logical_cpus=os.cpu_count(), python=sys.version,
        python_executable=sys.executable, host_clock_date=datetime.date.today().isoformat(),
        os_release=Path('/etc/os-release').read_text(), environment_before=snapshot(),
        ros=dict(distro=env.get('ROS_DISTRO'),rmw=env['RMW_IMPLEMENTATION'],domain=args.domain,localhost_only=True),
        source_head=command('git','-C',str(ROOT),'rev-parse','HEAD'),
        source_status=command('git','-C',str(ROOT),'status','--short'),
        source_sha256={str(p.relative_to(ROOT)):fingerprint(p) for p in sorted(set(source_paths))},
        extension=dict(path=str(modules[0]),sha256=fingerprint(modules[0]),linked_libraries=command('ldd',str(modules[0]))),
        arguments=vars(args), runs=[])
    build_dir = extension_dir.parent
    library = build_dir/'lib/libzenohc.so'
    if library.exists():
        manifest['transport_library'] = dict(path=str(library), sha256=fingerprint(library))
    for relative in ('CMakeCache.txt','r2r_core/CMakeFiles/r2r_bridge_zenoh_py310.dir/flags.make'):
        path = build_dir/relative
        if path.exists():
            manifest.setdefault('build',{})[relative] = '\n'.join(line for line in path.read_text().splitlines() if line.startswith(('CMAKE_BUILD_TYPE:','CMAKE_CXX_FLAGS','CXX_FLAGS','CXX_DEFINES')))
    def save():
        (destination/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    save()
    try:
        for iteration in range(1,args.repeats+1):
            for suite in ('latency','throughput'):
                output = destination/f'{suite}-{iteration}.json'
                script = 'benchmark_ros_compatibility.py' if suite=='latency' else 'benchmark_ros_throughput.py'
                cmd = [sys.executable,str(HERE/script),'--samples',str(args.samples if suite=='latency' else args.throughput_samples),
                       '--warmup',str(args.warmup),'--out',str(output)]
                cmd += ['--raw-samples','--ros-threads','4'] if suite=='latency' else ['--window',str(args.window),'--large-samples',str(args.large_samples)]
                print(f'{suite} {iteration}/{args.repeats}',flush=True)
                started = time.monotonic()
                record = dict(suite=suite,iteration=iteration,command=cmd,environment_before=snapshot())
                manifest['runs'].append(record)
                with (destination/f'{suite}-{iteration}.log').open('w') as log:
                    result = subprocess.run(cmd,env=env,stdout=log,stderr=subprocess.STDOUT)
                record.update(exit_code=result.returncode,elapsed_s=time.monotonic()-started,environment_after=snapshot())
                save()
                if result.returncode:
                    raise RuntimeError(f'{suite} failed: see {suite}-{iteration}.log')
        summary = dict(aggregation='median and range of per-run statistics; percentiles are not pooled',suites={})
        for suite in ('latency','throughput'):
            runs = [json.loads((destination/f'{suite}-{i}.json').read_text())['cases'] for i in range(1,args.repeats+1)]
            summary['suites'][suite] = {}
            metrics = ('p50_us','p95_us','p99_us','roundtrips_per_s','completions_per_s','confirmed_payload_mib_s')
            for name in runs[0]:
                summary['suites'][suite][name] = {metric:dict(median=statistics.median(values),min=min(values),max=max(values))
                    for metric in metrics if (values := [row[name][metric] for row in runs if metric in row[name]])}
        (destination/'summary.json').write_text(json.dumps(summary,indent=2)+'\n')
        manifest['status'] = 'passed'
    except BaseException as error:
        manifest.update(status='failed',error=str(error))
        raise
    finally:
        manifest['environment_after'] = snapshot()
        save()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out',required=True)
    parser.add_argument('--date',required=True,help='Date label for the report (YYYY-MM-DD)')
    parser.add_argument('--repeats',type=int,default=3)
    parser.add_argument('--samples',type=int,default=300)
    parser.add_argument('--throughput-samples',type=int,default=600)
    parser.add_argument('--large-samples',type=int,default=200)
    parser.add_argument('--warmup',type=int,default=30)
    parser.add_argument('--window',type=int,default=4)
    parser.add_argument('--domain',type=int,default=173)
    options = parser.parse_args()
    if min(options.repeats,options.samples,options.throughput_samples,options.large_samples)<1 or options.warmup<0 or not 1<=options.window<=8 or not 0<=options.domain<=232:
        parser.error('positive counts, nonnegative warmup, window 1..8, ROS domain 0..232 required')
    datetime.date.fromisoformat(options.date)
    main(options)
