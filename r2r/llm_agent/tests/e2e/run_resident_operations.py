#!/usr/bin/env python3
"""Two+ operations per persistent Worker instance; real pubsub/image Stream/HTTP stub.
Only test driver is finite. Action/init/failure and model judgments are fixtures.
"""
import argparse
import asyncio
import base64
import copy
import hashlib
import json
import yaml
from pathlib import Path
import time
import run_fulfillment as base
from run_milestone_e2e import write,rows,wait_until
from daemon_client import DaemonError


RECORD_BUSINESS = False
MANUAL_ACTIONS = False


class Model(base.Evaluator):
    requests=[]
    def do_POST(self):
        try:
            req=json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            parts=req['messages'][1]['content'];facts=json.loads(parts[0]['text']);op=facts['operation']
            image=base64.b64decode(parts[1]['image_url']['url'].split(',',1)[1])
            assert hashlib.sha256(image).hexdigest()==facts['observation']['image_sha256']
            verdict=op['request']['force_verdict']
            type(self).requests.append({'operation':op,'verdict':verdict,'at_ms':time.time_ns()//1_000_000})
            time.sleep(.4)
            checks=[{'id':c['id'],'verdict':verdict,'confidence':.99,'reason':'test substitute','evidence_refs':['image']} for c in facts['criteria']]
            result={'choices':[{'finish_reason':'tool_calls','message':{'tool_calls':[{'type':'function','function':{'name':'report_milestone','arguments':json.dumps({'criteria':checks})}}]}}]}
            self.send_response(200);self.end_headers();self.wfile.write(json.dumps(result).encode())
        except (BrokenPipeError,ConnectionResetError):pass
        except Exception:
            self.send_response(500);self.end_headers()


async def exercise(client,report,goal_port,token):
    template=yaml.safe_load((base.ROOT/'config/resident-operations/tasks.yaml').read_text())['tasks'][0]
    cases=[]
    for case in ('action_fail','milestone_fail','cancel','init_fail','bridge_action_fail','bridge_milestone_fail','bridge_init_fail'):
        folder=report/case;folder.mkdir()
        bridge=case.startswith('bridge_')
        mode=case.removeprefix('bridge_')
        plan=copy.deepcopy(yaml.safe_load((base.ROOT/'config/resident-operations/pipeline-tasks.yaml').read_text())['tasks'][0] if bridge else template);plan['metadata']={'context_id':'resident-'+case,'description':'resident operation lifecycle '+case}
        for step in plan['steps']:
            if MANUAL_ACTIONS and step['action']=='R2R.Test.ResidentAction':step['action']='R2R.Test.ManualResidentAction'
            if bridge and RECORD_BUSINESS and step['step_id']=='coordinator':step['params']['record_business']=True
            if 'evidence_dir' in step.get('params',{}):step['params']['evidence_dir']=str(folder)
            if step['step_id'] in ('driver','client'):step['params']['case']=mode
            if mode=='init_fail' and step['step_id']=='pick':step['params']['init_fail']=True
        valid=await client.validate_plan(plan);write(folder/'validation.json',valid);assert valid['valid'],valid
        if bridge and RECORD_BUSINESS and case=='bridge_action_fail':
            negative=[]
            for kind in ('missing_service','channel_mismatch','undeclared_protocol','non_boolean_opt_in'):
                invalid=copy.deepcopy(plan)
                coordinator=next(s for s in invalid['steps'] if s['step_id']=='coordinator')
                pick=next(s for s in invalid['steps'] if s['step_id']=='pick')
                if kind=='missing_service':coordinator['params']['steps'][0]['step_id']='missing'
                elif kind=='channel_mismatch':pick['params']['channel']='other'
                elif kind=='undeclared_protocol':coordinator['params']['steps'][0]['step_id']='camera'
                else:coordinator['params']['record_business']='true'
                rejected=await client.validate_plan(invalid)
                assert not rejected['valid'],(kind,rejected)
                assert any(i['code']=='invalid-operation-pipeline' for i in rejected['issues']),rejected
                negative.append({'case':kind,'validation':rejected})
            write(folder/'managed-validation-negative.json',negative)

        write(folder/'plan.json',plan)
        await client.inject_plan(plan)
        async def done():
            for session in (await client.list_sessions(limit=100))['sessions']:
                if session.get('context_id')=='resident-'+case:
                    r=await client.session_report(session['session_id'],include_events=True)
                    if r['summary']['status'] in ('COMPLETED','FAILED','CANCELLED'):return r
        result=await wait_until(done,timeout=50,label='resident '+case)
        write(folder/'session.json',result)
        assert result['summary']['status']=='COMPLETED',result  # finite TEST driver verified outcomes
        checks=json.loads((folder/('client-checks.json' if bridge else 'checks.json')).read_text());assert checks['passed']
        log=rows(report/'operation-audit'/result['summary']['session_id']/'coordinator.jsonl') if bridge else rows(folder/'pipeline.jsonl');wire=rows(folder/'wire.jsonl')
        for step in ('pick','pack'):
            events=rows(folder/(step+'.jsonl'))
            assert len([e for e in events if e['event']=='load_started'])==1
            ops=[e for e in events if e['event']=='operation']
            if mode=='init_fail':
                assert not ops
                if step=='pick':assert not [e for e in events if e['event']=='READY']
                continue
            initialized=next(e for e in events if e['event']=='load_completed')
            readiness=[e for e in events if e['event']=='READY'];assert readiness
            assert readiness[0]['time_ms']>=initialized['time_ms']
            assert len({e['pid'] for e in ops})==1
            assert [e['calls'] for e in ops]==list(range(1,len(ops)+1))
            assert len(ops)==(3 if step=='pick' else 2)
            assert all(e['time_ms']>=initialized['time_ms'] for e in ops)
        if mode!='init_fail':
            first_dispatch=next(e for e in log if e['status']=='OPERATION_DISPATCHED')
            for service in (() if bridge else ('pick','pack','verify')):
                ready=next(e for e in wire if e['status']=='READY' and e['service_id']==service)
                assert ready['received_ms']<=first_dispatch['time_ms']
            for i in range(2):
                request='request_'+str(i)
                events=[e for e in log if e.get('request_id')==request]
                pick_done=next(i for i,e in enumerate(events) if e['status']=='OPERATION_COMPLETED' and e['service_id']=='pick')
                verify_dispatch=next(i for i,e in enumerate(events) if e['status']=='OPERATION_DISPATCHED' and e['service_id']=='verify')
                verify_done=next(i for i,e in enumerate(events) if e['status']=='OPERATION_COMPLETED' and e['service_id']=='verify')
                pack_dispatch=next(i for i,e in enumerate(events) if e['status']=='OPERATION_DISPATCHED' and e['service_id']=='pack')
                assert pick_done<verify_dispatch<verify_done<pack_dispatch
            final=[e for e in log if e.get('request_id')=='request_2']
            assert not any(e.get('service_id')=='pack' for e in final)
            if mode=='action_fail':assert not any(e.get('service_id')=='verify' for e in final)
        if mode!='init_fail':
            evaluations=[json.loads(p.read_text()) for p in (report/'artifacts').glob('*/evaluation.json')]
            evaluations=[e for e in evaluations if e['session_id']==result['summary']['session_id']]
            pick_ops={e['operation_id']:e for e in rows(folder/'pick.jsonl') if e['event']=='operation'}
            for e in evaluations:
                context=e['operation']
                assert context['action_operation_id'] in pick_ops
                action=pick_ops[context['action_operation_id']]
                assert context['request_id']==action['request_id']
                assert context['request']==action['payload']
                assert e['observation']['captured_at_unix_ms']>=action['time_ms']
            assert len(evaluations)==(2 if mode=='action_fail' else 3)
        if bridge and RECORD_BUSINESS:
            from episodes import from_session_report, attach_evidence
            sid=result['summary']['session_id']
            before=(await client.session_report(sid,include_events=False))['summary']
            business=await client.business_report(sid,'coordinator')
            write(folder/'business.json',business)
            assert business['business']['snapshot_complete'],business
            assert not business['business']['issues'],business
            episodes=attach_evidence(from_session_report(business),report/'artifacts')
            write(folder/'episodes.json',episodes)
            assert (await client.session_report(sid,include_events=False))['summary']==before
            if mode=='init_fail':assert episodes==[]
            else:
                assert len(episodes)==3,episodes
                assert [e['execution']['status'] for e in episodes]==['COMPLETED','COMPLETED','FAILED'],episodes
                assert all(e['integrity']['event_chain']=='complete' for e in episodes),episodes
                assert all(e['verification']['verified_steps']==['pick'] for e in episodes[:2]),episodes
                assert all(e['learning']['eligibility']=='diagnostic_only' for e in episodes)
                assert episodes[-1]['verification']['checks'][0]['verdict']==('NOT_EVALUATED' if mode=='action_fail' else 'FAIL')
            # Exercise pagination while preserving one fixed source prefix.
            page=await client.call('session_report',{'session_id':sid,'include_events':False,
                'include_business':True,'business_limit':2,'business_coordinator_step_id':'coordinator'})
            assert len(page['business']['observations'])==2 and page['business']['next_cursor']
            try:
                await client.call('session_report',{'session_id':sid,'include_business':True,
                    'business_coordinator_step_id':'unregistered'})
                raise AssertionError('unregistered business source accepted')
            except DaemonError:
                pass
        cases.append({'case':case,'test_status':'PASSED','session_id':result['summary']['session_id']})
        write(report/'cases.json',cases)
        await asyncio.sleep(.4)
    write(report/'model-requests.json',Model.requests)
    return cases

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--build-dir',type=Path,default=base.ROOT/'build-e2e');p.add_argument('--report-dir',type=Path,required=True)
    p.add_argument('--record-business',action='store_true',help='opt bridge cases into business observations')
    p.add_argument('--manual-actions',action='store_true',help='exercise explicit execute/while actors instead of callbacks')
    args=p.parse_args();MANUAL_ACTIONS=args.manual_actions;RECORD_BUSINESS=args.record_business;args.operation_audit=True;args.task_file=base.ROOT/'config/resident-operations/tasks.yaml';args.manifest_file=base.ROOT/'config/resident-operations/manifest.yaml'
    base.Evaluator=Model;base.exercise=exercise
    asyncio.run(base.main(args))
