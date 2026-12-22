#!/usr/bin/env python3
"""Candidate HTTP -> real isolated daemon/Worker; simulated actions/camera/VLM."""
import argparse
import asyncio
import json
import os
import sys
import threading
import urllib.request
import urllib.error
from http.server import ThreadingHTTPServer
from pathlib import Path
import yaml

import run_fulfillment as base
import run_resident_operations as lifecycle
from run_milestone_e2e import write
from flow_assets import make_lock, prepare_plan
sys.path.insert(0, str(base.ROOT / 'studio'))
from runtime_bridge import Bridge, handler_for
from candidates import Candidates


async def exercise(client, report, goal_port, token):
    secret = 'candidate-isolated-fixture-credential'
    bridge = Bridge(client._url, client._token, secret, evidence_root=report/'artifacts')
    target = Bridge(client._url, client._token, secret, evidence_root=report/'artifacts')
    bridge.candidates = Candidates(report/'candidates.sqlite', bridge, {
        'fixture': {'label': 'Isolated daemon / simulated robot', 'kind': 'simulation', 'identity': 'isolated-fixture-v1', 'bridge': target}})
    server = ThreadingHTTPServer(('127.0.0.1', 0), handler_for(bridge))
    bridge.host = f'127.0.0.1:{server.server_port}'; bridge.origin = 'http://' + bridge.host
    thread = threading.Thread(target=server.serve_forever, daemon=True); thread.start()
    cases = []

    async def http(command, params=None):
        def fetch():
            request = urllib.request.Request(bridge.origin+'/api/runtime',
                data=json.dumps({'command': command, 'params': params or {}}).encode(),
                headers={'Content-Type': 'application/json', 'Origin': bridge.origin, 'Authorization': 'Bearer '+secret})
            with urllib.request.urlopen(request, timeout=25) as response:
                return json.load(response)['data']
        return await asyncio.to_thread(fetch)

    async def poll(command, params, predicate, timeout=30):
        deadline = asyncio.get_running_loop().time() + timeout
        while asyncio.get_running_loop().time() < deadline:
            try:
                value = await http(command, params)
                if predicate(value): return value
            except urllib.error.HTTPError as exc:
                if exc.code != 502: raise
                value = {'pending': 'runtime initializing'}
            await asyncio.sleep(.2)
        raise AssertionError(f'{command} timed out: {value}')

    try:
        plan = yaml.safe_load((base.ROOT/'config/resident-operations/simple-tasks.yaml').read_text())['tasks'][0]
        for step in plan['steps']:
            if 'evidence_dir' in step.get('params', {}): step['params']['evidence_dir'] = str(report/'actions')
        catalog = (await client.list_primitives(warm=True))['primitives']
        lock = make_lock(plan, 'candidate-demo', catalog); prepared = prepare_plan(lock)
        sid = (await http('start', {'plan': json.dumps(prepared), 'context_id': 'candidate_source_start'}))['session_id']
        await poll('status', {'session_id': sid}, lambda s: s.get('ready') and not s.get('busy'))
        for rid in ('source_one', 'source_two'):
            assert (await http('submit', {'session_id': sid, 'request_id': rid, 'payload': {'target': 'bottle', 'force_verdict': 'PASS'}}))['accepted']
            result = await poll('result', {'session_id': sid, 'request_id': rid}, lambda r: r.get('status') in ('COMPLETED', 'FAILED'))
            assert result['status'] == 'COMPLETED', result
        detail = await http('candidate_create', {'plan_text': json.dumps(prepared), 'session_id': sid, 'request_ids': ['source_one', 'source_two']})
        cid = detail['candidate']['id']; old = detail['versions'][0]
        assert len(detail['candidate']['origins']) == 2
        assert all(o['checks'][0]['evidence'] == 'available' for o in detail['candidate']['origins'])
        assert detail['attempts'] == []
        cases.append({'case': 'create-from-two-real-request-reports', 'status': 'PASSED'})
        edited = yaml.safe_load(old['plan_text']); edited['operations']['operation_timeout_ms'] += 1000
        detail = await http('candidate_save', {'candidate_id': cid, 'parent_version': old['id'], 'plan_text': yaml.safe_dump(edited)})
        version = detail['versions'][-1]
        assert detail['versions'][0] == old and version['lock']['revision'] != lock['revision']
        assert 'operation_timeout_ms' in version['diff_base']
        cases.append({'case': 'immutable-new-revision-and-diff', 'status': 'PASSED'})
        # Release fixtures only. This is the isolated harness, not a Bridge cancel endpoint.
        await client.cancel()
        args = {'candidate_id': cid, 'version_id': version['id'], 'environment_id': 'fixture'}
        detail = await http('candidate_check', args)
        assert detail['attempts'][-1]['status'] == 'PASSED', detail
        assert not any(a['kind'] == 'runtime' for a in detail['attempts'])
        cases.append({'case': 'real-daemon-static-check-not-a-runtime-pass', 'status': 'PASSED'})
        for verdict in ('PASS', 'FAIL'):
            detail = await http('candidate_run', dict(args, confirmed=True))
            attempt = detail['attempts'][-1]; aid = attempt['id']
            assert attempt['status'] == 'RUNNING', attempt
            detail = await poll('candidate_refresh', {'attempt_id': aid}, lambda d: d['attempts'][-1].get('phase') == 'READY')
            assert not detail['attempts'][-1]['submitted']
            await http('candidate_submit', {'attempt_id': aid, 'payload': {'target': 'bottle', 'force_verdict': verdict}, 'confirmed': True})
            detail = await poll('candidate_refresh', {'attempt_id': aid}, lambda d: d['attempts'][-1]['status'] in ('PASSED', 'FAILED'))
            attempt = detail['attempts'][-1]
            assert attempt['status'] == ('PASSED' if verdict == 'PASS' else 'FAILED'), attempt
            assert attempt['evidence']['flow_ref']['revision'] == version['lock']['revision']
            assert attempt['evidence']['checks'][0]['evidence'] == 'available', attempt
            assert attempt['evidence']['identity']['request_id'] == attempt['request_id']
            write(report/f'candidate-report-{verdict.lower()}.json', detail)
            cases.append({'case': f'candidate-explicit-ready-submit-milestone-{verdict.lower()}', 'status': 'PASSED', 'request_id': attempt['request_id']})
            await client.cancel()
        reloaded = Candidates(report/'candidates.sqlite', bridge, bridge.candidates.environments)
        assert reloaded.detail(cid) == detail
        cases.append({'case': 'persistent-reports-survive-store-reopen', 'status': 'PASSED'})
        env = dict(os.environ, STUDIO_SMOKE_ORIGIN=bridge.origin, STUDIO_SMOKE_TOKEN=secret,
                   STUDIO_SMOKE_OUTPUT=str(report/'browser'))
        process = await asyncio.create_subprocess_exec('node', str(base.ROOT/'studio/scripts/candidate_browser_smoke.mjs'),
            env=env, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT)
        try:
            output, _ = await asyncio.wait_for(process.communicate(), 90)
        except asyncio.TimeoutError:
            process.kill(); await process.wait(); raise
        (report/'browser.log').write_bytes(output)
        assert process.returncode == 0, output.decode()
        cases.append({'case': 'real-browser-version-diff-reports-download-no-dispatch', 'status': 'PASSED'})
        return cases
    finally:
        await asyncio.to_thread(server.shutdown); server.server_close(); thread.join()
        await client.cancel()


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--build-dir', type=Path, default=base.ROOT/'build-e2e')
    parser.add_argument('--report-dir', type=Path, required=True)
    args = parser.parse_args()
    args.manifest_file = base.ROOT/'config/resident-operations/manifest.yaml'
    args.task_file = base.ROOT/'config/resident-operations/simple-tasks.yaml'
    base.Evaluator = lifecycle.Model; base.exercise = exercise
    asyncio.run(base.main(args))
