#!/usr/bin/env python3
"""Run a communication benchmark as an actual R2R primitive in a Worker."""
import argparse
import json
import os
from pathlib import Path
import select
import shutil
import signal
import struct
import subprocess
import time

HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--language', choices=['cpp', 'python'], required=True)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--plugin', type=Path, required=True)
    args, rest = parser.parse_known_args()
    options = dict(zip(rest[::2], rest[1::2]))
    role = options['--role']
    destination = Path(options['--ready'] if role == 'server' else options['--out']).parent
    fixture = destination / ('worker-' + role)
    fixture.mkdir()
    marker = fixture / 'stop'
    actual_ready = fixture / 'ready'
    if role == 'server':
        public_ready = Path(options['--ready'])
        options['--ready'] = str(actual_ready)
    options['--stop-marker'] = str(marker)
    root = HERE.parents[1]
    if args.language == 'cpp':
        ident = 'R2R.Benchmark.Communication'
        (fixture / 'lib').mkdir()
        shutil.copy2(args.plugin, fixture / 'lib/primitive.so')
        manifest = dict(id=ident, lang='cpp', version='1.0.0', author='tests', summary='communication verification',
                        args=[], waits=[], emits=[], inputs=[], outputs=[])
        (fixture / 'r2r_package.yaml').write_text(json.dumps(manifest))
    else:
        ident = 'R2R.Benchmark.Python'
        source = '''import argparse
import importlib.util
import json
from pathlib import Path
import time
import r2r
from r2r import R2RPrimitiveBase
@r2r.primitive(name="R2R.Benchmark.Python", version="1.0.0", author="tests",
              spec={"summary":"communication verification", "args":[], "waits":[], "emits":[], "inputs":[], "outputs":[]})
class UserPrimitive(R2RPrimitiveBase):
    def execute(self):
        spec = importlib.util.spec_from_file_location("worker_communication", BENCHMARK_SOURCE)
        bench = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(bench)
        options = self.params["options"]
        values = {key[2:].replace("-", "_"): value for key,value in options.items()}
        values.setdefault("peer_pid", 0)
        values.setdefault("topic_congestion", "block")
        for key in ("bytes", "samples", "warmup", "window", "threads", "peer_pid"):
            values[key] = int(values[key])
        args = argparse.Namespace(**values)
        client = bench.R2R(args, worker=True)
        try:
            if args.role == "server":
                Path(args.ready).write_text("ready\\n")
                while not Path(args.stop_marker).exists():
                    time.sleep(.01)
            else:
                result = bench.measure(client, args)
                result["semantics"]["worker_process"] = True
                Path(args.out).write_text(json.dumps(result, indent=2)+"\\n")
        finally:
            client.close()
        return {"success":True}
'''.replace('BENCHMARK_SOURCE', repr(str(HERE / 'communication_python.py')))
        (fixture / 'R2R_Benchmark_Python.py').write_text(source)
    env = dict(os.environ, R2R_PYTHON_RUNTIME_DIR=str(root / 'r2r_core/python_runtime'))
    config = dict(mode='peer' if role == 'server' else 'client',
                  scouting=dict(multicast=dict(enabled=False), gossip=dict(enabled=False), delay=0))
    config['listen' if role == 'server' else 'connect'] = dict(endpoints=[options['--endpoint']])
    env['R2R_ZENOH_CONFIG'] = json.dumps(config)
    if args.language == 'python':
        env['PYTHONHOME'] = '/usr/local'
    command_read, command_write = os.pipe()
    result_read, result_write = os.pipe()
    worker = subprocess.Popen([str(args.build / 'bin' / ('r2r_native_worker' if args.language == 'cpp' else 'r2r_worker')),
        '--in-fd', str(command_read), '--out-fd', str(result_write), '--worker-id', '0', '--script-dir', str(fixture)],
        pass_fds=(command_read, result_write), env=env, start_new_session=True)
    os.close(command_read)
    os.close(result_write)
    interrupted = False
    def stop(*_):
        nonlocal interrupted
        interrupted = True
        marker.touch()
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    deadline = time.monotonic() + max(120, int(options['--samples'])*.2)
    def exact(size):
        result = bytearray()
        while len(result) < size:
            if time.monotonic() > deadline:
                raise TimeoutError('Worker pipe response timeout')
            if not select.select([result_read], [], [], .1)[0]:
                continue
            part = os.read(result_read, size-len(result))
            if not part:
                raise RuntimeError('Worker pipe closed unexpectedly')
            result.extend(part)
        return bytes(result)
    try:
        header = dict(request='execute', primitive_id=ident,
                      params_json=json.dumps(options if args.language == 'cpp' else dict(options=options)),
                      session_id=options['--prefix'], step_id=role)
        encoded = json.dumps(header).encode()
        message = struct.pack('!III', 0x52325250, len(encoded), 0) + encoded
        offset = 0
        while offset < len(message):
            offset += os.write(command_write, message[offset:])
        if role == 'server':
            while not actual_ready.exists():
                if select.select([result_read], [], [], .02)[0]:
                    break
                if worker.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError('Worker failed to initialize')
            if actual_ready.exists():
                pending_ready = public_ready.with_suffix('.pending')
                pending_ready.write_text(json.dumps(dict(worker_pid=worker.pid)))
                pending_ready.replace(public_ready)
        magic, size, blobs = struct.unpack('!III', exact(12))
        if magic != 0x52325250 or blobs:
            raise RuntimeError('Unexpected Worker response frame')
        result = json.loads(exact(size))
        if not result.get('success'):
            raise RuntimeError('Primitive failed: '+str(result))
    finally:
        marker.touch()
        os.close(command_write)
        os.close(result_read)
        try:
            worker.wait(timeout=5)
        except subprocess.TimeoutExpired:
            os.killpg(worker.pid, signal.SIGKILL)
            worker.wait(timeout=5)
        if worker.returncode:
            raise RuntimeError('Worker exit code '+str(worker.returncode))


if __name__ == '__main__':
    main()
