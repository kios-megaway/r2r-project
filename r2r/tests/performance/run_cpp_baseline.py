#!/usr/bin/env python3
"""Compare R2R C++/Python and rclcpp/rclpy APIs in fresh, separate processes."""
import argparse
import datetime
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import random
import signal
import socket
import statistics
import subprocess
import sys
import time
import uuid
import xml.etree.ElementTree as ET

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def command(*args):
    return subprocess.check_output(args, text=True, stderr=subprocess.STDOUT).strip()


def fingerprint(path):
    digest = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def save(path, value):
    pending = path.with_suffix(path.suffix + '.pending')
    pending.write_text(json.dumps(value, indent=2, ensure_ascii=False) + '\n')
    pending.replace(path)


def stop(process):
    if process is None or process.poll() is not None:
        return
    os.killpg(process.pid, signal.SIGTERM)
    try:
        process.wait(timeout=8)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.wait(timeout=5)


def available_rmw():
    from ament_index_python.packages import get_packages_with_prefixes
    return get_packages_with_prefixes()


def summarize(manifest, destination):
    groups = {}
    for run in manifest['runs']:
        if run.get('status') != 'passed':
            continue
        row = json.loads((destination / run['result']).read_text())
        expected = run['samples']
        if (row['failures'] or row['samples'] != expected or len(row['events']) != expected
                or row['warmup'] != run['warmup']
                or any(row[field] != value for field, value in run.get('expected', {}).items())):
            raise RuntimeError('Incomplete benchmark result: ' + run['result'])
        sequences = [event['sequence'] for event in row['events']]
        if set(sequences) != set(range(row['warmup'], row['warmup'] + expected)) or len(set(sequences)) != expected:
            raise RuntimeError('Missing or duplicate correlated result: ' + run['result'])
        if any(not math.isfinite(event['rtt_us']) or event['rtt_us'] <= 0 for event in row['events']):
            raise RuntimeError('Invalid per-event latency')
        groups.setdefault(run['key'], []).append(row)
    metrics = ('p50_us', 'p95_us', 'p99_us', 'completions_per_s', 'confirmed_payload_mib_s',
               'aggregate_cpu_core_percent', 'aggregate_rss_before_mib', 'aggregate_rss_after_mib')
    passed = sum(run.get('status') == 'passed' for run in manifest['runs'])
    expected = manifest.get('expected_runs', len(manifest['runs']))
    result = {'aggregation': 'median/min/max of per-run statistics; percentiles are not pooled',
              'expected_runs': expected, 'passed_runs': passed, 'complete': passed == expected,
              'completed_events': 0, 'cases': {}}
    for key, rows in sorted(groups.items()):
        entry = {'repeats': len(rows), 'samples_per_repeat': rows[0]['samples'], 'metrics': {}}
        for metric in metrics:
            if metric in rows[0]:
                values = [row[metric] for row in rows]
                entry['metrics'][metric] = {'median': statistics.median(values), 'min': min(values), 'max': max(values)}
        result['cases'][key] = entry
        result['completed_events'] += sum(row['samples'] for row in rows)
    save(destination / 'summary.json', result)
    return result


def record_identity(run):
    expected = run['expected']
    return (run['repeat'], expected['case'], expected['payload_bytes'], expected['window'],
            expected['executor_threads'], expected['backend'], run['environment']['RMW_IMPLEMENTATION'],
            run['client_language'], run['server_language'])


def job_identity(job):
    repeat, (scenario, size, window, threads, count, warmup), (engine, rmw, language, server_language) = job
    return (repeat, scenario, 0 if scenario.startswith('action') else size, window, threads,
            engine, rmw, language, server_language)


def resume_measurements(current, previous):
    if previous['status'] != 'failed':
        raise RuntimeError('Resume only a stopped, failed matrix')
    for key, value in previous['arguments'].items():
        if key not in ('retries', 'resume') and current['arguments'].get(key) != value:
            raise RuntimeError('Resume argument mismatch: '+key)
    if any(current['binary'].get(key) != previous['binary'].get(key) for key in ('path', 'sha256')):
        raise RuntimeError('Resume binary fingerprint mismatch')
    for key in ('libraries_sha256', 'cpu_affinity', 'ros_packages', 'expected_runs'):
        if current[key] != previous[key]:
            raise RuntimeError('Resume fingerprint/environment mismatch: '+key)
    orchestration = 'tests/performance/run_cpp_baseline.py'
    old_sources, new_sources = previous['source_sha256'], current['source_sha256']
    changed = {key for key in old_sources.keys() | new_sources.keys() if old_sources.get(key) != new_sources.get(key)}
    if changed - {orchestration}:
        raise RuntimeError('Resume benchmark source mismatch: '+str(sorted(changed)))
    current['resumes'] = previous.get('resumes', []) + [dict(
        resumed_at_utc=current['started_at_utc'], previous_status=previous['status'],
        previous_runner_sha256=old_sources.get(orchestration), current_runner_sha256=new_sources.get(orchestration),
        source_changes=sorted(changed), reason='resume run collection; timed payload/SDK/Worker code unchanged')]
    current['started_at_utc'] = previous['started_at_utc']
    current['failed_attempts'] = list(previous.get('failed_attempts', []))
    current['runs'] = []
    for run in previous['runs']:
        if run['status'] == 'passed':
            current['runs'].append(run)
        else:
            current['failed_attempts'].append(run)
    return current


def main(args):
    binary = args.binary.resolve()
    build = args.r2r_build.resolve()
    destination = args.out.resolve()
    if not binary.is_file():
        raise RuntimeError('Build communication_benchmark first')
    destination.mkdir(parents=True, exist_ok=True)
    previous = None
    if (destination / 'manifest.json').exists():
        if not args.resume:
            raise RuntimeError('Choose a new output directory to preserve previous results')
        previous = json.loads((destination / 'manifest.json').read_text())
    elif args.resume:
        raise RuntimeError('No manifest to resume')
    env = dict(os.environ, ROS_DOMAIN_ID=str(args.domain), ROS_LOCALHOST_ONLY='1',
               R2R_MSGS_DIR=str(ROOT / 'msgs'))
    env['R2R_MSG_PATH'] = str(binary.parent / 'install/share')
    for variable in ('R2R_KEY_FILE', 'R2R_ROS_SECRET_FILE', 'CYCLONEDDS_URI', 'FASTRTPS_DEFAULT_PROFILES_FILE',
                     'FASTDDS_DEFAULT_PROFILES_FILE', 'R2R_BENCH_TX_BACKOFF_NS'):
        env.pop(variable, None)
    env['LD_LIBRARY_PATH'] = ':'.join((str(build / 'lib'), str(binary.parent),
                                         str(binary.parent / 'install/lib'), env.get('LD_LIBRARY_PATH', '')))
    env['AMENT_PREFIX_PATH'] = str(binary.parent / 'install') + ':' + env.get('AMENT_PREFIX_PATH', '')
    env['PYTHONPATH'] = ':'.join((str(build / 'bridge'), str(ROOT / 'r2r_core/python_runtime'),
        str(binary.parent / 'install/lib/python3.10/site-packages'),
        str(binary.parent / 'install/local/lib/python3.10/dist-packages'), env.get('PYTHONPATH', '')))
    installed = available_rmw()
    paths = list((HERE / 'cpp').rglob('*')) + [Path(__file__)]
    paths += [path for base in ('cpp_sdk/include', 'r2r_core/include')
              for path in (ROOT / base).rglob('*') if path.suffix in ('.h', '.hpp')]
    paths += [ROOT / 'r2r_core/src/core' / name for name in
              ('worker_zenoh_bridge.cpp', 'shm_ring_buffer.cpp', 'native_message_codec.cpp', 'msg_types.cpp', 'local_rpc_transport.cpp')]
    paths += [ROOT / 'r2r_core/src/native_worker.cpp', ROOT / 'r2r_core/src/core/worker_zenoh_module.cpp',
              HERE / 'communication_python.py', HERE / 'worker_launcher.py']
    paths += list((ROOT / 'r2r_core/python_runtime').rglob('*.py'))
    paths += list((ROOT / 'deps/patches/zenoh-0.11-r2r').glob('*.patch'))
    linked = command('ldd', str(binary))
    library_paths = list((build / 'lib').glob('*.so')) + list(binary.parent.glob('*.so'))
    library_paths += list((binary.parent / 'install/lib').glob('*.so'))
    library_paths += list((build / 'bridge').glob('*.so'))
    if args.r2r_worker:
        library_paths += [binary.parent / 'communication_primitive.so', build / 'bin/r2r_worker', build / 'bin/r2r_native_worker']
    for rmw in args.rmw:
        if rmw in installed:
            library_paths += list((Path(installed[rmw]) / 'lib').glob('*.so'))
    libraries = {str(path): fingerprint(path) for path in library_paths}
    # Fingerprint resolved ROS/DDS/type support libraries as well as local builds.
    for line in linked.splitlines():
        fields = line.strip().split()
        if '=>' in fields and len(fields) >= 3 and Path(fields[2]).is_file():
            libraries[fields[2]] = fingerprint(fields[2])
    manifest = dict(status='running', date=args.date,
        started_at_utc=datetime.datetime.now(datetime.timezone.utc).isoformat(),
        scope=('actual R2R Python/Native Worker primitives' if args.r2r_worker else 'Public C++/Python SDK application APIs') + '; same-host separate processes; no Daemon task dispatch',
        python=dict(executable=args.python, version=command(args.python, '--version'), sha256=fingerprint(args.python)),
        arguments={key: str(value) if isinstance(value, Path) else value for key, value in vars(args).items()},
        source_head=command('git', '-C', str(ROOT), 'rev-parse', 'HEAD'),
        source_status=command('git', '-C', str(ROOT), 'status', '--short'),
        source_sha256={str(path.relative_to(ROOT)): fingerprint(path) for path in paths if path.is_file()},
        binary=dict(path=str(binary), sha256=fingerprint(binary), linked_libraries=linked),
        libraries_sha256=libraries, compiler=command('/usr/bin/c++', '--version'),
        zenoh_runtime=env.get('ZENOH_RUNTIME', 'upstream defaults'),
        build_cache=(binary.parent / 'CMakeCache.txt').read_text(),
        platform=platform.platform(), machine=platform.machine(), os_release=Path('/etc/os-release').read_text(),
        cpu_model=next((line.split(':', 1)[1].strip() for line in Path('/proc/cpuinfo').read_text().splitlines()
                        if line.startswith('model name')), platform.machine()),
        cpu_affinity=sorted(os.sched_getaffinity(0)), environment_before=dict(loadavg=os.getloadavg()),
        ros_distro=env.get('ROS_DISTRO'), ros_domain=args.domain,
        ros_packages={name: ET.parse(Path(prefix) / 'share' / name / 'package.xml').findtext('version')
                      for name, prefix in installed.items()
                      if name in ('rclcpp', 'rclcpp_action', 'rmw_cyclonedds_cpp', 'rmw_fastrtps_cpp',
                                  'fastrtps', 'fastcdr', 'rmw_dds_common')},
        loader_environment={key: env.get(key, '') for key in ('AMENT_PREFIX_PATH', 'LD_LIBRARY_PATH')},
        skipped=[], runs=[], failed_attempts=[],
        boundaries=[
            'ROS typed CDR and R2R public typed SDK + R2RM/CDR; host ABI is negotiated, or JSON when explicitly forced.',
            'R2R Topic uses Zenoh TCP; native RPC negotiates same-host IPC with Zenoh fallback. Actual RPC counters are recorded. ROS uses installed RMW local defaults.',
            'ROS Topic reliable/volatile/keep_last(10); R2R Topic explicitly advertises the selected transmit congestion policy on both ends. Receiver queues remain bounded; this does not provide full DDS QoS equivalence.',
            'No disk persistence, payload security, physical cross-host network or task scheduling.',
            'Service sizes/counts bounded equally to fit the unmodified R2R 64 MiB request ledger.',
            'CPU aggregates client and server; RSS before/after is a sum, not unique physical memory or peak.',
            'Window 1 is serial RTT; window >1 is bounded concurrency, not saturation bandwidth.',
            'Executor threads select ROS only; R2R uses production bridge threads and window business workers.',
            'Worker mode uses the real pipe protocol and primitive lifecycle. Timed operations run in Worker; launcher PIDs are excluded from endpoint CPU/RSS.',
            'rclpy feedback/cancel handlers yield through executor futures/timers; rclcpp uses a bounded action business pool. Actual API machinery is retained.',
            'Action cancellation includes matched 5 ms startup work before first feedback on both backends.',
        ])
    backends = [('r2r', None)] if 'r2r' in args.backends else []
    if 'ros' in args.backends:
        for rmw in args.rmw:
            if rmw in installed:
                backends.append(('ros', rmw))
            else:
                manifest['skipped'].append(dict(rmw=rmw, reason='RMW package not installed'))
    if not backends:
        raise RuntimeError('No selected backend is available')
    cases = []
    for scenario in args.cases:
        for size in args.sizes if scenario in ('topic', 'service') else [16]:
            for window in args.windows:
                for threads in args.threads:
                    count = args.samples if window == 1 else args.throughput_samples
                    warmup = args.warmup
                    if size >= 1048576:
                        count = min(count, args.large_samples)
                    if scenario == 'service':
                        # Request fingerprint and result both retain the data.
                        budget = max(1, 24 * 1024 * 1024 // size)
                        count = min(count, max(1, budget * 4 // 5))
                        warmup = min(warmup, budget - count)
                    if scenario in ('action_feedback', 'action_cancel'):
                        count = min(count, args.action_samples)
                        warmup = min(warmup, 5)
                    if count + warmup > 4000:
                        raise RuntimeError('Select <=4000 requests per fresh provider')
                    cases.append((scenario, size, window, threads, count, warmup))
    language_backends = [(engine, rmw, language, language) for engine, rmw in backends
                         for language in args.languages]
    if args.r2r_cross_language and 'r2r' in args.backends:
        language_backends += [('r2r', None, 'cpp', 'python'), ('r2r', None, 'python', 'cpp')]
    jobs = [(repeat, case, backend) for repeat in range(1, args.repeats + 1)
            for case in cases for backend in language_backends]
    random.Random(args.seed).shuffle(jobs)
    manifest['expected_runs'] = len(jobs)
    if previous:
        manifest = resume_measurements(manifest, previous)
        snapshot = destination / ('manifest-before-resume-'+str(len(manifest['resumes']))+'.json')
        if snapshot.exists():
            raise RuntimeError('Resume snapshot already exists')
        save(snapshot, previous)
        completed = {record_identity(run) for run in manifest['runs']}
        jobs = [job for job in jobs if job_identity(job) not in completed]
    manifest_path = destination / 'manifest.json'
    save(manifest_path, manifest)
    try:
        completed_before = len(manifest['runs'])
        for number, (repeat, case, backend) in enumerate(jobs, 1):
            identity = job_identity((repeat, case, backend))
            consumed = max((run.get('attempt', 1) for run in manifest['failed_attempts']
                            if record_identity(run) == identity), default=0)
            if consumed > args.retries:
                raise RuntimeError('Failed attempt has exhausted the configured retry budget')
            for attempt in range(consumed, args.retries+1):
                scenario, size, window, threads, count, warmup = case
                engine, rmw, language, server_language = backend
                label = 'r2r' if engine == 'r2r' else rmw
                if args.languages != ['cpp'] or language != 'cpp' or server_language != 'cpp':
                    label += '-' + language
                    if server_language != language:
                        label += '-to-' + server_language
                key = f'{label}/{scenario}/{size}/window{window}/threads{threads}'
                name = key.replace('/', '-') + f'-repeat{repeat}'
                if args.retries:
                    name += f'-attempt{attempt+1}'
                directory = destination / name
                directory.mkdir()
                prefix = 'bench_' + uuid.uuid4().hex[:16]
                with socket.socket() as sock:
                    sock.bind(('127.0.0.1', 0))
                    endpoint = f'tcp/127.0.0.1:{sock.getsockname()[1]}'
                common = ['--topic-congestion', args.topic_congestion, '--host-encoding', args.host_encoding, '--backend', engine, '--case', scenario, '--prefix', prefix,
                          '--bytes', str(size), '--samples', str(count), '--warmup', str(warmup),
                          '--window', str(window), '--threads', str(threads), '--endpoint', endpoint]
                run_env = dict(env)
                if rmw:
                    run_env['RMW_IMPLEMENTATION'] = rmw
                ready_path = directory / 'ready'
                result_path = directory / 'result.json'
                def executable(lang):
                    if engine == 'r2r' and args.r2r_worker:
                        return [args.python, str(HERE / 'worker_launcher.py'), '--language', lang,
                                '--build', str(build), '--plugin', str(binary.parent / 'communication_primitive.so')]
                    return [str(binary)] if lang == 'cpp' else [args.python, str(HERE / 'communication_python.py')]
                server_cmd = executable(server_language) + common + ['--role', 'server', '--ready', str(ready_path)]
                record = dict(key=key, repeat=repeat, attempt=attempt+1, result=str(result_path.relative_to(destination)),
                              samples=count, warmup=warmup, server_command=server_cmd,
                              client_language=language, server_language=server_language,
                              expected=dict(backend=engine, language=language, case=scenario, window=window,
                                            topic_congestion=args.topic_congestion if engine=='r2r' and scenario=='topic' else 'n/a',
                                            host_encoding=args.host_encoding if engine=='r2r' else 'n/a',
                                            executor_threads=threads, payload_bytes=0 if scenario.startswith('action') else size),
                              environment=dict(ROS_DOMAIN_ID=env['ROS_DOMAIN_ID'], RMW_IMPLEMENTATION=rmw,
                                               R2R_MSG_PATH=env['R2R_MSG_PATH']),
                              status='running', loadavg_before=os.getloadavg())
                manifest['runs'].append(record)
                save(manifest_path, manifest)
                print(f'[{number+completed_before}/{manifest["expected_runs"]}] {name} ({count} samples)', flush=True)
                server = client = None
                started = time.monotonic()
                try:
                    with (directory / 'server.log').open('w') as server_log, (directory / 'client.log').open('w') as client_log:
                        server = subprocess.Popen(server_cmd, env=run_env, stdout=server_log,
                                                  stderr=subprocess.STDOUT, start_new_session=True)
                        deadline = time.monotonic() + 25
                        while not ready_path.exists():
                            if server.poll() is not None:
                                raise RuntimeError('Server failed: ' + str(directory / 'server.log'))
                            if time.monotonic() >= deadline:
                                raise TimeoutError('Server readiness timeout')
                            time.sleep(.02)
                        peer_pid = json.loads(ready_path.read_text())['worker_pid'] if engine == 'r2r' and args.r2r_worker else server.pid
                        client_cmd = executable(language) + common + ['--role', 'client', '--peer-pid', str(peer_pid), '--out', str(result_path)]
                        record['client_command'] = client_cmd
                        client = subprocess.Popen(client_cmd, env=run_env, stdout=client_log,
                                                  stderr=subprocess.STDOUT, start_new_session=True)
                        returncode = client.wait(timeout=max(90, count * .1))
                        record['exit_code'] = returncode
                        if returncode:
                            raise RuntimeError('Client failed: ' + str(directory / 'client.log'))
                        if server.poll() is not None:
                            raise RuntimeError('Server exited during measurement')
                        record['status'] = 'passed'
                except Exception as error:
                    record['error'] = str(error)
                finally:
                    stop(client)
                    stop(server)
                    record['elapsed_s'] = time.monotonic() - started
                    record['loadavg_after'] = os.getloadavg()
                    record['server_exit_code'] = server.returncode if server else None
                    if record['status'] != 'passed' or record['server_exit_code'] != 0:
                        record['status'] = 'failed'
                    save(manifest_path, manifest)
                if record['status'] != 'passed':
                    if attempt < args.retries:
                        manifest['failed_attempts'].append(manifest['runs'].pop())
                        save(manifest_path, manifest)
                        print('RETRY recorded failure: '+name, flush=True)
                        continue
                    raise RuntimeError('Benchmark failed: '+record.get('error', str(directory / 'server.log')))
                summarize(manifest, destination)
                break
        result = summarize(manifest, destination)
        if len(manifest['runs']) != manifest['expected_runs'] or any(run['status'] != 'passed' for run in manifest['runs']):
            raise RuntimeError('Incomplete benchmark matrix')
        manifest['status'] = 'passed'
        manifest['completed_events'] = result['completed_events']
    except BaseException as error:
        manifest.update(status='failed', error=str(error))
        raise
    finally:
        manifest['finished_at_utc'] = datetime.datetime.now(datetime.timezone.utc).isoformat()
        save(manifest_path, manifest)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--r2r-build', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--date', required=True)
    parser.add_argument('--languages', nargs='+', choices=['cpp', 'python'], default=['cpp'])
    parser.add_argument('--python', default='/usr/bin/python3')
    parser.add_argument('--r2r-cross-language', action='store_true')
    parser.add_argument('--r2r-worker', action='store_true', help='execute actual R2R Python/Native Worker primitives')
    parser.add_argument('--repeats', type=int, default=3)
    parser.add_argument('--resume', action='store_true', help='resume a failed matrix with matching timed code, binaries and environment; snapshots retained')
    parser.add_argument('--retries', type=int, choices=[0,1], default=0, help='one optional fresh-process retry; failed attempts remain in manifest')
    parser.add_argument('--samples', type=int, default=300)
    parser.add_argument('--throughput-samples', type=int, default=600)
    parser.add_argument('--large-samples', type=int, default=100)
    parser.add_argument('--action-samples', type=int, default=100)
    parser.add_argument('--warmup', type=int, default=30)
    parser.add_argument('--windows', type=int, nargs='+', default=[1, 4])
    parser.add_argument('--threads', type=int, nargs='+', default=[1])
    parser.add_argument('--sizes', type=int, nargs='+', default=[256, 65536, 1048576])
    parser.add_argument('--cases', nargs='+', choices=['topic', 'service', 'action_short', 'action_feedback', 'action_cancel'],
                        default=['topic', 'service', 'action_short', 'action_feedback', 'action_cancel'])
    parser.add_argument('--backends', nargs='+', choices=['r2r', 'ros'], default=['r2r', 'ros'])
    parser.add_argument('--rmw', nargs='+', default=['rmw_cyclonedds_cpp', 'rmw_fastrtps_cpp'])
    parser.add_argument('--domain', type=int, default=174)
    parser.add_argument('--seed', type=int, default=20261130)
    parser.add_argument('--topic-congestion', choices=['drop', 'block'], default='block',
                        help='explicit R2R Topic transmit policy; confirmed-delivery comparisons use block')
    parser.add_argument('--host-encoding', choices=['auto', 'json'], default='auto',
                        help='R2R host ABI negotiation; json forces legacy ABI and JSON RPC over Zenoh for same-build A/B')
    options = parser.parse_args()
    if min(options.repeats, options.samples, options.throughput_samples, options.large_samples, options.action_samples) < 1 or options.warmup < 0:
        parser.error('Counts must be positive; warmup nonnegative')
    if any(not 1 <= value <= 8 for value in options.windows + options.threads) or any(not 16 <= value <= 1048576 for value in options.sizes) or not 0 <= options.domain <= 232:
        parser.error('Windows/threads: 1..8; sizes: 16..1048576; domain: 0..232')
    if any(len(values) != len(set(values)) for values in (options.windows, options.threads, options.sizes, options.cases, options.backends, options.rmw)):
        parser.error('Duplicate selections are not allowed')
    if 'python' in options.languages and options.host_encoding != 'auto':
        parser.error('Python comparisons require automatic ABI negotiation')
    datetime.date.fromisoformat(options.date)
    main(options)
