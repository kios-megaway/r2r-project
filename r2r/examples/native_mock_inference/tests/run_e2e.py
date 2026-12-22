#!/usr/bin/env python3
"""Verify private/transitive DSOs, relocation, model lifecycle, Blobs and daemon cancellation."""
import argparse
import json
import os
from pathlib import Path
import select
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import uuid

EXAMPLE = Path(__file__).resolve().parents[1]
PRIMITIVE_ID = 'R2R.Example.NativeMockInference'


def wait(check, seconds=20):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(.025)
    raise TimeoutError('condition not met')


def free_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


class Worker:
    def __init__(self, executable, package, env, log):
        source, self.input = os.pipe()
        self.output, sink = os.pipe()
        self.process = subprocess.Popen([str(executable), '--in-fd', str(source), '--out-fd', str(sink),
            '--worker-id', '0', '--script-dir', str(package)], pass_fds=(source, sink), env=env, stdout=log, stderr=log)
        os.close(source)
        os.close(sink)

    def close(self):
        os.close(self.input)
        try:
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        os.close(self.output)

    def exact(self, size):
        data = b''
        deadline = time.monotonic() + 10
        while len(data) < size:
            if not select.select([self.output], [], [], max(0, deadline - time.monotonic()))[0]:
                raise TimeoutError('Native Worker response')
            chunk = os.read(self.output, size - len(data))
            if not chunk:
                raise EOFError('Native Worker closed pipe')
            data += chunk
        return data

    def call(self, kind='execute', params=None, config=None, blob=None):
        params = dict(params or {})
        if blob is not None:
            params['__blob_input_indices'] = {'frame': 0}
        header = {'request': kind, 'primitive_id': PRIMITIVE_ID, 'params_json': json.dumps(params)}
        if config is not None:
            header['init_config'] = config
        body = json.dumps(header).encode()
        frame = struct.pack('!III', 0x52325250, len(body), int(blob is not None)) + body
        if blob is not None:
            metadata = b'{"port":"frame"}'
            frame += struct.pack('!IQ', len(metadata), len(blob)) + metadata + blob
        while frame:
            written = os.write(self.input, frame)
            frame = frame[written:]
        magic, length, count = struct.unpack('!III', self.exact(12))
        assert magic == 0x52325250
        result = json.loads(self.exact(length))
        blobs = []
        for _ in range(count):
            meta_length, data_length = struct.unpack('!IQ', self.exact(12))
            blobs.append((json.loads(self.exact(meta_length)), self.exact(data_length)))
        return result, blobs


def main(args):
    build = Path(args.build).resolve()
    cli, native, daemon_bin = (build/'bin'/name for name in ('r2r_cli', 'r2r_native_worker', 'r2r_daemon'))
    env = dict(os.environ, LD_LIBRARY_PATH=str(build/'lib'))
    for key in ('R2R_PROCESS_POOL_SIZE', 'R2R_WORKER_COUNT', 'R2R_WORKER_BIN', 'R2R_DAEMON_TOKEN', 'R2R_CPP_SDK'):
        env.pop(key, None)
    if args.python_home:
        env['PYTHONHOME'] = args.python_home
    with tempfile.TemporaryDirectory(prefix='r2r-mock-inference-') as temp:
        root = Path(temp)
        with (root/'test.log').open('w+') as log:
            def run(*command, expected=0):
                proc = subprocess.run([str(value) for value in command], env=env, stdout=log, stderr=log, timeout=90)
                assert (proc.returncode == 0) == (expected == 0), (command, proc.returncode)
            try:
                # Bundle inventory cleanup and collision checks protect upgrades.
                bundle_dir = root/'bundle-check'; bundle_dir.mkdir()
                a, b = root/'a.so', root/'b.so'
                a.write_bytes(b'version-a'); b.write_bytes(b'version-b')
                bundle_script = root/'bundle.cmake'
                def stage(sources, names):
                    lines = ['cmake_minimum_required(VERSION 3.16)', f'set(destination "{bundle_dir}/lib")',
                        'set(sources '+ ' '.join('"'+str(p)+'"' for p in sources)+')',
                        'set(names '+ ' '.join('"'+name+'"' for name in names)+')',
                        f'include("{build}/sdk/lib/cmake/R2RPrimitiveSDK/R2RBundleRuntime.cmake")']
                    bundle_script.write_text('\n'.join(lines)+'\n')
                stage([a], ['liba.so']); run('/usr/bin/cmake', '-P', bundle_script)
                (bundle_dir/'lib/unmanaged.txt').write_text('preserve')
                stage([b], ['libb.so']); run('/usr/bin/cmake', '-P', bundle_script)
                assert not (bundle_dir/'lib/liba.so').exists()
                assert (bundle_dir/'lib/unmanaged.txt').read_text() == 'preserve'
                stage([a, b], ['libb.so', 'libb.so']); run('/usr/bin/cmake', '-P', bundle_script, expected=1)
                assert (bundle_dir/'lib/libb.so').read_bytes() == b'version-b'
                stage([], []); run('/usr/bin/cmake', '-P', bundle_script)
                assert not (bundle_dir/'lib/libb.so').exists()
                assert (bundle_dir/'lib/unmanaged.txt').is_file()
                source = root/'source'
                shutil.copytree(EXAMPLE, source, ignore=shutil.ignore_patterns('build', 'work', '__pycache__'))
                binaries = root/'build'
                run(cli, 'build', source, '--build-dir', binaries)
                libraries = binaries/'package/lib'
                expected = {'primitive.so', 'libmock_engine.so.1', 'libmock_engine.so.1.2.0',
                    'libmock_score.so.1', 'libmock_score.so.1.2.0'}
                assert expected == {path.name for path in libraries.iterdir()}
                assert all(not path.is_symlink() for path in libraries.iterdir())
                for path in libraries.iterdir():
                    dynamic = subprocess.check_output(['readelf', '-d', str(path)], text=True)
                    assert '$ORIGIN' in dynamic, (path, dynamic)
                    assert str(binaries) not in dynamic, (path, dynamic)
                # Deleting a staged dependency is repaired even without relinking.
                (libraries/'libmock_score.so.1').unlink()
                run('/usr/bin/cmake', '--build', binaries, '--parallel', '2')
                assert (libraries/'libmock_score.so.1').is_file()
                archive = root/'mock.tar.gz'
                run(cli, 'pack', source, '--build-dir', binaries, '--out', archive)
                # No original source or link-time build path is available after this point.
                source.rename(root/'hidden-source')
                binaries.rename(root/'hidden-build')
                installed = root/'installed'
                run(cli, 'install', archive, '--dir', installed)
                package = installed/'R2R_Example_NativeMockInference'

                worker = Worker(native, package, env, log)
                try:
                    response, _ = worker.call('preload', config={'model_id': 'demo', 'seed': 7, 'load_delay_ms': 0})
                    assert response['success'], response
                    first, blobs = worker.call(params={'batch_size': 3, 'score_threshold': 0.0, 'frame_delay_ms': 0, 'return_blob': True})
                    assert first['success'] and first['data']['completed_frames'] == 3, first
                    assert all(len(frame['detections']) == 4 for frame in first['data']['results'])
                    assert len(blobs) == 1 and blobs[0][0]['port'] == 'report'
                    assert json.loads(blobs[0][1]) == first['data']
                    load_id = first['data']['runtime']['load_id']
                    second, _ = worker.call(params={'batch_size': 3, 'score_threshold': 0.0, 'frame_delay_ms': 0})
                    assert second['data']['results'] == first['data']['results']
                    assert second['data']['runtime']['load_id'] == load_id
                    assert second['data']['runtime']['frames'] == 6
                    strict, _ = worker.call(params={'batch_size': 1, 'score_threshold': 1.0, 'frame_delay_ms': 0})
                    assert strict['data']['results'][0]['detections'] == []
                    before, _ = worker.call(params={'action': 'stats'})
                    bad, _ = worker.call(params={'batch_size': -1})
                    after, _ = worker.call(params={'action': 'stats'})
                    assert not bad['success'] and before['data'] == after['data']
                    failure, _ = worker.call(params={'batch_size': 3, 'frame_delay_ms': 0, 'inject_failure_at': 1})
                    assert not failure['success'] and 'injected mock failure' in failure['message']
                    blob_result, _ = worker.call(params={'source': 'blob', 'batch_size': 1, 'frame_delay_ms': 0}, blob=b'\x00\xffframe-data')
                    assert blob_result['success'] and blob_result['data']['results'][0]['input_bytes'] == 12, blob_result
                    assert blob_result['data']['runtime']['load_id'] == load_id
                    assert blob_result['data']['runtime']['failures'] == 1
                    changed, _ = worker.call(params={'action': 'stats'}, config={'model_id': 'second', 'load_delay_ms': 0})
                    assert changed['success'] and changed['data']['load_id'] != load_id
                    assert changed['data']['frames'] == 0
                finally:
                    worker.close()
                print('PASS: relocated private/transitive DSOs, deterministic inference, cache/config, failure recovery and RPC Blobs', flush=True)

                # Imported vendor targets are bundled without modifying their ELF files.
                imported = root/'imported'; imported.mkdir()
                (imported/'r2r_package.yaml').write_text((package/'r2r_package.yaml').read_text())
                (imported/'primitive.cpp').write_text('#include <r2r/primitive.hpp>\n#include "mock_engine.hpp"\n'
                    'r2r::Json execute(r2r::Context&) {return {{"engine",mock_engine_version()}};}\nR2R_PRIMITIVE(execute)\n')
                shutil.copy2(root/'hidden-source/vendor/include/mock_engine.hpp', imported)
                cmake = ['cmake_minimum_required(VERSION 3.16)', 'project(ImportedVendor LANGUAGES CXX)',
                    'find_package(R2RPrimitiveSDK CONFIG REQUIRED)']
                for target in ('engine', 'score'):
                    library = package/f'lib/libmock_{target}.so.1.2.0'
                    cmake += [f'add_library(Vendor_{target} SHARED IMPORTED)',
                        f'set_target_properties(Vendor_{target} PROPERTIES IMPORTED_LOCATION "{library}" IMPORTED_SONAME "libmock_{target}.so.1" INTERFACE_INCLUDE_DIRECTORIES "{imported}")']
                cmake += ['r2r_add_primitive(Imported SOURCES primitive.cpp MANIFEST r2r_package.yaml LIBRARIES Vendor_engine RUNTIME_LIBRARIES Vendor_engine Vendor_score)']
                (imported/'CMakeLists.txt').write_text('\n'.join(cmake)+'\n')
                run(cli, 'build', imported)
                assert (imported/'build/package/lib/libmock_engine.so.1').is_file()
                assert (imported/'build/package/lib/libmock_score.so.1').is_file()
                # Probe must fail when the transitive SONAME cannot be found.
                missing = package/'lib/libmock_score.so.1'
                missing.rename(package/'lib/hidden-score')
                fresh = Worker(native, package, env, log)
                try:
                    failure, _ = fresh.call('describe')
                    assert not failure['success'] and 'libmock_score.so.1' in failure['message'], failure
                finally:
                    fresh.close()
                    (package/'lib/hidden-score').rename(missing)
                print('PASS: IMPORTED targets and clear missing-transitive-library diagnostics', flush=True)

                # Real daemon: preload and reuse through task scheduling, then cancel.
                config_dir = root/'config'; config_dir.mkdir()
                manifest = json.loads(json.dumps({'uuid': 'native_mock_'+uuid.uuid4().hex,
                    'morphology': {'type': 'Generic'}, 'capabilities': [{'id': PRIMITIVE_ID, 'implementations': [
                        {'name': 'native', 'profiles': [{'name': 'default', 'quality': 1.0, 'costs': {'latency': .01, 'compute': .01, 'energy': 0}}]}]}]}))
                (config_dir/'manifest.json').write_text(json.dumps(manifest))
                shutil.copy2(root/'hidden-source/config/tasks.yaml', config_dir/'tasks.yaml')
                sock_path = root/'daemon.sock'
                config = {'security': {'local_auth': False}, 'node': {'manifest_path': 'manifest.json'},
                    'network': {'interface_ip': '127.0.0.1', 'zenoh': {'mode': 'peer', 'connect': [], 'listen_port': free_port()}, 'visualization': {'port': free_port()}},
                    'tasks': {'config_path': 'tasks.yaml', 'journal_dir': str(root/'sessions')},
                    'extensions': {'cpp_primitive_dir': str(installed), 'python_primitive_dir': str(root/'python'),
                        'worker_pool_size': 1, 'worker_pool_min': 1, 'worker_pool_max': 1, 'worker_cancel_kill_timeout_ms': 1000},
                    'collaboration': {'bidding_window_ms': 100, 'silent_threshold': 0, 'safety': {'min_battery_soc': 0}},
                    'time_sync': {'enabled': False}, 'daemon': {'socket_path': str(sock_path)}}
                (root/'python').mkdir()
                (config_dir/'node.json').write_text(json.dumps(config))
                daemon_env = dict(env, R2R_STATE_FILE=str(root/'state.json'), XDG_STATE_HOME=str(root/'state'),
                    XDG_CONFIG_HOME=str(root/'xdg'), R2R_WEBSOCKET_HOST='127.0.0.1')
                daemon = subprocess.Popen([str(daemon_bin), str(config_dir/'node.json')], env=daemon_env, stdout=log, stderr=log)
                def call(command, params=None):
                    with socket.socket(socket.AF_UNIX) as sock:
                        sock.settimeout(15); sock.connect(str(sock_path))
                        payload = json.dumps({'command': command, 'params': params or {}}).encode()
                        sock.sendall(struct.pack('!I', len(payload))+payload)
                        def read(size):
                            data = b''
                            while len(data) < size:
                                chunk = sock.recv(size-len(data))
                                if not chunk: raise EOFError(command)
                                data += chunk
                            return data
                        return json.loads(read(struct.unpack('!I', read(4))[0]))
                def success(command, params=None):
                    result = call(command, params); assert result['success'], result
                    return result.get('data', {})
                def sessions(): return success('list_sessions', {'limit': 100})['sessions']
                def start(task):
                    before = {session['session_id'] for session in sessions()}
                    success('execute_task', {'task_name': task})
                    return wait(lambda: next((s['session_id'] for s in sessions() if s['session_id'] not in before), None))
                def finished(sid):
                    return wait(lambda: next((s for s in sessions() if s['session_id'] == sid and s['status'] not in ('RUNNING', 'PENDING', 'ACCEPTED', 'BIDDING')), None))
                try:
                    wait(lambda: sock_path.exists())
                    wait(lambda: any(p['id'] == PRIMITIVE_ID for p in success('list_primitives')['primitives']))
                    sid = start('native_mock_batch')
                    assert finished(sid)['status'] == 'COMPLETED'
                    report = success('session_report', {'session_id': sid})
                    values = {event['step_id']: event['result'] for event in report['events'] if event['status'] == 'COMPLETED' and event['step_id']}
                    assert values['first_batch']['runtime']['load_id'] == values['second_batch']['runtime']['load_id'] == values['statistics']['load_id']
                    assert values['statistics']['frames'] == 5 and values['statistics']['requests'] == 2
                    blob_sid = start('native_mock_blob')
                    assert finished(blob_sid)['status'] == 'COMPLETED'
                    blob_report = success('session_report', {'session_id': blob_sid})
                    received = next(event['result'] for event in blob_report['events']
                        if event['step_id'] == 'infer_from_blob' and event['status'] == 'COMPLETED')
                    assert received['results'][0]['input_bytes'] > 0
                    slow = start('native_mock_cancel')
                    wait(lambda: any(s['session_id'] == slow and s['status'] == 'RUNNING' for s in sessions()))
                    success('cancel', {'session_id': slow})
                    assert finished(slow)['status'] == 'CANCELLED'
                    # A subsequent task proves the worker slot is usable after cancellation.
                    assert finished(start('native_mock_batch'))['status'] == 'COMPLETED'
                    print('PASS: named tasks, model reuse, scheduled RPC Blob routing, cooperative cancellation and subsequent execution', flush=True)
                finally:
                    daemon.terminate()
                    try: daemon.wait(timeout=8)
                    except subprocess.TimeoutExpired: daemon.kill(); daemon.wait(timeout=3)
            except BaseException:
                log.flush(); log.seek(0)
                print(log.read()[-22000:])
                raise


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', required=True)
    parser.add_argument('--python-home')
    main(parser.parse_args())
