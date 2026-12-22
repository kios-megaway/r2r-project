#!/usr/bin/env python3
"""Author tasks have no goal producer, control stream, channel or coordinator.

Real daemon/Worker/SDK/IPC/pubsub; camera, VLA and visual judgments are fixtures.
"""
import argparse
import asyncio
import copy
import json
import os
from pathlib import Path
import tempfile
from types import SimpleNamespace
import yaml

import run_fulfillment as base
import run_resident_operations as lifecycle
from run_milestone_e2e import write,rows,wait_until
from daemon_client import DaemonClient, DaemonError, GoalRejected
from episodes import from_session_report,attach_evidence
from flow_assets import make_lock, prepare_plan, verify_lock, digest

LOCK_FLOWS = False
REQUEST_AGENT = False


class GoalModel:
    """Tool-call fixture only; does not claim real language-model performance."""
    def __init__(self, payload):
        self.payload = payload
        self.calls = 0
        self.chat = SimpleNamespace(completions=SimpleNamespace(create=self.create))

    async def create(self, **kwargs):
        assert [t['function']['name'] for t in kwargs['tools']] == ['submit_goal']
        self.calls += 1
        call = SimpleNamespace(id='goal-call', function=SimpleNamespace(
            name='submit_goal', arguments=json.dumps({'payload': self.payload})))
        return SimpleNamespace(choices=[SimpleNamespace(message=SimpleNamespace(content=None, tool_calls=[call]))])


async def exercise(client,report,goal_port,token):
    template=yaml.safe_load((base.ROOT/'config/resident-operations/simple-tasks.yaml').read_text())['tasks'][0]
    cases=[]
    catalog = (await client.list_primitives(warm=True))['primitives'] if LOCK_FLOWS else None
    for case in ('named_success','visual_failure','action_failure','init_failure'):
        folder=report/case;folder.mkdir(exist_ok=True)
        plan=copy.deepcopy(template)
        for step in plan['steps']:
            if 'evidence_dir' in step.get('params',{}):step['params']['evidence_dir']=str(folder)
            if step['step_id']=='pick' and case=='init_failure':step['params']['init_fail']=True
        assert 'coordinator' not in [s['step_id'] for s in plan['steps']]
        assert all('channel' not in s.get('params',{}) for s in plan['steps'])
        if case=='named_success':
            async with DaemonClient(client._url,timeout=5) as unauthorized:
                for command,params in [('start_task',{'task_name':'simple_pick_pack'}),
                                       ('submit_goal',{'session_id':'fake','request_id':'r','payload':{}}),
                                       ('goal_status',{'session_id':'fake'})]:
                    try:await unauthorized.call(command,params);raise AssertionError('unauthorized goal command admitted')
                    except DaemonError as e:assert 'unauthorized' in str(e)
        ref = None
        if LOCK_FLOWS:
            lock = make_lock(plan, 'simple-pick-pack', catalog)
            ref = verify_lock(lock)
            prepared = prepare_plan(lock)
            assert 'name' not in prepared, 'regression needs a nameless author plan'
            write(folder/'flow-lock.json', lock)
            if case == 'named_success':
                before = (await client.list_sessions(limit=100))['sessions']
                for mutation in ('sequence', 'expansion', 'builtin'):
                    bad = copy.deepcopy(prepared)
                    if mutation == 'sequence': bad['operations']['steps'].reverse()
                    else:
                        bad_lock = bad['metadata']['flow_lock']
                        if mutation == 'expansion': bad_lock['expanded_digest'] = '0'*64
                        else: bad_lock['capabilities']['R2R.Core.TaskService']['resident'] = False
                        bad_lock['revision'] = digest({k:v for k,v in bad_lock.items() if k != 'revision'})
                        bad['metadata']['flow_ref']['revision'] = bad_lock['revision']
                    validation = await client.validate_plan(bad)
                    assert not validation['valid'] and validation['issues'][0]['code'] == 'invalid-flow-lock', validation
                    try: await client.start_task(plan=bad); raise AssertionError('bad lock admitted')
                    except DaemonError: pass
                assert before == (await client.list_sessions(limit=100))['sessions']
            task = await client.start_task(plan=prepared)
        elif case == 'named_success': task=await client.start_task('simple_pick_pack')
        else: task=await client.start_task(plan=plan)
        summary = (await client.session_report(task.session_id,False))['summary']
        assert summary['task_name']=='simple_pick_pack'
        if ref: assert summary['flow_ref'] == ref, summary
        if case=='init_failure':
            try:await task.wait_ready(timeout_s=10);raise AssertionError('init failure became READY')
            except GoalRejected:pass
            assert not [e for e in rows(folder/'pick.jsonl') if e['event']=='operation']
            cases.append({'case':case,'status':'PASSED','session_id':task.session_id})
            await client.cancel();await asyncio.sleep(.5)
            assert not Path('/tmp', 'r2r-goals-'+str(os.getuid()), task.session_id+'.sock').exists()
            continue
        await task.wait_ready(timeout_s=15)
        payload={'custom':{'order_items':['bottle']},'target':'bottle','force_verdict':'FAIL' if case=='visual_failure' else 'PASS',
                 'fail_action':case=='action_failure'}
        if REQUEST_AGENT:
            from request_agent import RequestAgentConfig, RequestAgentLoop
            model = GoalModel(payload)
            agent = RequestAgentLoop(RequestAgentConfig('goal-fixture', result_timeout_s=20), task, model,
                                     goal_instructions='Use target for the requested object.', expected_flow_ref=ref)
            run = await agent.run('Pick and pack a bottle', request_id='order-001')
            assert run.status == ('COMPLETED' if case=='named_success' else 'FAILED'), run.to_record()
            assert run.episode and run.episode['identity']['request_id'] == 'order-001', run.to_record()
            assert run.flow_ref == ref
            write(folder/'agent-request-001.json', run.to_record())
            result = run.result
        else:
            request=await task.submit_goal(payload,request_id='order-001')
            # Same ID/value accepted idempotently, no second action.
            await request.submit()
            result=await request.wait(timeout_s=20)
        assert result['status']==('COMPLETED' if case=='named_success' else 'FAILED'),result
        assert (await client.session_report(task.session_id,False))['summary']['status']=='RUNNING'
        if case=='named_success':
            async with DaemonClient(client._url,token=client._token,timeout=10) as reconnect:
                attached=reconnect.task(task.session_id)
                assert (await attached.result('order-001'))['status']=='COMPLETED'
                replay=await attached.submit_goal(payload,request_id='order-001')
                assert (await replay.wait())['status']=='COMPLETED'
                try:await attached.submit_goal({'changed':True},request_id='order-001');raise AssertionError('conflict accepted')
                except GoalRejected:pass
            if REQUEST_AGENT:
                second = await agent.run('Pick another bottle', request_id='order-002')
                assert second.status == 'COMPLETED', second.to_record()
                assert second.episode['identity']['request_id'] == 'order-002'
                # Read-only reattachment, even while the resident session keeps running.
                observed = await agent.observe(request_id='order-001')
                assert observed.status == 'COMPLETED' and model.calls == 2
                assert observed.episode['identity']['request_id'] == 'order-001'
                write(folder/'agent-request-002.json', second.to_record())
                write(folder/'agent-observed-001.json', observed.to_record())
            else:
                next_request=await task.submit_goal(payload,request_id='order-002')
                try:await task.submit_goal(payload,request_id='while-busy');raise AssertionError('busy request queued')
                except GoalRejected:pass
                assert (await next_request.wait(timeout_s=20))['status']=='COMPLETED'
            actions=[e for e in rows(folder/'pick.jsonl') if e['event']=='operation']
            assert len(actions)==2 and len({e['pid'] for e in actions})==1,actions
            assert len([e for e in rows(folder/'pick.jsonl') if e['event']=='load_completed'])==1
        else:
            assert not [e for e in rows(folder/'pack.jsonl') if e['event']=='operation']
            try:await task.submit_goal(payload,request_id='after-failure');raise AssertionError('recovery bypassed')
            except GoalRejected:pass
        business=await client.business_report(task.session_id,'r2r_task_service')
        write(folder/'business.json',business)
        episodes=attach_evidence(from_session_report(business),report/'artifacts')
        assert len(episodes)==(2 if case=='named_success' else 1),episodes
        if ref:
            assert all(e['flow_ref'] == ref and e['learning']['eligibility'] == 'diagnostic_only' for e in episodes), episodes
        write(folder/'episodes.json',episodes)
        cases.append({'case':case,'status':'PASSED','session_id':task.session_id,'result':result['status']})
        # Isolated test daemon only: global cancel is NOT exposed as task.cancel().
        await client.cancel();await asyncio.sleep(.5)
        assert not Path('/tmp', 'r2r-goals-'+str(os.getuid()), task.session_id+'.sock').exists()
    write(report/'cases.json',cases)
    # New ingress stores automatically under XDG_STATE_HOME; no per-task audit params.
    assert not (report/'operation-audit').exists()
    assert list((report/'xdg-state/r2r/operation-audit').glob('*/*.observations.jsonl'))
    return cases


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--build-dir',type=Path,default=base.ROOT/'build-e2e')
    parser.add_argument('--report-dir',type=Path,required=True)
    parser.add_argument('--lock-flows',action='store_true')
    parser.add_argument('--request-agent',action='store_true')
    args=parser.parse_args()
    LOCK_FLOWS = args.lock_flows
    REQUEST_AGENT = args.request_agent
    # Per-process test runner environment, never alter the developer's daemon.
    os.environ.pop('R2R_OPERATION_AUDIT_DIR',None)
    args.manifest_file=base.ROOT/'config/resident-operations/manifest.yaml'
    with tempfile.TemporaryDirectory(prefix='r2r-simple-goal-') as directory:
        config=Path(directory)/'tasks.yaml'
        document=yaml.safe_load((base.ROOT/'config/resident-operations/simple-tasks.yaml').read_text())
        for step in document['tasks'][0]['steps']:
            if 'evidence_dir' in step.get('params',{}):
                step['params']['evidence_dir']=str(args.report_dir.resolve()/'named_success')
        config.write_text(yaml.safe_dump(document,sort_keys=False));args.task_file=config
        base.Evaluator=lifecycle.Model;base.exercise=exercise
        asyncio.run(base.main(args))
