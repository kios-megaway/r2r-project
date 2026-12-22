#!/usr/bin/env python3
"""Generate with actual CLI, then execute in real daemon/Worker/operation pipeline.

First run the untouched fail-safe scaffold. Only then fill its explicit TODO with
an in-memory simulation callback, keep the generated lifecycle intact, and test
repeated goals and existing visual Milestone. No real robot/model is exercised.
"""
import argparse
import asyncio
import copy
import json
import os
from pathlib import Path
import subprocess
import tempfile
import yaml

import run_fulfillment as base
import run_resident_operations as lifecycle
from run_milestone_e2e import write,wait_until
from daemon_client import GoalRejected

GENERATED = None


async def exercise(client,report,goal_port,token):
    task_source=yaml.safe_load((GENERATED/'scaffold_tasks.yaml').read_text())['tasks'][0]
    assert task_source['operations']['steps']==['act']
    assert all('role' not in step and 'channel' not in step.get('params',{}) for step in task_source['steps'])
    task=await client.start_task('scaffold')
    await task.wait_ready(timeout_s=15)
    req=await task.submit_goal({'target':'cup'})
    result=await req.wait(timeout_s=10)
    assert result['status']=='FAILED',result
    report1=await client.business_report(task.session_id,'r2r_task_service')
    write(report/'untouched-template.json',report1)
    failures=[e['payload'] for e in report1['business']['observations'] if e['payload']['status']=='OPERATION_FAILED']
    assert len(failures)==1 and failures[0]['message']=='TODO: implement operation',failures
    assert not any(e['payload']['status']=='OPERATION_COMPLETED' for e in report1['business']['observations'])
    assert (await task.status())['state']=='RECOVERY_REQUIRED'
    await client.cancel();await asyncio.sleep(.6)

    # The same CLI skeleton, with only the action TODO filled by a fixture.
    plan=copy.deepcopy(task_source);plan['id']='filled_scaffold'
    plan['steps'][0]['action']='R2R.Test.ScaffoldReady'
    plan['steps'][0]['inputs']={'image':'camera_frames'}
    plan['operations']['steps']=[{'step_id':'act','milestone':'verify'}]
    plan['steps'].extend([
        {'step_id':'camera','action':'R2R.Test.CameraStream','background':True,
         'params':{'evidence_dir':str(report/'camera')},'outputs':{'frames':'camera_frames'}},
        {'step_id':'verify','action':'R2R.VLM.ResidentMilestone','inputs':{'image':'camera_frames'},
         'params':{'milestone':{'criteria':[{'id':'held','description':'object visibly held'}],
            'observation':{'settle_ms':50,'timeout_ms':2500,'max_age_ms':1000},'evaluator':{'timeout_ms':3000}}}}])
    validation=await client.validate_plan(plan);write(report/'validation.json',validation);assert validation['valid'],validation
    task=await client.start_task(plan=plan);await task.wait_ready(timeout_s=15)
    pids=set()
    for i in range(3):
        payload={'target':'item_'+str(i),'force_verdict':'FAIL' if i==2 else 'PASS'}
        request=await task.submit_goal(payload,request_id='order_'+str(i))
        await request.submit()  # command/request replay must not re-enter the TODO
        result=await request.wait(timeout_s=15)
        assert result['status']==('COMPLETED' if i<2 else 'FAILED'),result
    business=await client.business_report(task.session_id,'r2r_task_service')
    write(report/'filled-template.json',business)
    actions=[e['payload'] for e in business['business']['observations']
             if e['payload']['status']=='OPERATION_COMPLETED' and e['payload'].get('service_id')=='act']
    assert len(actions)==3,actions
    assert [e['data']['calls'] for e in actions]==[1,2,3]
    assert len({e['data']['worker_pid'] for e in actions})==1
    checks=[e['payload'] for e in business['business']['observations']
            if e['payload']['status']=='OPERATION_COMPLETED' and e['payload'].get('service_id')=='verify']
    assert [e['data']['verdict'] for e in checks]==['PASS','PASS','FAIL']
    assert (await task.status())['state']=='RECOVERY_REQUIRED'
    await client.cancel();await asyncio.sleep(.6)
    return [{'case':'untouched_scaffold_fails_safely','status':'PASSED'},
            {'case':'filled_scaffold_reuses_resources_and_deduplicates','status':'PASSED'},
            {'case':'generated_operation_milestone_pass_and_fail','status':'PASSED'}]


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--build-dir',type=Path,default=base.ROOT/'build-e2e')
    parser.add_argument('--report-dir',type=Path,required=True)
    args=parser.parse_args()
    cli=args.build_dir.resolve()/'bin/r2r_cli'
    with tempfile.TemporaryDirectory(prefix='r2r-scaffold-runtime-') as directory:
        GENERATED=Path(directory)
        env=os.environ.copy();env['LD_LIBRARY_PATH']=str(args.build_dir.resolve()/'lib')+':'+env.get('LD_LIBRARY_PATH','')
        for action in ('ScaffoldTodo','ScaffoldReady'):
            subprocess.run([str(cli),'new','primitive','R2R.Test.'+action,'--operation','--dir',str(GENERATED)],
                           env=env,check=True,capture_output=True,text=True)
        path=GENERATED/'R2R_Test_ScaffoldReady.py'
        code=path.read_text();marker='ops.fail(request, message="TODO: implement operation")'
        assert code.count(marker)==1
        replacement='''resources["calls"] = resources.get("calls", 0) + 1
                    ops.complete(request, data={"calls": resources["calls"], "worker_pid": os.getpid(), "held": True})'''
        path.write_text(code.replace(marker,replacement))
        # Add actual image input declaration, not a fabricated compiler connection.
        code=path.read_text();assert '"inputs": []' in code
        path.write_text(code.replace('"inputs": []','"inputs": [{"name":"image","method":"stream","type":"bytes","required":true}]'.replace('true','True'),1))
        subprocess.run([str(cli),'new','task','--operations','--id','scaffold','--step','act:R2R.Test.ScaffoldTodo',
                        '--out-dir',str(GENERATED)],env=env,check=True,capture_output=True,text=True)
        manifest=yaml.safe_load((base.ROOT/'config/resident-operations/manifest.yaml').read_text())
        for name in ('ScaffoldTodo','ScaffoldReady'):
            manifest['capabilities'].append({'id':'R2R.Test.'+name,'implementations':[{'name':'python','profiles':[{
                'name':'default','quality':1.0,'costs':{'latency':.01,'energy':.01}}]}]})
        (GENERATED/'manifest.yaml').write_text(yaml.safe_dump(manifest,sort_keys=False))
        args.manifest_file=GENERATED/'manifest.yaml';args.task_file=GENERATED/'scaffold_tasks.yaml'
        args.primitive_overrides={'R2R.Test.'+a:GENERATED/('R2R_Test_'+a+'.py') for a in ('ScaffoldTodo','ScaffoldReady')}
        base.Evaluator=lifecycle.Model;base.exercise=exercise
        # Snapshot generated inputs into the report after isolated main creates it.
        original_exercise=base.exercise
        async def with_sources(*params):
            report=params[1]
            for name in ('R2R_Test_ScaffoldTodo.py','R2R_Test_ScaffoldReady.py','scaffold_tasks.yaml'):
                (report/name).write_bytes((GENERATED/name).read_bytes())
            return await original_exercise(*params)
        base.exercise=with_sources
        asyncio.run(base.main(args))
