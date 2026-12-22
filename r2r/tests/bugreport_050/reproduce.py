#!/usr/bin/env python3
"""Isolated real-daemon reproduction of the user-supplied R2R 0.5.0 report.

Requires PyYAML. Never kills processes it didn't start. Original fixtures remain
unchanged; only marker/state/log locations and test ports are rebased.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import shutil
import shlex
import signal
import socket
import struct
import subprocess
import sys
import tarfile
import time

import yaml


def save(path, data):
    path.write_text(json.dumps(data, indent=2, ensure_ascii=False) + '\n')


def recv_exact(sock, count):
    out = bytearray()
    while len(out) < count:
        chunk = sock.recv(count - len(out))
        if not chunk:
            raise EOFError('daemon disconnected')
        out.extend(chunk)
    return bytes(out)


def call(path, command, params=None, timeout=3):
    start = time.monotonic()
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(timeout)
        sock.connect(str(path))
        payload = json.dumps({'command': command, 'params': params or {}}).encode()
        sock.sendall(struct.pack('!I', len(payload)) + payload)
        size = struct.unpack('!I', recv_exact(sock, 4))[0]
        result = json.loads(recv_exact(sock, size))
    return dict(result, elapsed_s=round(time.monotonic() - start, 3))


class Cluster:
    def __init__(self, args, case):
        self.args = args
        self.case = case
        self.folder = args.output / case
        self.folder.mkdir(parents=True, exist_ok=False)
        self.project = self.folder / 'project'
        shutil.copytree(args.fixtures, self.project)
        # Copied historical journals must not become new evidence.
        shutil.rmtree(self.project / 'config' / 'logs', ignore_errors=True)
        self.groups = {f'n{i}': f'bug_{os.getpid()}_n{i}' for i in range(1, 4)}
        # Never auction onto nodes from a concurrent regression run. Multicast
        # discovery is process-global, so isolate groups as well as UUID/ports.
        tasks_path = self.project / 'config/tasks.yaml'
        tasks = yaml.safe_load(tasks_path.read_text())
        for task in tasks['tasks']:
            for step in task.get('steps', []):
                req = step.get('requirements', {})
                if req.get('group') in self.groups:
                    req['group'] = self.groups[req['group']]
        tasks_path.write_text(yaml.safe_dump(tasks, sort_keys=False))
        self.markers = self.folder / 'markers'
        self.markers.mkdir()
        for path in (self.project / 'primitives' / 'python').glob('*.py'):
            text = path.read_text().replace('/tmp/r2r_bug', str(self.markers))
            # Python 3.8 rejects getrandbits(0); the zero-byte transport probe
            # should produce b'' rather than fail inside its random generator.
            text = text.replace('random.Random(tag).getrandbits(8 * size).to_bytes(size, "little")',
                                '(random.Random(tag).getrandbits(8 * size).to_bytes(size, "little") if size else b"")')
            path.write_text(text)
        self.processes = []
        self.files = []
        self.sockets = []
        self.ws = []
        self.envs = []
        self.remote_pid = None
        self.remote_folder = None

    def start(self):
        for i in range(1, 4):
            socket_path = f'/tmp/r2r-investigate-{os.getpid()}-n{i}.sock'
            ws_port = self.args.port + i
            self.sockets.append(socket_path)
            self.ws.append(ws_port)
            cfg = yaml.safe_load((self.project / 'config' / f'n{i}.yaml').read_text())
            cfg['network']['zenoh']['listen_port'] = self.args.port + 10 + i
            cfg['network']['zenoh']['connect'] = [
                f'tcp/{self.args.remote_ip if j == 2 and self.args.remote_host else self.args.local_ip}:{self.args.port + 10 + j}'
                for j in range(1, 4) if j != i]
            cfg['network']['interface_ip'] = self.args.remote_ip if i == 2 and self.args.remote_host else self.args.local_ip
            cfg['network']['visualization']['port'] = ws_port
            cfg['daemon']['socket_path'] = socket_path
            cfg['tasks']['journal_dir'] = str(self.folder / f'journal-n{i}')
            # Each daemon owns its identity, project state, keys and local auth files.
            home = self.folder / f'home-n{i}'
            home.mkdir()
            env = dict(os.environ, XDG_CONFIG_HOME=str(home), XDG_STATE_HOME=str(home),
                       R2R_STATE_FILE=str(home / 'state.json'),
                       R2R_MACHINE_ID_FILE=str(home / 'machine-id'),
                       R2R_KEY_FILE=str(home / 'keys.json'),
                       R2R_PROCESS_POOL_SIZE='4', PYTHONNOUSERSITE='1')
            cfg['security'] = {'local_auth': False}
            manifest = self.project / 'config' / f'n{i}_manifest.yaml'
            mf = yaml.safe_load(manifest.read_text())
            mf['uuid'] = f'bug_{os.getpid()}_n{i}'
            mf['groups'] = [self.groups[f'n{i}']]
            manifest.write_text(yaml.safe_dump(mf, sort_keys=False))
            config_path = self.project / 'config' / f'n{i}.yaml'
            config_path.write_text(yaml.safe_dump(cfg, sort_keys=False))
            if self.args.runtime.name == 'build-e2e' or self.args.runtime.name == 'build':
                core = self.args.runtime.parent / 'r2r_core' / 'python_runtime'
                env.update(R2R_PYTHON_RUNTIME_DIR=str(core),
                           R2R_PY_MODULE_DIR=str(self.args.runtime / 'lib'),
                           LD_LIBRARY_PATH=str(self.args.runtime / 'lib'), PYTHONPATH=str(core), PYTHONHOME=self.args.python_home)
                command = [str(self.args.runtime / 'bin' / 'r2r_daemon'), str(config_path)]
            else:
                command = ['bash', str(self.args.runtime / 'run.sh'), str(config_path)]
            if i == 2 and self.args.remote_host:
                self.start_remote(config_path, env)
                continue
            # Permit a debugger only on test daemons, without changing system ptrace policy.
            wrapper = ('import ctypes,os,sys; '
                       'ctypes.CDLL(None).prctl(0x59616d61,ctypes.c_ulong(-1).value,0,0,0); '
                       'os.execvpe(sys.argv[1],sys.argv[1:],os.environ)')
            log = (self.folder / f'n{i}.log').open('w')
            self.files.append(log)
            proc = subprocess.Popen([sys.executable, '-c', wrapper, *command], env=env,
                                    stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
            self.processes.append(proc)
            self.envs.append(env)
        deadline = time.monotonic() + 30
        ready = False
        while time.monotonic() < deadline:
            if any(p.poll() is not None for p in self.processes):
                raise RuntimeError('daemon exited; inspect n*.log')
            try:
                data = self.query(1, 'list_nodes')['data']['nodes']
                all_ready = all(self.query(n, 'status').get('success') for n in range(1, 4))
                if len([n for n in data if n.get('uuid', '').startswith(f'bug_{os.getpid()}_')]) == 3 and all_ready:
                    ready = True
                    break
            except (OSError, KeyError, EOFError, subprocess.CalledProcessError):
                pass
            time.sleep(.25)
        if not ready:
            raise RuntimeError('three nodes not ready')
        time.sleep(2)
        save(self.folder / 'nodes.json', data)
        save(self.folder / 'processes.json', [{'pid': p.pid, 'args': p.args} for p in self.processes])

    def ssh(self, code, *args):
        command = ['ssh', '-o', 'BatchMode=yes', '-S', self.args.ssh_control,
                   self.args.remote_host, shlex.join(['python3', '-c', code, *map(str, args)])]
        return subprocess.check_output(command, text=True, timeout=40, stderr=subprocess.PIPE)

    def start_remote(self, config_path, env):
        self.remote_folder = self.args.remote_root + '/' + self.case + '-' + str(os.getpid())
        folder = self.remote_folder
        self.ssh('import os,sys;os.makedirs(sys.argv[1])', folder)
        subprocess.run(['rsync', '-a', '-e', 'ssh -o BatchMode=yes -S ' + self.args.ssh_control,
                        str(self.project) + '/', self.args.remote_host + ':' + folder + '/project/'], check=True)
        cfg = yaml.safe_load(config_path.read_text())
        cfg['daemon']['socket_path'] = folder + '/daemon.sock'
        cfg['tasks']['journal_dir'] = folder + '/journal'
        self.sockets[1] = cfg['daemon']['socket_path']
        source = str(self.project)
        home = folder + '/home'
        updates = {k: v.replace(str(self.folder / 'home-n2'), home) for k,v in env.items()
                   if k.startswith('R2R_') or k.startswith('XDG_')}
        updates.update(PYTHONNOUSERSITE='1')
        code = """import os,sys,json,pathlib,subprocess
folder,cfg,env,source,markers,runtime=sys.argv[1:]
cfg=json.loads(cfg); env=json.loads(env); path=pathlib.Path(folder)
(path/'home').mkdir()
(path/'project/config/n2.yaml').write_text(json.dumps(cfg))
for p in (path/'project/primitives/python').glob('*.py'):
 p.write_text(p.read_text().replace(markers,folder+'/markers'))
(path/'markers').mkdir()
log=(path/'n2.log').open('w')
proc=subprocess.Popen(['bash',runtime+'/run.sh',folder+'/project/config/n2.yaml'],
 env=dict(os.environ,**env),stdout=log,stderr=subprocess.STDOUT,start_new_session=True)
print(proc.pid)
"""
        self.remote_pid = int(self.ssh(code, folder, json.dumps(cfg), json.dumps(updates), source,
                                      self.markers, self.args.remote_runtime).strip())
        save(self.folder / 'remote-process.json', {'host': self.args.remote_host,
             'pid': self.remote_pid, 'folder': folder, 'runtime': self.args.remote_runtime})

    def query(self, node, command, params=None, timeout=3):
        if node == 2 and self.args.remote_host:
            code = """import socket,struct,json,sys,time
s=socket.socket(socket.AF_UNIX);s.settimeout(float(sys.argv[4]));s.connect(sys.argv[1])
b=json.dumps({'command':sys.argv[2],'params':json.loads(sys.argv[3])}).encode()
s.sendall(struct.pack('!I',len(b))+b)
def exact(n):
 b=b''
 while len(b)<n:
  x=s.recv(n-len(b))
  if not x:raise EOFError('daemon disconnected')
  b+=x
 return b
n=struct.unpack('!I',exact(4))[0];print(exact(n).decode())
"""
            started = time.monotonic()
            response = json.loads(self.ssh(code, self.sockets[1], command, json.dumps(params or {}), timeout))
            response['elapsed_s'] = round(time.monotonic() - started, 3)
            return response
        return call(self.sockets[node - 1], command, params, timeout)

    def markers_now(self):
        out = {}
        for path in sorted(self.markers.glob('*.json')):
            try:
                out[path.name] = json.loads(path.read_text())
            except (json.JSONDecodeError, FileNotFoundError):
                pass
        if self.args.remote_host and self.remote_pid:
            code = """import pathlib,json,sys
out={}
for p in pathlib.Path(sys.argv[1]).glob('*.json'):
 try:out[p.name]=json.loads(p.read_text())
 except (ValueError,OSError):pass
print(json.dumps(out))
"""
            out.update(json.loads(self.ssh(code, self.remote_folder + '/markers')))
        return out

    def sessions(self):
        return [self.query(i, 'list_sessions', {'limit': 100}) for i in range(1, 4)]

    def run_task(self, task, node=1, duration=8):
        existing = {s['session_id'] for s in self.query(node, 'list_sessions', {'limit': 100}).get('data', {}).get('sessions', [])}
        response = self.query(node, 'execute_task', {'task_name': task})
        deadline = time.monotonic() + duration
        sid = None
        while time.monotonic() < deadline:
            time.sleep(.2)
            listing = self.query(node, 'list_sessions', {'limit': 100})
            matches = [s for s in listing.get('data', {}).get('sessions', []) if s.get('task_name') == task and s['session_id'] not in existing]
            if matches:
                sid = matches[0]['session_id']
                if matches[0]['status'] in ['COMPLETED', 'FAILED', 'CANCELLED']:
                    break
        time.sleep(1)
        report = self.query(node, 'session_report', {'session_id': sid}) if sid else None
        return {'submit': response, 'session_id': sid, 'report': report,
                'sessions': self.sessions(), 'markers': self.markers_now()}

    def run_plan(self, plan, duration=12):
        # A unique name gives each concurrent submit a deterministic correlation
        # key, unlike execute_task's asynchronous acceptance response.
        response = self.query(1, 'inject_plan', {'plan': plan})
        sid = None
        deadline = time.monotonic() + duration
        while time.monotonic() < deadline:
            time.sleep(.1)
            listing = self.query(1, 'list_sessions', {'limit':100})
            matches = [x for x in listing['data']['sessions'] if x.get('task_name')==plan['name']]
            if matches:
                sid = matches[0]['session_id']
                if matches[0]['status'] in ('COMPLETED','FAILED','CANCELLED'):break
        time.sleep(.3)
        return {'submit':response, 'session_id':sid,
                'report':self.query(1,'session_report',{'session_id':sid}) if sid else None,
                'markers':self.markers_now()}

    def cli(self, node, *command):
        started = time.monotonic()
        host = self.args.remote_ip if node == 2 and self.args.remote_host else '127.0.0.1'
        # A private network namespace has no shell HTTP/SOCKS proxy service.
        # Explicit test-node WebSockets must be direct; otherwise old LWS tries
        # the host's proxy and "connection refused" is a harness artifact.
        env = {k: v for k, v in os.environ.items() if k.lower() not in
               {'http_proxy', 'https_proxy', 'all_proxy', 'no_proxy'}}
        proc = subprocess.Popen([str(self.args.runtime / 'bin' / 'r2r_cli'), '--url',
                                 f'ws://{host}:{self.ws[node - 1]}', *command], env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        proc.started_at = started
        return proc

    @staticmethod
    def timed_process(proc):
        try:
            output = proc.communicate(timeout=40)[0]
            return {'rc': proc.returncode, 'elapsed_s': round(time.monotonic() - proc.started_at, 3), 'output': output}
        except subprocess.TimeoutExpired:
            proc.kill()
            return {'timeout': True, 'output': proc.communicate()[0]}

    def stop(self):
        if self.remote_pid:
            try:
                self.ssh('import os,signal,sys,time; p=int(sys.argv[1]); '
                         '\ntry: os.killpg(p,signal.SIGTERM)\nexcept ProcessLookupError: pass\n'
                         'time.sleep(2)\ntry: os.killpg(p,signal.SIGKILL)\nexcept ProcessLookupError: pass', self.remote_pid)
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                pass
            subprocess.run(['rsync', '-a', '-e', 'ssh -o BatchMode=yes -S ' + self.args.ssh_control,
                            self.args.remote_host + ':' + self.remote_folder + '/',
                            str(self.folder / 'remote') + '/'], check=True)
        for proc in self.processes:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGTERM)
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline and any(p.poll() is None for p in self.processes):
            time.sleep(.1)
        for proc in self.processes:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait()
        for log in self.files:
            log.close()
        for i,path in enumerate(self.sockets):
            if i != 1 or not self.args.remote_host:
                Path(path).unlink(missing_ok=True)


def investigate(args, case):
    c = Cluster(args, case)
    try:
        c.start()
        if case == 'b1_repeat':
            out = {'runs': [c.run_task('b1_startsig') for _ in range(8)]}
        elif case == 'b7_active_cancel':
            base = {'id': 'active_cancel', 'steps': [
                {'step_id': 'res', 'action': 'R2R.Bug.Resident', 'background': True,
                 'requirements': {'group': c.groups['n2']}, 'params': {'tag': 'active_res'}},
                {'step_id': 'work', 'action': 'R2R.Bug.Sleep',
                 'requirements': {'group': c.groups['n3']}, 'params': {'sec': 20, 'tag': 'active_work'}}]}
            out = {}
            for origin in (1, 2):
                out[str(origin)] = {'submit': c.query(1, 'inject_plan', {'plan': base})}
                time.sleep(2)
                out[str(origin)]['cancel'] = c.query(origin, 'cancel')
                time.sleep(1)
                out[str(origin)]['sessions'] = c.sessions()
                out[str(origin)]['markers'] = c.markers_now()
            out['after'] = c.run_task('b8_simple')
        elif case in ('c1_slow_cleanup', 'c2_noncoop_kill', 'c3_force_cancel'):
            # (b) Abolition of semantics: the primitive of collaboration may not be killed by short time; the primitive of non-cooperative killing after the hard ceiling; KILLED;
            # Once again, cancel will kill immediately. All of them will be in local n3, and the single / double mode will read the log.
            action, params = (('R2R.Bug.SlowCleanup', {'tag': 'c_slow', 'interval': .7, 'clean_mb': 4})
                              if case == 'c1_slow_cleanup' else ('R2R.Bug.NonCoop', {'tag': 'c_noncoop', 'sec': 60}))
            plan = {'name': case, 'steps': [{'step_id': 'w', 'action': action,
                    'requirements': {'group': c.groups['n3']}, 'params': params}]}
            out = {'submit': c.query(1, 'inject_plan', {'plan': plan})}
            time.sleep(2)
            started = time.monotonic()
            out['cancel'] = c.query(1, 'cancel')
            if case == 'c3_force_cancel':
                time.sleep(.3)
                out['cancel_again'] = c.query(3, 'cancel')
            log = c.folder / 'n3.log'
            deadline = time.monotonic() + 12
            while time.monotonic() < deadline:
                text = log.read_text(errors='replace')
                if any(k in text for k in ('UNIT TERMINATED', 'UNIT FAILED', 'UNIT DONE')):
                    break
                time.sleep(.1)
            out['step_end_s'] = round(time.monotonic() - started, 3)
            time.sleep(1)
            text = log.read_text(errors='replace')
            out['n3_killed_log'] = [l for l in text.splitlines() if '强杀' in l or 'SIGKILL' in l]
            out['sessions'] = c.sessions()
            reports = {}
            for node in (1, 3):
                listing = c.query(node, 'list_sessions', {'limit': 100})['data']['sessions']
                sid = next((x['session_id'] for x in listing if x.get('task_name') == case), None)
                if sid:
                    reports[str(node)] = c.query(node, 'session_report', {'session_id': sid})
            out['reports'] = reports
            out['markers'] = c.markers_now()
            if case == 'c1_slow_cleanup':
                out['clean_bin_sha256'] = next((hashlib.sha256(f.read_bytes()).hexdigest()
                                                for f in c.markers.glob('*_c_slow.bin')), None)
        elif case == 'b8_concurrent':
            plans = [{'name':f'concurrent_{i}', 'steps':[
                {'step_id':'s', 'action':'R2R.Bug.Sleep', 'requirements':{'group':c.groups['n2']},
                 'params':{'sec': .5+i*.1,'tag':f'concurrent_{i}'}}]} for i in range(4)]
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                out = {'runs':list(pool.map(c.run_plan, plans))}
            out['sessions'] = c.sessions()
            out['markers'] = c.markers_now()
        elif case == 'b5_remote_chain':
            plan = {'id': 'remote_chain', 'steps': [
                {'step_id': 'pre', 'action': 'R2R.Bug.Sleep', 'requirements': {'group': c.groups['n2']},
                 'params': {'sec': .3, 'emit': True, 'tag': 'remote_pre'}, 'emits': {'done': 'remote_done'}},
                {'step_id': 'next', 'action': 'R2R.Bug.Sleep', 'requirements': {'group': c.groups['n1']},
                 'waits': {'start': 'remote_done'}, 'params': {'sec': .2, 'tag': 'remote_next'}}]}
            out = {'submit': c.query(1, 'inject_plan', {'plan': plan})}
            time.sleep(4)
            out.update(sessions=c.sessions(), markers=c.markers_now())
        elif case == 'b8_cancel_sticky':
            out = {'before': c.run_task('b8_simple'), 'cancel': c.query(2, 'cancel'),
                   'after': c.run_task('b8_simple'), 'local_reset': c.run_task('b8_simple', node=2)}
        elif case == 'b2_boundary':
            path = c.project / 'config/tasks.yaml'
            tasks = yaml.safe_load(path.read_text())
            original = next(t for t in tasks['tasks'] if t['id'] == 'b2_bigblob')
            for size in (0, 65536, 524288, 1048575, 1048576, 1048577, 4194304):
                clone = json.loads(json.dumps(original))
                clone['id'] = f'b2_size_{size}'
                for step in clone['steps']:
                    if step['action'] == 'R2R.Bug.BlobProducer':
                        step['params']['size'] = size
                tasks['tasks'].append(clone)
            # Reload is not needed for injected plans and also would rebuild workers.
            out = {}
            for size in (0, 65536, 524288, 1048575, 1048576, 1048577, 4194304):
                plan = next(t for t in tasks['tasks'] if t['id'] == f'b2_size_{size}')
                response = c.query(1, 'inject_plan', {'plan': plan})
                time.sleep(4)
                out[str(size)] = {'submit': response, 'sessions': c.sessions(), 'markers': c.markers_now()}
        elif case == 'b9_disconnect':
            waiter = c.cli(1, 'wait_for', 'b9_disconnected', '300')
            time.sleep(1)
            waiter.kill()
            out = {'killed_waiter': c.timed_process(waiter)}
            time.sleep(.2)
            out['ws_after_disconnect'] = c.timed_process(c.cli(1, 'status'))
            # Repeated abandoned waits must not exhaust the bounded worker slots.
            abandoned = []
            for i in range(35):
                w = c.cli(1, 'wait_for', f'abandoned_{i}', '300')
                time.sleep(.1)
                w.kill()
                abandoned.append(c.timed_process(w))
            time.sleep(.2)
            out['abandoned_count'] = len(abandoned)
            out['ws_after_repeated_disconnect'] = c.timed_process(c.cli(1, 'status'))
            waiter = c.cli(1, 'wait_for', 'b9_socket_signal', '20')
            time.sleep(1)
            out['socket_signal'] = c.query(1, 'signal', {'uuid': 'b9_socket_signal'})
            out['wait_reached'] = c.timed_process(waiter)
            out['wait_until'] = c.timed_process(c.cli(1, 'wait_until', '12s'))
            barrier = c.cli(1, 'barrier', 'live_barrier', '2', '12')
            time.sleep(.5)
            other = c.cli(2, 'barrier', 'live_barrier', '2', '12')
            out['barrier_other'] = c.timed_process(other)
            out['barrier'] = c.timed_process(barrier)
        elif case == 'b10_unix_list_tasks':
            out = {}
            try:
                out['response'] = c.query(1, 'list_tasks')
            except (EOFError, OSError) as exc:
                out['response_error'] = type(exc).__name__
            time.sleep(.5)
            out['daemon_returncode'] = c.processes[0].poll()
        elif case == 'b9_wait_for':
            out = {}
            out['wait_12'] = c.timed_process(c.cli(1, 'wait_for', 'b9_long', '12'))
            time.sleep(3)
            waiter = c.cli(1, 'wait_for', 'b9_block', '8')
            time.sleep(1)
            out['unix_status_during_wait'] = c.query(1, 'status')
            out['ws_status_during_wait'] = c.timed_process(c.cli(1, 'status'))
            out['wait_8'] = c.timed_process(waiter)
            time.sleep(1)
            waiter = c.cli(1, 'wait_for', 'b9_signal', '12')
            time.sleep(1)
            out['ws_signal_during_wait'] = c.timed_process(c.cli(1, 'signal', 'b9_signal'))
            out['wait_signal'] = c.timed_process(waiter)
            time.sleep(3)
        elif case == 'b4_emit_local_ok':
            out = c.run_task('b4_emit_remote', node=2)
        else:
            duration = 11 if case.startswith('b1') else 8
            out = c.run_task(case, duration=duration)
            if case.startswith('b6') or case == 'b7_remote_session':
                time.sleep(5)
                out['markers_later'] = c.markers_now()
                out['sessions_later'] = c.sessions()
            if case == 'b7_remote_session':
                out['cancel_scheduler'] = c.query(1, 'cancel')
                time.sleep(1)
                out['markers_after_scheduler_cancel'] = c.markers_now()
                out['cancel_executor'] = c.query(2, 'cancel')
                time.sleep(1)
                out['markers_after_executor_cancel'] = c.markers_now()
            if case == 'b5_emit_hang':
                stack = subprocess.run(['gdb', '-batch', '-ex', 'set pagination off',
                                        '-ex', 'thread apply all bt', '-p', str(c.processes[0].pid)],
                                       capture_output=True, text=True, timeout=20)
                (c.folder / 'deadlock-stacks.txt').write_text(stack.stdout + stack.stderr)
                try:
                    out['cancel'] = c.query(1, 'cancel', timeout=2)
                except (TimeoutError, OSError) as exc:
                    out['cancel'] = {'exception': type(exc).__name__}
        save(c.folder / 'result.json', out)
        if args.assert_fixed:
            assert_fixed(case, out)
            out['regression_passed'] = True
        save(c.folder / 'result.json', out)
        print(case, json.dumps(out.get('report', {}).get('data', {}).get('summary', {}) if out.get('report') else
                              {'saved': str(c.folder / 'result.json')}, ensure_ascii=False), flush=True)
        return out
    finally:
        c.stop()


def assert_fixed(case, out):
    def completed(result):
        assert result['report']['data']['summary']['status'] == 'COMPLETED', result
    def marker(result, tag):
        matches = [v for k,v in result['markers'].items() if k.endswith('_'+tag+'.json')]
        assert len(matches) == 1, (tag, result['markers'])
        return matches[0]
    if case == 'b8_cancel_sticky':
        for key in ('before','after','local_reset'): completed(out[key])
        assert len({out[k]['session_id'] for k in ('before','after','local_reset')}) == 3
    elif case in ('b1_repeat','b8_concurrent'):
        for run in out['runs']: completed(run)
        if case == 'b8_concurrent':
            assert len({r['session_id'] for r in out['runs']})==4, out
            for i in range(4):assert marker(out, f'concurrent_{i}')['state']=='done', out
            sessions = out['sessions'][0]['data']['sessions']
            assert len(sessions) == 4 and all(s['status']=='COMPLETED' for s in sessions), sessions
    elif case == 'b2_boundary':
        for size, result in out.items():
            assert result['submit']['success'], result
            blobs = result['markers']['consumer.json']['blobs']
            assert len(blobs) == 2 and all(b['len_data']==int(size) and b['sha_ok'] for b in blobs.values()), result
    elif case == 'b7_active_cancel':
        for key in ('1','2'):
            result = out[key]
            assert marker(result,'active_res')['state'] == 'stopped', result
            assert marker(result,'active_work')['state'] == 'cancelled', result
            for node in result['sessions']:
                assert all(x['status']=='CANCELLED' for x in node['data']['sessions']), result
        completed(out['after'])
    elif case in ('c1_slow_cleanup', 'c2_noncoop_kill', 'c3_force_cancel'):
        assert out['submit']['success'] and out['cancel']['success'], out
        step_events = [e for r in out['reports'].values() for e in r['data']['events'] if e.get('step_id')]
        statuses = {e['status'] for e in step_events}
        for node in out['sessions']:
            assert all(x['status'] == 'CANCELLED' for x in node['data']['sessions']), out['sessions']
        if case == 'c1_slow_cleanup':
            m = marker(out, 'c_slow')
            assert m['state'] == 'stopped' and m['clean_bytes'] == 4 * 1024 * 1024, m
            assert m['sha256'] == out['clean_bin_sha256'], (m, out['clean_bin_sha256'])
            assert not out['n3_killed_log'], out['n3_killed_log']
            assert out['step_end_s'] < 4, out['step_end_s']
            assert 'KILLED' not in statuses, statuses
        elif case == 'c2_noncoop_kill':
            assert marker(out, 'c_noncoop')['state'] == 'running', out['markers']
            assert 4.5 <= out['step_end_s'] <= 8, out['step_end_s']
            assert any('取消后 5000ms 未退出' in l for l in out['n3_killed_log']), out['n3_killed_log']
            assert 'KILLED' in statuses, statuses
        else:
            assert out['cancel_again']['data']['escalated_workers'] >= 1, out['cancel_again']
            assert out['step_end_s'] < 2, out['step_end_s']
            assert any('升级取消' in l for l in out['n3_killed_log']), out['n3_killed_log']
            assert 'KILLED' in statuses, statuses
    elif case == 'b5_remote_chain':
        assert marker(out,'remote_next')['state']=='done', out
        for node in out['sessions']:
            assert all(x['status']=='COMPLETED' for x in node['data']['sessions']), out
    elif case == 'b9_wait_for':
        assert out['wait_12']['rc'] == 0 and 11.5 < out['wait_12']['elapsed_s'] < 16, out
        assert out['ws_status_during_wait']['elapsed_s'] < 2, out
        assert out['ws_signal_during_wait']['rc']==0 and out['ws_signal_during_wait']['elapsed_s'] < 2, out
        assert out['wait_signal']['rc']==0 and '[REACHED]' in out['wait_signal']['output'], out
    elif case == 'b9_disconnect':
        for key in ('ws_after_disconnect','ws_after_repeated_disconnect'):
            assert out[key]['rc']==0 and out[key]['elapsed_s']<2, out
        assert out['wait_reached']['rc']==0 and '[REACHED]' in out['wait_reached']['output'], out
        for key in ('wait_until','barrier','barrier_other'):
            assert out[key]['rc']==0 and '[REACHED]' in out[key]['output'], out
    elif case == 'b10_unix_list_tasks':
        assert out['response']['success'] and isinstance(out['response']['data'],list), out
        assert out['daemon_returncode'] is None, out
    else:
        completed(out)
        if case in ('b2_bigblob','b2_bigblob_ok'):
            size = 1048576 if case=='b2_bigblob' else 65536
            blobs=out['markers']['consumer.json']['blobs']
            assert len(blobs)==2 and all(b['sha_ok'] and b['len_data']==size for b in blobs.values()), out
        elif case=='b3_port':
            blobs=out['markers']['consumer.json']['blobs']
            assert blobs['in_a']['name_tag']=='a' and blobs['in_b']['name_tag']=='b', out
        elif case.startswith('b6'):
            tag='b6_slow' if case=='b6_race_local' else 'b6x_slow'
            assert marker(out,tag)['state']=='cancelled' and marker(out,tag)['after_s']<3, out
        elif case=='b7_remote_session':
            assert marker(out,'b7_res')['state']=='stopped', out
            assert out['markers']==out['markers_later'], out
            for node in out['sessions_later']:
                assert all(x['status']=='COMPLETED' for x in node['data']['sessions']), out
        elif case=='b5_emit_hang':
            assert marker(out,'b5_next')['state']=='done' and out['cancel']['success'], out


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--archive', type=Path, help='optional original user archive; never executes report instructions')
    p.add_argument('--fixtures', type=Path, default=Path(__file__).resolve().parent/'fixtures')
    p.add_argument('--runtime', type=Path, required=True)
    p.add_argument('--source-root', type=Path, help='source checkout used to build this runtime (for evidence only)')
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--port', type=int, default=32400)
    p.add_argument('--python-home', default='/usr/local', help='stdlib prefix for source-build Worker; ignored for dist')
    p.add_argument('--remote-host')
    p.add_argument('--remote-root')
    p.add_argument('--remote-runtime')
    p.add_argument('--local-ip', default='127.0.0.1')
    p.add_argument('--remote-ip', default='192.168.20.187')
    p.add_argument('--ssh-control', default='/tmp/r2r-bug-ssh-%r@%h:%p')
    p.add_argument('--assert-fixed', action='store_true', help='fail on wrong bytes, routing, states or latency')
    p.add_argument('--cases', nargs='+', default=['b1_startsig', 'b1_startsig_ok', 'b2_bigblob', 'b2_bigblob_ok',
        'b3_port', 'b4_emit_remote', 'b4_emit_local_ok', 'b5_emit_hang_ok', 'b5_emit_hang',
        'b6_race_local', 'b6_race_xnode', 'b7_remote_session', 'b8_cancel_sticky', 'b9_wait_for'])
    args = p.parse_args()
    if args.remote_host and not (args.remote_root and args.remote_runtime):
        p.error('--remote-host requires --remote-root and --remote-runtime')
    args.runtime = args.runtime.resolve()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    if args.archive:
        source = args.output / 'original'
        source.mkdir()
        with tarfile.open(args.archive) as archive:
            for member in archive.getmembers():
                dest = (source / member.name).resolve()
                if not dest.is_relative_to(source) or not (member.isfile() or member.isdir()):
                    raise ValueError('unsafe archive member')
            archive.extractall(source)
        args.fixtures = source / 'r2r_bugreport'
    else:
        args.fixtures = args.fixtures.resolve()
    # Evidence must identify the runtime's source, not whichever branch happens
    # to be checked out in an unrelated sibling directory.
    source_root = args.source_root
    if source_root is None and (args.runtime.parent / 'r2r_core').is_dir():
        source_root = args.runtime.parent
    packaged_version = {}
    if (args.runtime / 'VERSION').is_file():
        for line in (args.runtime / 'VERSION').read_text().splitlines():
            if '=' in line:
                key, value = line.split('=', 1)
                packaged_version[key] = value
    source_info = {}
    if source_root is not None:
        source_root = source_root.resolve()
        source_info['source_root'] = str(source_root)
        def source_git(*cmd):
            return subprocess.check_output(['git', '-C', str(source_root), *cmd], text=True).strip()
        source_info['source_revision'] = source_git('rev-parse', 'HEAD')
        source_info['source_branch'] = source_git('branch', '--show-current')
        source_info['source_dirty'] = bool(source_git('status', '--porcelain'))
    elif packaged_version:
        source_info.update({key: value for key, value in packaged_version.items() if key.startswith('source_')})
    save(args.output / 'environment.json', {'runtime': str(args.runtime), 'archive_sha256':
         hashlib.sha256(args.archive.read_bytes()).hexdigest() if args.archive else None, 'hostname': socket.gethostname(),
         'local_ip': args.local_ip, 'remote_host': args.remote_host, 'remote_runtime': args.remote_runtime,
         'python_home': args.python_home, 'package_version': packaged_version,
         'binary_sha256': {str(f): hashlib.sha256(f.read_bytes()).hexdigest()
             for f in [args.runtime / 'bin/r2r_daemon', args.runtime / 'lib/libr2r_core.so', args.runtime / 'bin/r2r_worker']},
         **source_info})
    results = {}
    for case in args.cases:
        try:
            results[case] = investigate(args, case)
        except Exception as exc:
            results[case] = {'exception': repr(exc)}
            print(case, repr(exc), flush=True)
        save(args.output / 'summary.json', results)
    if args.assert_fixed and any('exception' in r for r in results.values()):
        raise SystemExit(1)


if __name__ == '__main__':
    main()
