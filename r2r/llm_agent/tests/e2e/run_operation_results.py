#!/usr/bin/env python3
"""Actual result subscriber runs in a distinct Worker. Model/actions remain fixtures."""
import argparse
import asyncio
import copy
import json
import yaml
from pathlib import Path
import run_resident_operations as lifecycle
import run_fulfillment as base
from run_milestone_e2e import write,rows,wait_until

MANUAL_ACTIONS = False

async def exercise(client,report,goal_port,token):
    template=yaml.safe_load((base.ROOT/'config/resident-operations/tasks.yaml').read_text())['tasks'][0]
    cases=[]
    for case in ('action_fail','milestone_fail','cancel'):
        folder=report/case;folder.mkdir()
        plan=copy.deepcopy(template)
        plan['metadata']={'context_id':'results-'+case}
        for s in plan['steps']:
            if MANUAL_ACTIONS and s['action']=='R2R.Test.ResidentAction':s['action']='R2R.Test.ManualResidentAction'
            if 'evidence_dir' in s.get('params',{}):s['params']['evidence_dir']=str(folder)
            if s['step_id']=='driver':s['params'].update(case=case,observe_results=True)
        plan['steps'].append({'step_id':'observer','action':'R2R.Test.OperationResultObserver',
            'params':{'channel':'demo','case':case,'evidence_dir':str(folder)}})
        valid=await client.validate_plan(plan);write(folder/'validation.json',valid);assert valid['valid'],valid
        write(folder/'plan.json',plan)
        await client.inject_plan(plan)
        async def done():
            for s in (await client.list_sessions(limit=100))['sessions']:
                if s.get('context_id')=='results-'+case:
                    r=await client.session_report(s['session_id'],include_events=True)
                    if r['summary']['status'] in ('COMPLETED','FAILED','CANCELLED'):return r
        result=await wait_until(done,timeout=50,label='independent observer '+case)
        write(folder/'session.json',result)
        assert result['summary']['status']=='COMPLETED',result
        observer=json.loads((folder/'observer-checks.json').read_text());assert observer['passed']
        action=rows(folder/'pick.jsonl');pack=rows(folder/'pack.jsonl')
        assert len([e for e in action if e['event']=='operation'])==3
        assert len([e for e in pack if e['event']=='operation'])==2
        assert all(e['pid']!=observer['pid'] for e in action+pack)
        source=rows(folder/'pipeline.jsonl');received=rows(folder/'observer.jsonl')
        for e in received:
            if e.get('event_id'):assert any(x.get('event_id')==e['event_id'] for x in source)
        cases.append({'case':case,'test_status':'PASSED','observer_pid':observer['pid'],
                      'handled_failure_or_cancel':len(observer['handled_terminal_ids']),
                      'duplicate_deliveries':observer['duplicate_deliveries']})
        write(report/'cases.json',cases)
        await asyncio.sleep(.4)
    write(report/'model-requests.json',lifecycle.Model.requests)
    return cases

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--build-dir',type=Path,default=base.ROOT/'build-e2e');p.add_argument('--report-dir',type=Path,required=True)
    p.add_argument('--manual-actions',action='store_true')
    args=p.parse_args();MANUAL_ACTIONS=args.manual_actions
    args.manifest_file=base.ROOT/'config/resident-operations/results-manifest.yaml'
    args.task_file=base.ROOT/'config/resident-operations/tasks.yaml'
    args.operation_audit=True
    base.Evaluator=lifecycle.Model;base.exercise=exercise
    asyncio.run(base.main(args))
