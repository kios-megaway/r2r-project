#!/usr/bin/env python3
"""Content-locked resident execution against real daemon, with simulated actions.

Reuses lifecycle scenarios, records current capability snapshot, verifies rejection
before dispatch, then asserts Flow lineage on session, step events and episodes.
"""
import argparse
import asyncio
import copy
import json
import websockets
from pathlib import Path

import run_fulfillment as base
import run_resident_operations as lifecycle
from run_milestone_e2e import write
from daemon_client import DaemonError
from flow_assets import make_lock, prepare_plan, verify_lock, digest
from episodes import from_session_report, attach_evidence


class LockedClient:
    def __init__(self, client, report, catalog):
        self.client = client
        self.report = report
        self.catalog = catalog
        self.locks = {}
        self.negative_checked = False

    def __getattr__(self, name):
        return getattr(self.client, name)

    def prepare(self, plan):
        context = plan.get('metadata', {}).get('context_id', 'flow_run')
        lock = make_lock(plan, 'resident-flow', self.catalog)
        self.locks[context] = lock
        return prepare_plan(lock, context)

    async def validate_plan(self, plan):
        # Preserve legacy negative-test error contracts; version only valid plans.
        result = await self.client.validate_plan(plan)
        if not result['valid']:
            return result
        prepared = self.prepare(plan)
        return await self.client.validate_plan(prepared)

    async def inject_plan(self, plan):
        prepared = self.prepare(plan)
        context = prepared['metadata']['context_id']
        write(self.report / (context + '-lock.json'), self.locks[context])
        write(self.report / (context + '-locked-plan.json'), prepared)
        if not self.negative_checked:
            payload=json.dumps({'command':'validate_plan', 'request_id':'fragmented-flow',
                'params':{'plan':prepared,'__token':self.client._token}})
            assert len(payload)>4096
            async with websockets.connect(self.client._url, subprotocols=['r2r-protocol']) as socket:
                await socket.send([payload[i:i+997] for i in range(0,len(payload),997)])
                response=json.loads(await asyncio.wait_for(socket.recv(),10))
                assert response['request_id']=='fragmented-flow' and response['data']['valid'],response
                # A small request following a fragmented one must start a fresh buffer.
                await socket.send(json.dumps({'command':'list_sessions','request_id':'next-message','params':{}}))
                response=json.loads(await asyncio.wait_for(socket.recv(),10))
                assert response['request_id']=='next-message',response
            closed=False
            try:
                async with websockets.connect(self.client._url, subprotocols=['r2r-protocol']) as socket:
                    await socket.send('x'*(4*1024*1024+1))
                    await asyncio.wait_for(socket.recv(),10)
            except websockets.exceptions.ConnectionClosed:
                closed=True
            assert closed,'oversized incomplete command was not closed'
            write(self.report/'websocket-framing.json',{'bytes':len(payload),'fragmented':True,'oversize_closed':True})
            before = {s['session_id'] for s in (await self.client.list_sessions(limit=100))['sessions']}
            results = []
            for name in ('changed_parameter', 'reference_only', 'changed_ref', 'changed_live_contract', 'unfrozen_default'):
                bad = copy.deepcopy(prepared)
                if name == 'changed_parameter':
                    bad['steps'][0]['params']['bad_override'] = True
                elif name == 'reference_only':
                    del bad['metadata']['flow_lock']
                elif name == 'changed_ref':
                    bad['metadata']['flow_ref']['revision'] = '0' * 64
                else:
                    lock = bad['metadata']['flow_lock']
                    if name == 'changed_live_contract':
                        action = next(iter(lock['capabilities']))
                        lock['capabilities'][action]['resident'] = not lock['capabilities'][action]['resident']
                    else:
                        changed = False
                        for step in lock['plan']['steps']:
                            args = lock['capabilities'][step['action']]['args']
                            for arg in args:
                                if 'default' in arg and arg['name'] in step.get('params', {}):
                                    del step['params'][arg['name']]
                                    changed = True; break
                            if changed: break
                        assert changed
                    lock['revision'] = digest({k: v for k, v in lock.items() if k != 'revision'})
                    bad['metadata']['flow_ref']['revision'] = lock['revision']
                bad['metadata']['context_id'] = 'rejected-' + name
                validation = await self.client.validate_plan(bad)
                assert not validation['valid'], (name, validation)
                assert validation['issues'][0]['code'] == 'invalid-flow-lock', validation
                try:
                    await self.client.inject_plan(bad)
                    raise AssertionError('tampered locked plan admitted')
                except DaemonError:
                    pass
                results.append({'case': name, 'validation': validation})
            after = {s['session_id'] for s in (await self.client.list_sessions(limit=100))['sessions']}
            assert before == after, 'rejected plans unexpectedly created execution sessions'
            write(self.report / 'negative-lock-validation.json', results)
            self.negative_checked = True
        return await self.client.inject_plan(prepared)


async def exercise(client, report, goal_port, token):
    catalog = (await client.list_primitives(warm=True))['primitives']
    proxy = LockedClient(client, report, catalog)
    lifecycle.MANUAL_ACTIONS = True
    lifecycle.RECORD_BUSINESS = True
    cases = await lifecycle.exercise(proxy, report, goal_port, token)
    assertions = []
    for case in cases:
        sid = case['session_id']
        session = await client.session_report(sid, include_events=True)
        context = 'resident-' + case['case']
        lock = proxy.locks[context]
        ref = verify_lock(lock)
        assert session['summary']['flow_ref'] == ref, session
        assert session['summary']['execution_bindings'],session
        compiled = next(e for e in session['events'] if e['status'] == 'COMPILATION_COMPLETED')
        assert compiled['flow_ref'] == ref
        assert all(a['binding_stage'] == 'planned_assignment' and a['source_digest'] is None
                   and a['model_revision'] is None for a in compiled['result'])
        actual = [e for e in session['events'] if e['status'] == 'RUNNING' and e.get('execution_binding')]
        assert actual and all(e['flow_ref'] == ref for e in actual), session
        assert all(e['execution_binding']['node_uid'] == e['node_uid'] and
                   e['execution_binding']['source_digest'] is None for e in actual)
        if case['case'].startswith('bridge_'):
            business = await client.business_report(sid, 'coordinator')
            episodes = attach_evidence(from_session_report(business), report / 'artifacts')
            assert all(e['flow_ref'] == ref and e['learning']['eligibility'] == 'diagnostic_only'
                       and e['execution']['bindings'] for e in episodes)
            write(report / case['case'] / 'flow-episodes.json', episodes)
        assertions.append({'case': case['case'], 'session_id': sid, 'flow_ref': ref,
                           'observed_dispatches': len(actual), 'passed': True})
        write(report / case['case'] / 'flow-session.json', session)
    write(report / 'flow-assertions.json', assertions)
    return cases


if __name__ == '__main__':
    p = argparse.ArgumentParser()
    p.add_argument('--build-dir', type=Path, default=base.ROOT / 'build-e2e')
    p.add_argument('--report-dir', type=Path, required=True)
    args = p.parse_args()
    args.operation_audit = True
    args.task_file = base.ROOT / 'config/resident-operations/manual-business-tasks.yaml'
    args.manifest_file = base.ROOT / 'config/resident-operations/manifest.yaml'
    base.Evaluator = lifecycle.Model
    base.exercise = exercise
    asyncio.run(base.main(args))
