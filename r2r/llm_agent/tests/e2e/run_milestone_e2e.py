#!/usr/bin/env python3
"""Stream-only optional milestone E2E. Real daemon/Workers, deterministic VLM stub.

All test state and process groups are isolated; existing report folders are refused.
No real camera, VLA model, VLM model, or training is exercised.
"""
import argparse
import asyncio
import base64
import copy
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'llm_agent'))
from daemon_client import DaemonClient

GLOBAL_CONFIG = False
LOCK_FLOWS = False


def port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0)); return s.getsockname()[1]


def write(path, obj):
    if path.suffix in ('.yaml', '.yml'):
        import yaml
        text = yaml.safe_dump(obj, allow_unicode=True, sort_keys=False, default_flow_style=False)
    else:
        text = json.dumps(obj, indent=2)
    path.write_text(text, encoding='utf-8')


def rows(path):
    return [json.loads(x) for x in path.read_text().splitlines()] if path.exists() else []


class ModelHandler(BaseHTTPRequestHandler):
    requests = []
    mode = 'PASS'
    expected_api_key = ''
    def log_message(self, *args): pass
    def do_POST(self):
        mode = self.mode
        expected = 'Bearer ' + self.expected_api_key if self.expected_api_key else None
        if self.headers.get('Authorization') != expected:
            self.send_response(401); self.end_headers(); return
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        facts = json.loads(request['messages'][1]['content'][0]['text'])
        image = request['messages'][1]['content'][1]['image_url']['url']
        assert base64.b64decode(image.split(',', 1)[1]).startswith(b'\x89PNG')
        type(self).requests.append({'received_ms': time.time_ns() // 1_000_000, 'facts': facts, 'mode': mode, 'auth_verified': True})
        time.sleep(1.2 if mode in ('SLOW', 'CANCEL') else .5)  # Concrete window in which a second consumer must keep reading.
        if mode == 'ERROR':
            self.send_response(503); self.end_headers(); return
        checks = [{'id': c['id'], 'verdict': 'PASS' if mode in ('SLOW','CANCEL') else mode, 'confidence': .99,
                   'reason': 'deterministic test substitute', 'evidence_refs': ['image']} for c in facts['criteria']]
        response = {'choices': [{'finish_reason': 'tool_calls', 'message': {'tool_calls': [
            {'type': 'function', 'function': {'name': 'report_milestone', 'arguments': json.dumps({'criteria': checks})}}]}}]}
        raw = json.dumps(response).encode()
        self.send_response(200); self.send_header('Content-Type', 'application/json'); self.end_headers()
        try: self.wfile.write(raw)
        except BrokenPipeError: pass


def make_plan(case, folder):
    milestone = {'enabled': True, 'inputs': {'image': 'front_video'},
                 'observation': {'selection': 'first_after_action', 'settle_ms': 100, 'timeout_ms': 1500, 'max_age_ms': 1000},
                 'evaluator': {'profile': 'test', 'timeout_ms': 2000},
                 'criteria': [{'id': 'grasped', 'description': 'Green marker visible'}],
                 'on_fail': 'fail', 'on_uncertain': 'fail', 'on_error': 'fail'}
    if GLOBAL_CONFIG: milestone['evaluator'].pop('profile')
    if case == 'continue': milestone['on_fail'] = 'continue'
    if case == 'error_continue': milestone['on_error'] = 'continue'
    if case == 'model_timeout': milestone['evaluator']['timeout_ms'] = 200
    if case == 'disabled': milestone = {'enabled': False}
    return {'id': case, 'type': 'graph', 'steps': [
        {'step_id': 'camera', 'action': 'R2R.Test.CameraStream', 'background': True,
         'outputs': {'frames': 'front_video'}, 'params': {'evidence_dir': str(folder), 'fault': 'stale' if case == 'stale' else 'none'}},
        {'step_id': 'grasp', 'action': 'R2R.Test.StreamAction', 'waits': {'start': 'camera'},
         'inputs': {'image': 'front_video'}, 'params': {'evidence_dir': str(folder), 'label': 'action', 'duration_ms': 700, 'fail': case == 'action_fail'},
         'milestone': milestone},
        # An independent stream consumer remains active while the gate calls VLM.
        {'step_id': 'observer', 'action': 'R2R.Test.StreamAction', 'waits': {'start': 'camera'},
         'inputs': {'image': 'front_video'}, 'params': {'evidence_dir': str(folder), 'label': 'observer', 'duration_ms': 3300}},
        {'step_id': 'next', 'action': 'R2R.Test.StreamAction', 'waits': {'start': 'grasp'},
         'params': {'evidence_dir': str(folder), 'label': 'next'}}]}


async def wait_until(fn, timeout=40, label='condition'):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = await fn()
        if value: return value
        await asyncio.sleep(.1)
    raise RuntimeError('timeout waiting for ' + label)


async def exercise(client, report, daemon_pid):
    catalog = await client.list_primitives(warm=True)
    write(report / 'catalog.json', catalog)
    results = []
    # Static task path as well as inject_plan must lower identically.
    for case, mode, status in [('pass','PASS','COMPLETED'), ('fail','FAIL','FAILED'),
                               ('uncertain','UNCERTAIN','FAILED'), ('continue','FAIL','COMPLETED'),
                               ('error','ERROR','FAILED'), ('model_timeout','SLOW','FAILED'), ('error_continue','ERROR','COMPLETED'),
                               ('stale','PASS','FAILED'), ('disabled','PASS','COMPLETED'),
                               ('action_fail','PASS','FAILED')]:
        folder = report / case; folder.mkdir()
        plan = make_plan(case, folder)
        validation = await client.validate_plan(plan)
        write(folder / 'validation.json', validation)
        assert validation['valid'], validation
        write(folder / 'plan.json', plan)
        ModelHandler.mode = mode
        requests_before = len(ModelHandler.requests)
        artifacts_before = set((report / 'artifacts').glob('*/evaluation.json'))
        if LOCK_FLOWS:
            from flow_assets import make_lock, prepare_plan, verify_lock
            locked=make_lock(plan,'finite-milestone-flow',catalog['primitives'])
            plan=prepare_plan(locked,'ms-'+case)
            write(folder/'flow-lock.json',locked)
            validation=await client.validate_plan(plan)
            assert validation['valid'],validation
            await client.inject_plan(plan)
        elif case == 'pass': await client.call('execute_task', {'task_name': 'pass'})
        else:
            plan['metadata'] = {'context_id': 'ms-' + case, 'description': 'milestone stream ' + case}
            await client.inject_plan(plan)
        async def done():
            sessions = (await client.list_sessions(limit=100))['sessions']
            for session in sessions:
                if (case == 'pass' and session.get('task_name') == 'pass') or session.get('context_id') == 'ms-' + case:
                    result = await client.session_report(session['session_id'], include_events=True)
                    if result['summary']['status'] in ('COMPLETED','FAILED','CANCELLED'): return result
        result = await wait_until(done, label='session ' + case)
        write(folder / 'session.json', result)
        assert result['summary']['status'] == status, result
        if LOCK_FLOWS:
            assert result['summary']['flow_ref']==verify_lock(locked),result
            assert result['summary']['execution_bindings'],result
        await asyncio.sleep(.4)
        actions = rows(folder / 'action.jsonl'); next_rows = rows(folder / 'next.jsonl')
        assert len(actions) == 1 and actions[0]['frames'], actions
        assert actions[0]['pid'] not in (daemon_pid, os.getpid())
        assert len(next_rows) == (1 if status == 'COMPLETED' else 0), next_rows
        artifacts = set((report / 'artifacts').glob('*/evaluation.json')) - artifacts_before
        expected_eval = case not in ('disabled','action_fail')
        assert len(artifacts) == int(expected_eval), artifacts
        if expected_eval:
            evaluation = json.loads(next(iter(artifacts)).read_text())
            write(folder / 'evaluation.json', evaluation)
            assert evaluation['transport'] == 'stream' and evaluation['pid'] != daemon_pid
            assert evaluation['released'] == (status == 'COMPLETED')
            # Real success-path result propagation, not a synthetic report fixture.
            recorded=[e.get('result',{}).get('milestone') for e in result['events']
                      if e.get('step_id')=='grasp' and isinstance(e.get('result'),dict)]
            assert any(r and r.get('evaluation_id')==evaluation['evaluation_id'] for r in recorded),result
            from episodes import finite_episode,attach_evidence
            episode=attach_evidence(finite_episode(result),report/'artifacts')[0]
            write(folder/'episode.json',episode)
            expected_verdict='ERROR' if evaluation['error_code'] else evaluation['verdict']
            assert episode['verification']['checks'][0]['verdict']==expected_verdict,episode
            assert episode['learning']['eligibility']=='diagnostic_only'
            assert episode['integrity']['event_chain']=='unknown'

            if case in ('stale','error','error_continue','model_timeout'):
                assert evaluation['verdict'] is None and evaluation['error_code']
            else:
                assert evaluation['verdict'] == mode and evaluation['error_code'] is None
                frame = evaluation['observation']
                assert frame['captured_at_unix_ms'] >= evaluation['not_before_unix_ms'] > actions[0]['finished_ms']
                assert any(x['stream_epoch'] == frame['stream_epoch'] and x['frame_id'] == frame['frame_id'] for x in rows(folder / 'camera-frames.jsonl'))
            if next_rows:
                assert next_rows[0]['started_ms'] >= evaluation['finished_at_unix_ms']
        assert len(ModelHandler.requests) - requests_before == (0 if case in ('stale','disabled','action_fail') else 1)
        if case == 'model_timeout': await asyncio.sleep(1.3)
        if case == 'pass':
            observers = rows(folder / 'observer.jsonl'); assert len(observers) == 1
            observed = {f['frame_id'] for f in observers[0]['frames']}
            assert evaluation['observation']['frame_id'] in observed  # Same actual frame received by two consumers.
            assert any(f['captured_at_unix_ms'] > ModelHandler.requests[-1]['received_ms'] + 200 for f in observers[0]['frames'])
        results.append({'case': case, 'status': status, 'worker_pid': actions[0]['pid']})
        write(report / 'cases.json', results)
    # Dedicated isolated daemon: explicit user cancellation during an in-flight
    # model call must not release next even when the late response says PASS.
    folder = report / 'cancel'; folder.mkdir()
    plan = make_plan('cancel', folder)
    plan['metadata'] = {'context_id':'ms-cancel'}
    ModelHandler.mode = 'CANCEL'; before = len(ModelHandler.requests)
    if LOCK_FLOWS:
        locked=make_lock(plan,'finite-milestone-flow',catalog['primitives'])
        plan=prepare_plan(locked,'ms-cancel')
        write(folder/'flow-lock.json',locked)
    await client.inject_plan(plan)
    async def requested(): return len(ModelHandler.requests) > before
    await wait_until(requested, label='cancel model request')
    await client.cancel()  # Test action only, never used by milestone policy.
    await asyncio.sleep(2)
    sessions = (await client.list_sessions(limit=100))['sessions']
    session = next(s for s in sessions if s.get('context_id') == 'ms-cancel')
    result = await client.session_report(session['session_id'], include_events=True)
    write(folder / 'session.json', result)
    assert result['summary']['status'] == 'CANCELLED', result
    if LOCK_FLOWS:assert result['summary']['flow_ref']==verify_lock(locked)
    assert not rows(folder / 'next.jsonl')
    results.append({'case':'cancel','status':'CANCELLED'})
    write(report / 'cases.json', results)
    # Invalid optional-field plans must fail validation, before any scheduling.
    base = make_plan('invalid', report / 'invalid')
    for label, mutate in [
        ('missing-stream', lambda p: p['steps'][0].pop('outputs')),
        ('unknown-policy', lambda p: p['steps'][1]['milestone'].update(on_fail='replan')),
        ('cycle', lambda p: p['steps'][1].update(waits={'start':'next'})),
        ('unsupported-output', lambda p: p['steps'][1].update(outputs={'result':'unsafe'}))]:
        plan = copy.deepcopy(base); mutate(plan)
        result = await client.validate_plan(plan); write(report / (label + '-validation.json'), result)
        assert not result['valid'], result
    write(report / 'model-requests.json', ModelHandler.requests)
    return results


async def main(args):
    global GLOBAL_CONFIG
    GLOBAL_CONFIG = args.global_config
    report = args.report_dir.resolve(); report.mkdir(parents=True, exist_ok=False)
    build = args.build_dir.resolve(); ws, zenoh, model_port = port(), port(), port()
    unique = uuid.uuid4().hex[:10]; sock = '/tmp/r2r-ms-' + unique + '.sock'
    primitive_dir = report / 'primitives'; primitive_dir.mkdir()
    ids = ['R2R.Test.CameraStream','R2R.Test.StreamAction','R2R.VLM.Milestone']
    for name in ('R2R_Test_CameraStream.py','R2R_Test_StreamAction.py','R2R_VLM_Milestone.py'):
        (primitive_dir / name).symlink_to(ROOT / 'primitives/python' / name)
    manifest = {'uuid': 'ms_' + unique, 'morphology': {'type':'TestNode'}, 'capabilities': [
        {'id': name, 'implementations': [{'name':'python','profiles':[{'name':'default','quality':1.,'costs':{'latency':.01,'energy':.01}}]}]} for name in ids]}
    write(report / 'manifest.yaml', manifest)
    write(report / 'tasks.yaml', {'tasks':[make_plan('pass',report/'pass')]})
    write(report / 'profiles.json', {'test': {'base_url':f'http://127.0.0.1:{model_port}/v1','model':'simulated-vlm','artifact_dir':str(report/'artifacts')}})
    node = {'node':{'manifest_path':'manifest.yaml'}, 'network':{'interface_ip':'127.0.0.1','zenoh':{'mode':'peer','listen_port':zenoh,'connect':[]},'visualization':{'port':ws}},
            'daemon':{'socket_path':sock},'tasks':{'config_path':'tasks.yaml','journal_dir':'journal'},
            'extensions':{'python_primitive_dir':str(primitive_dir)},'security':{'local_auth':True,'cluster_secret':unique},'time_sync':{'enabled':False}}
    write(report / 'node.yaml', node)
    env = os.environ.copy()
    for key in ('R2R_MILESTONE_CONFIG', 'R2R_VLM_PROFILES_FILE', 'R2R_VLM_BASE_URL',
                'R2R_VLM_MODEL', 'R2R_VLM_API_KEY', 'R2R_VLM_ARTIFACT_DIR'):
        env.pop(key, None)
    env.update(R2R_STATE_FILE=str(report/'state.json'), XDG_STATE_HOME=str(report/'xdg-state'), XDG_CONFIG_HOME=str(report/'xdg-config'),
               R2R_VLM_PROFILES_FILE=str(report/'profiles.json'), R2R_WORKER_BIN=str(build/'bin/r2r_worker'),
               R2R_PROCESS_POOL_SIZE='4', R2R_MULTIPROCESS='1', PYTHONNOUSERSITE='1', PYTHONHOME=str(args.python_home),
               PYTHONPATH=str(ROOT/'r2r_core/python_runtime')+':'+str(build/'lib'), LD_LIBRARY_PATH=str(build/'lib')+':'+str(args.python_libdir))
    if GLOBAL_CONFIG:
        env.pop('R2R_VLM_PROFILES_FILE', None)
        global_path = report / 'xdg-config/r2r/milestone.json'
        global_path.parent.mkdir(parents=True, exist_ok=True)
        ModelHandler.expected_api_key = 'milestone-e2e-test-key-' + unique
        write(global_path, {'base_url': f'http://127.0.0.1:{model_port}/v1', 'model': 'simulated-vlm',
                            'api_key': ModelHandler.expected_api_key, 'artifact_dir': str(report/'artifacts')})
        global_path.chmod(0o600)
    else:
        ModelHandler.expected_api_key = ''
    server = None; proc = None
    summary = {'status':'FAILED','runtime':'real daemon/Workers','camera_vla_vlm':'deterministic substitutes'}
    try:
        server = ThreadingHTTPServer(('127.0.0.1', model_port), ModelHandler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        with (report/'daemon.log').open('w') as log:
            proc = subprocess.Popen([str(build/'bin/r2r_daemon'),str(report/'node.yaml')],cwd=report,env=env,stdout=log,stderr=subprocess.STDOUT,start_new_session=True)
            async def ready():
                if proc.poll() is not None: raise RuntimeError('daemon exited')
                try:
                    async with DaemonClient(f'ws://127.0.0.1:{ws}',timeout=1) as c: await c.list_nodes()
                    return True
                except (OSError,TimeoutError): return False
            await wait_until(ready,label='daemon readiness')
            tag = sock.translate(str.maketrans({'/':'_','@':'_',':':'_','.':'_'}))
            token = (report/'xdg-config/r2r'/('token_'+tag)).read_text().strip()
            async with DaemonClient(f'ws://127.0.0.1:{ws}',token=token,timeout=30) as c:
                summary['cases'] = await exercise(c, report, proc.pid)
            if GLOBAL_CONFIG:
                for path in [report/'daemon.log', report/'model-requests.json',
                             *list((report/'artifacts').rglob('*.json')), *list((report/'journal').rglob('*.jsonl'))]:
                    assert ModelHandler.expected_api_key not in path.read_text(), 'credential leaked to evidence'
                summary['global_config'] = 'default XDG file, task profile omitted, Authorization verified, secret absent from evidence'
            summary['status'] = 'PASSED'
    except Exception as e:
        summary['error'] = repr(e); raise
    finally:
        if proc:
            try: os.killpg(proc.pid,signal.SIGTERM)
            except ProcessLookupError: pass
            try: proc.wait(10)
            except subprocess.TimeoutExpired: summary['cleanup_forced'] = True
            try: os.killpg(proc.pid,signal.SIGKILL)
            except ProcessLookupError: pass
            proc.wait()
        if server: server.shutdown(); server.server_close()
        Path(sock).unlink(missing_ok=True)
        write(report/'summary.json',summary); print(json.dumps(summary,indent=2))

if __name__ == '__main__':
    p = argparse.ArgumentParser()
    p.add_argument('--build-dir',type=Path,default=ROOT/'build-e2e')
    p.add_argument('--global-config', action='store_true', help='Exercise default XDG global config, no task profile, with authenticated HTTP')
    p.add_argument('--report-dir',type=Path,required=True)
    p.add_argument('--python-home',default='/usr')
    p.add_argument('--python-libdir',default='/usr/lib/x86_64-linux-gnu')
    p.add_argument('--lock-flows',action='store_true',help='verify content locks through finite Milestone lowering')
    args=p.parse_args();LOCK_FLOWS=args.lock_flows
    asyncio.run(main(args))
