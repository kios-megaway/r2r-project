#!/usr/bin/env python3
"""Real HTTP Bridge -> daemon/Worker execution; robot/model fixtures only."""
import argparse
import asyncio
import base64
import hashlib
import json
import os
import sys
import threading
import urllib.request
import urllib.error
from pathlib import Path
from http.server import ThreadingHTTPServer
import yaml

import run_fulfillment as base
import run_resident_operations as lifecycle
from run_milestone_e2e import write, rows
from flow_assets import make_lock, prepare_plan, verify_lock

sys.path.insert(0, str(base.ROOT / 'studio'))
from runtime_bridge import Bridge, handler_for


async def exercise(client, report, goal_port, token):
    secret = 'studio-test-only-' + report.name + '-credential'
    bridge = Bridge(client._url, client._token, secret, evidence_root=report/'artifacts')
    server = ThreadingHTTPServer(('127.0.0.1', 0), handler_for(bridge))
    bridge.host = f'127.0.0.1:{server.server_port}'
    bridge.origin = 'http://' + bridge.host
    thread = threading.Thread(target=server.serve_forever, daemon=True); thread.start()
    cases = []

    async def http(command, params=None, auth=secret, origin=None):
        def fetch():
            request = urllib.request.Request(bridge.origin+'/api/runtime',
                data=json.dumps({'command': command, 'params': params or {}}).encode(),
                headers={'Content-Type': 'application/json', 'Origin': origin or bridge.origin,
                         'Authorization': 'Bearer '+auth})
            with urllib.request.urlopen(request, timeout=25) as response:
                return json.load(response)['data']
        return await asyncio.to_thread(fetch)

    async def poll(command, params, predicate, timeout=20):
        deadline = asyncio.get_running_loop().time()+timeout
        while asyncio.get_running_loop().time() < deadline:
            try:
                value = await http(command, params)
                if predicate(value): return value
            except urllib.error.HTTPError as exc:
                if exc.code != 502: raise
            await asyncio.sleep(.15)
        raise TimeoutError(command)

    try:
        assert (await http('connect'))['connected']
        for command, params, auth, origin, expected in [
            ('connect', {}, 'bad', None, 401), ('connect', {}, secret, 'http://evil.test', 403),
            ('cancel', {}, secret, None, 400), ('connect', {'__token':'injected'}, secret, None, 400),
            ('evidence', {'session_id':'s','request_id':'r','evaluation_id':'../file'}, secret, None, 400),
        ]:
            try: await http(command, params, auth, origin); raise AssertionError('invalid request admitted')
            except urllib.error.HTTPError as exc: assert exc.code == expected, (command, exc)
        cases.append({'case':'auth-origin-allowlist', 'status':'PASSED'})

        plan = yaml.safe_load((base.ROOT/'config/resident-operations/simple-tasks.yaml').read_text())['tasks'][0]
        for step in plan['steps']:
            if 'evidence_dir' in step.get('params', {}): step['params']['evidence_dir'] = str(report/'actions')
        catalog = (await client.list_primitives(warm=True))['primitives']
        lock = make_lock(plan, 'studio-demo', catalog); prepared = prepare_plan(lock)
        write(report/'flow-lock.json', lock)
        assert (await http('validate', {'plan':prepared}))['valid']
        assert (await http('validate', {'plan':json.dumps(prepared)}))['valid']
        start = await http('start', {'plan':json.dumps(prepared), 'context_id':'studio-saved-start'})
        sid = start['session_id']
        sessions = await http('sessions')
        assert any(s['session_id']==sid and s['context_id']=='studio-saved-start' for s in sessions['sessions'])
        await poll('status', {'session_id':sid}, lambda s: s.get('ready') and not s.get('busy'))
        cases.append({'case':'locked-start-ready-context', 'status':'PASSED', 'session_id':sid})

        for rid in ('studio-order-1','studio-order-2'):
            payload = {'target':'bottle','force_verdict':'PASS'}
            admitted = await http('submit', {'session_id':sid,'request_id':rid,'payload':payload})
            assert admitted['accepted'], admitted
            # Explicit same-ID replay proves ingress deduplication, not a browser retry.
            assert (await http('submit', {'session_id':sid,'request_id':rid,'payload':payload}))['accepted']
            result = await poll('result', {'session_id':sid,'request_id':rid}, lambda r: r.get('status') in ('COMPLETED','FAILED'))
            assert result['status']=='COMPLETED', result
        business = await http('report', {'session_id':sid})
        assert business['summary']['status']=='RUNNING'
        assert business['summary']['flow_ref']==verify_lock(lock)
        assert len(business['episodes'])==2
        actions = [e for e in rows(report/'actions/pick.jsonl') if e['event']=='operation']
        assert len(actions)==2 and len({e['pid'] for e in actions})==1
        assert len([e for e in rows(report/'actions/pick.jsonl') if e['event']=='load_completed'])==1
        write(report/'studio-business.json',business)
        cases.append({'case':'two-requests-resource-reuse', 'status':'PASSED', 'session_id':sid})

        ep = business['episodes'][0]; check=ep['verification']['checks'][0]
        assert check['evidence']=='available', check
        identity = {'session_id':sid,'request_id':ep['identity']['request_id'],'evaluation_id':check['evaluation_id']}
        image = await http('evidence',identity)
        assert hashlib.sha256(base64.b64decode(image['image_base64'])).hexdigest()==image['evidence_ref']['image_sha256']
        assert image['verdict']=='PASS'
        (report/'review-image.png').write_bytes(base64.b64decode(image['image_base64']))
        write(report/'evidence-projection.json',{k:v for k,v in image.items() if k!='image_base64'})
        for changes in ({'request_id':'different-order'}, {'evaluation_id':'missing'}):
            try: await http('evidence',dict(identity,**changes));raise AssertionError('unbound evidence returned')
            except urllib.error.HTTPError as exc: assert exc.code==400
        artifact = report/'artifacts'/check['evaluation_id']/'image.png'
        if not artifact.exists(): artifact=artifact.with_suffix('.jpg')
        original=artifact.read_bytes()
        try:
            artifact.write_bytes(b'corrupt')
            try: await http('evidence',identity);raise AssertionError('corrupted evidence returned')
            except urllib.error.HTTPError as exc: assert exc.code==400
        finally: artifact.write_bytes(original)
        cases.append({'case':'bound-evidence-digest-mismatch-rejected','status':'PASSED'})

        browser_dir = report/'browser'
        env = dict(os.environ, STUDIO_SMOKE_ORIGIN=bridge.origin, STUDIO_SMOKE_TOKEN=secret,
                   STUDIO_SMOKE_SESSION=sid, STUDIO_SMOKE_OUTPUT=str(browser_dir))
        process = await asyncio.create_subprocess_exec('node', str(base.ROOT/'studio/scripts/runtime_browser_smoke.mjs'),
            env=env, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT)
        try:
            output, _ = await asyncio.wait_for(process.communicate(), 90)
        except asyncio.TimeoutError:
            process.kill(); await process.wait(); raise
        (report/'browser.log').write_bytes(output)
        assert process.returncode==0, output.decode()
        browser_summary=json.loads((browser_dir/'summary.json').read_text())
        assert browser_summary['status']=='PASSED'
        assert (await http('status', {'session_id':sid}))['ready']
        cases.append({'case':'real-browser-goal-and-evidence', 'status':'PASSED', 'request_id':browser_summary['request_id']})

        failure=await http('submit', {'session_id':sid,'request_id':'studio-failure','payload':{'target':'bottle','force_verdict':'FAIL'}})
        assert failure['accepted']
        result=await poll('result', {'session_id':sid,'request_id':'studio-failure'},lambda r:r.get('status')=='FAILED')
        state=await http('status',{'session_id':sid});assert state['state']=='RECOVERY_REQUIRED'
        rejected=await http('submit',{'session_id':sid,'request_id':'no-retry','payload':{}})
        assert not rejected['accepted']
        cases.append({'case':'milestone-failure-no-recovery','status':'PASSED'})
        return cases
    finally:
        await asyncio.to_thread(server.shutdown);server.server_close();thread.join()
        await client.cancel()  # Isolated test daemon only, never exposed by Bridge.


if __name__ == '__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--build-dir',type=Path,default=base.ROOT/'build-e2e')
    parser.add_argument('--report-dir',type=Path,required=True)
    args=parser.parse_args()
    args.manifest_file=base.ROOT/'config/resident-operations/manifest.yaml'
    args.task_file=base.ROOT/'config/resident-operations/simple-tasks.yaml'
    base.Evaluator=lifecycle.Model; base.exercise=exercise
    asyncio.run(base.main(args))
