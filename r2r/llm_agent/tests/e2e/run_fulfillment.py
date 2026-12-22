#!/usr/bin/env python3
"""Real daemon/Workers and authenticated WS, explicit simulated robot/VLA/cameras/VLM.
No DAG loop: each case is a new, finite task session submitted by this test driver.
"""
import argparse
import asyncio
import base64
import copy
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import threading
import time
import uuid
import yaml
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT=Path(__file__).resolve().parents[3]
sys.path.insert(0,str(ROOT/'llm_agent'))
sys.path.insert(0,str(ROOT/'r2r_core/python_runtime'))
from daemon_client import DaemonClient
from fc_goal import canonical, validate_snapshot
from run_milestone_e2e import port, write, rows, wait_until
import websockets


class Evaluator(BaseHTTPRequestHandler):
    requests=[]
    mode='PASS'
    def log_message(self,*args):pass
    def do_POST(self):
        try:
            request=json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            content=request['messages'][1]['content']
            facts=json.loads(content[0]['text'])
            goal=validate_snapshot(canonical(facts['goal']),facts['goal']['session_id'])
            image=base64.b64decode(content[1]['image_url']['url'].split(',',1)[1])
            assert hashlib.sha256(image).hexdigest()==facts['observation']['image_sha256']
            assert facts['observation']['simulation'] is True
            state=facts['observation']['simulation_state']
            stage=facts['logical_step_id']
            if stage=='grasp':
                valid=state['held'] is not None and state['held']['goal_sha256']==goal['goal_sha256']
            elif stage=='pack':
                valid=state['held'] is None and len(state['packed'])==1 and state['packed'][0]['goal_sha256']==goal['goal_sha256']
            else:raise ValueError('unexpected stage')
            mode=type(self).mode
            verdict='PASS' if valid and mode!='FAIL' else 'FAIL'
            type(self).requests.append({'stage':stage,'goal':goal,'verdict':verdict,'received_ms':time.time_ns()//1_000_000})
            time.sleep(1 if mode=='CANCEL' else .3)
            checks=[{'id':c['id'],'verdict':verdict,'confidence':.99,'reason':'simulation state substitute, not visual inference','evidence_refs':['image']} for c in facts['criteria']]
            body={'choices':[{'finish_reason':'tool_calls','message':{'tool_calls':[{'type':'function','function':{'name':'report_milestone','arguments':json.dumps({'criteria':checks})}}]}}]}
            raw=json.dumps(body).encode();self.send_response(200);self.end_headers();self.wfile.write(raw)
        except (BrokenPipeError,ConnectionResetError):pass
        except Exception:
            self.send_response(500);self.end_headers()


async def connect_goal(url,token,session_id):
    async def connect():
        try:
            ws=await websockets.connect(url,open_timeout=1,close_timeout=.2)
            await ws.send(canonical({'type':'auth','token':token}))
            greeting=json.loads(await asyncio.wait_for(ws.recv(),2))
            if greeting['session_id']!=session_id:
                await ws.close();return None
            return ws
        except (OSError,TimeoutError,websockets.exceptions.ConnectionClosed):return None
    return await wait_until(connect,timeout=20,label='authenticated goal endpoint')


async def exchange(ws,message):
    await ws.send(canonical(message))
    return json.loads(await asyncio.wait_for(ws.recv(),3))


async def exercise(client,report,goal_port,token):
    plan_template=yaml.safe_load((ROOT/'config/fulfillment/tasks.yaml').read_text())['tasks'][0]
    results=[];previous_session=None
    for case,target,mode,status in [('water','一瓶瓶装水','PASS','COMPLETED'),
                                    ('box','一个盒装商品','PASS','COMPLETED'),
                                    ('rejected','一袋袋装商品','FAIL','FAILED'),
                                    ('no_goal',None,'PASS','FAILED'),
                                    ('controller_unavailable','一瓶瓶装水','PASS','FAILED'),
                                    ('cancel','一瓶瓶装水','CANCEL','CANCELLED')]:
        plan=copy.deepcopy(plan_template)
        plan['metadata']={'context_id':'fc-'+case,'description':'single-request '+case}
        for step in plan['steps']:
            if step['step_id']=='goal_input':step['params']['receive_timeout_ms']=1000 if case=='no_goal' else 15000
            if step['step_id']=='ready':step['params']['goal_timeout_ms']=2200 if case=='no_goal' else 17000
            if case=='controller_unavailable' and step['step_id']=='grasp':
                step['params'].update(controller_id='unavailable',control_timeout_ms=500)
        validation=await client.validate_plan(plan)
        assert validation['valid'],validation
        write(report/(case+'-plan.json'),plan_template if case=='water' else plan)
        if case=='water':
            await client.call('execute_task',{'task_name':'fc_dynamic_pick_and_pack'})
        else:
            await client.inject_plan(plan)
        async def discover():
            return next((s['session_id'] for s in (await client.list_sessions(limit=100))['sessions']
                         if (case=='water' and s.get('task_name')=='fc_dynamic_pick_and_pack')
                         or s.get('context_id')=='fc-'+case),None)
        sid=await wait_until(discover,timeout=20,label='session discovery')
        folder=report/'simulation'/sid
        url='ws://127.0.0.1:'+str(goal_port)
        Evaluator.mode=mode
        accepted=None
        if target:
            ws=await connect_goal(url,token,sid)
            try:
                # Arbitrary task/control/credential fields are not accepted.
                malformed=await exchange(ws,{'type':'submit_goal','session_id':sid,'request_id':'x','action':'inject_plan'})
                assert malformed['type']=='error'
                cfg=yaml.safe_load((report/'goal.yaml').read_text())['robot_01_user_goal']['targets'][target]
                request=dict(type='submit_goal',session_id=sid,request_id='same-client-id',instruction='请拿取并装箱：'+target,target=target,**cfg)
                if previous_session:
                    stale=dict(request,session_id=previous_session)
                    assert (await exchange(ws,stale))['code']=='wrong_session'
                accepted=await exchange(ws,request)
                assert accepted['type']=='goal_accepted',accepted
                assert await exchange(ws,request)==accepted
                assert (await exchange(ws,dict(request,instruction='changed')))['code']=='conflict'
                assert (await exchange(ws,dict(request,request_id='different')))['code']=='busy'
                await ws.close()
                # Disconnect does not mutate/cancel accepted task, and reconnect sees receipt.
                ws=await connect_goal(url,token,sid)
                assert (await exchange(ws,{'type':'get_status'}))['goal']==accepted
                if case=='water':
                    async with websockets.connect(url,close_timeout=.2) as bad:
                        await bad.send(canonical({'type':'auth','token':'incorrect'}))
                        try:await bad.recv();raise AssertionError('unauthenticated connection accepted')
                        except websockets.exceptions.ConnectionClosed:pass
                if case=='water':
                    try:
                        bad_origin=await websockets.connect(url,origin='http://untrusted.invalid',close_timeout=.2)
                        await bad_origin.close();raise AssertionError('untrusted Origin accepted')
                    except websockets.exceptions.InvalidStatusCode as exc:
                        assert exc.status_code==403
                    async with websockets.connect(url,close_timeout=.2) as oversized:
                        await oversized.send(canonical({'type':'auth','token':token}))
                        await oversized.recv()
                        await oversized.send('X'*17000)
                        try:await oversized.recv();raise AssertionError('oversized message accepted')
                        except websockets.exceptions.ConnectionClosed as exc:assert exc.code==1009
                    checks=['token_required','origin_rejected','oversized_rejected','unknown_fields_rejected',
                            'same_request_idempotent','conflicting_content_rejected','new_request_busy','reconnect_preserves_goal']
                    write(report/'websocket-checks.json',checks)
                if case=='cancel':
                    async def requested():return any(x['goal']['session_id']==sid for x in Evaluator.requests)
                    await wait_until(requested,timeout=20,label='model request before cancellation')
                    await client.cancel()  # Explicit user action on this isolated test daemon only.
            finally:
                await ws.close()
        async def done():
            r=await client.session_report(sid,include_events=True)
            return r if r['summary']['status'] in ('COMPLETED','FAILED','CANCELLED') else None
        result=await wait_until(done,timeout=35,label='terminal '+case)
        write(report/(case+'-session.json'),result)
        assert result['summary']['status']==status,result
        await asyncio.sleep(1.3 if case=='cancel' else .5)
        events=rows(folder/'events.jsonl')
        assert events and all(e['pid']!=os.getpid() for e in events), 'expected Worker evidence'
        completed=[e for e in events if e['event']=='action_done']
        predictions=[e for e in events if e['event']=='vla_prediction']
        executed=[e for e in events if e['event']=='joint_command_result']
        vla_done=[e for e in events if e['event']=='vla_operation_completed']
        for prediction in predictions:
            matched=[e for e in executed if e['result']['command_id']==prediction['command']['command_id']]
            assert len(matched)==1, matched
            assert matched[0]['pid']!=prediction['pid'], 'VLA must not execute its own joint command'
            completion=next(e for e in vla_done if e['feedback']['command_id']==prediction['command']['command_id'])
            assert completion['timestamp_ms']>=matched[0]['timestamp_ms']>=prediction['timestamp_ms']
            assert matched[0]['result']['positions']==prediction['command']['trajectory'][-1]['positions']
        if target:
            assert len([e for e in events if e['event']=='joint_controller_ready'])==1

        requests=[x for x in Evaluator.requests if x['goal']['session_id']==sid]
        if case=='no_goal':
            assert not completed and not requests
        elif case=='controller_unavailable':
            assert not predictions and not executed and not vla_done and not requests
            assert [e['kind'] for e in completed]==['control','navigate']
        else:
            assert all(e.get('goal',{}).get('goal_sha256')==accepted['goal_sha256'] for e in events if e.get('goal'))
            if status=='COMPLETED':
                assert [e['kind'] for e in completed]==['control','navigate','grasp','pack','control','navigate']
                state=json.loads((folder/'state.json').read_text())
                assert state['location']=='handoff' and state['held'] is None
                assert len(state['packed'])==1 and state['packed'][0]['target']==target
                assert [r['stage'] for r in requests]==['grasp','pack']
                assert all(r['goal']['goal_sha256']==accepted['goal_sha256'] for r in requests)
            else:
                assert all(e['kind']!='pack' for e in completed)
                assert len(requests)==1
            camera_events=[x for x in events if x['event']=='camera_started']
            assert len(camera_events)==1
            assert camera_events[0]['ports']==['head','left_wrist','right_wrist']
            for action in ('grasp','pack'):
                observed=[x for x in events if x['event']=='observations' and x['step_id']=='__ms_action_'+action]
                if observed:
                    assert set(observed[0]['observations'])=={'head','left_wrist','right_wrist','joints'}
            artifacts=[json.loads(p.read_text()) for p in (report/'artifacts').glob('*/evaluation.json')]
            for evaluation in [a for a in artifacts if a['session_id']==sid]:
                assert evaluation['goal_sha256']==accepted['goal_sha256']
                completion=next(e for e in vla_done if e['step_id']=='__ms_action_'+evaluation['logical_step_id'])
                assert evaluation['started_at_unix_ms']>=completion['timestamp_ms'], 'Milestone must follow VLA completion, not prediction'
                # If a downstream action ran, it must start after the gate finished.
                nextkind='pack' if evaluation['logical_step_id']=='grasp' else 'control'
                starts=[e for e in events if e['event']=='action_start' and e['kind']==nextkind and e['step_id']!='ready']
                if starts:assert starts[0]['timestamp_ms']>=evaluation['finished_at_unix_ms']
        write(report/(case+'-checks.json'),{'session_id':sid,'accepted':accepted,'completed_actions':[e['kind'] for e in completed],
             'model_requests':len(requests),'status':status})
        results.append({'case':case,'session_id':sid,'status':status})
        write(report/'cases.json',results)
        previous_session=sid
    # Statically reject detached goal context before any scheduling.
    bad=copy.deepcopy(plan_template)
    next(s for s in bad['steps'] if s['step_id']=='grasp')['milestone']['context_inputs']['goal']='other_goal'
    invalid=await client.validate_plan(bad);write(report/'invalid-context.json',invalid)
    assert not invalid['valid']
    write(report/'model-requests.json',Evaluator.requests)
    return results


async def main(args):
    report=args.report_dir.resolve();report.mkdir(parents=True,exist_ok=False)
    build=args.build_dir.resolve();ws,zenoh,gp,mp=port(),port(),port(),port()
    unique=uuid.uuid4().hex[:10];sock='/tmp/r2r-fc-'+unique+'.sock'
    primitives=report/'primitives';primitives.mkdir()
    manifest_path=Path(getattr(args,'manifest_file',ROOT/'config/fulfillment/manifest.yaml'))
    manifest=yaml.safe_load(manifest_path.read_text());manifest['uuid']='fc_'+unique
    for capability in manifest['capabilities']:
        filename=capability['id'].replace('.','_')+'.py'
        source=Path(getattr(args,'primitive_overrides',{}).get(capability['id'],ROOT/'primitives/python'/filename))
        (primitives/filename).symlink_to(source.resolve())
    write(report/'manifest.yaml',manifest)
    task_file=getattr(args,'task_file',ROOT/'config/fulfillment/tasks.yaml')
    write(report/'tasks.yaml',yaml.safe_load(Path(task_file).read_text()))
    goals=yaml.safe_load((ROOT/'config/fulfillment/goal.example.yaml').read_text());goals['robot_01_user_goal']['port']=gp
    write(report/'goal.yaml',goals)
    robot=yaml.safe_load((ROOT/'config/fulfillment/robot.example.yaml').read_text());robot['evidence_dir']=str(report/'simulation')
    write(report/'robot.yaml',robot)
    node=yaml.safe_load((ROOT/'config/fulfillment/node.yaml').read_text())
    node['network']['zenoh']['listen_port']=zenoh;node['network']['visualization']['port']=ws
    node['daemon']['socket_path']=sock;node['extensions']['python_primitive_dir']=str(primitives)
    node['security']['cluster_secret']=unique
    write(report/'node.yaml',node)
    globalcfg=report/'xdg-config/r2r/milestone.json';globalcfg.parent.mkdir(parents=True)
    write(globalcfg,{'base_url':f'http://127.0.0.1:{mp}/v1','model':'simulation-evaluator','artifact_dir':str(report/'artifacts')})
    token='test-only-'+uuid.uuid4().hex
    env=os.environ.copy()
    for key in ('R2R_MILESTONE_CONFIG','R2R_VLM_PROFILES_FILE','R2R_VLM_BASE_URL','R2R_VLM_MODEL','R2R_VLM_API_KEY','R2R_VLM_ARTIFACT_DIR'):
        env.pop(key,None)
    deps=str(Path(websockets.__file__).resolve().parent.parent)
    env.update(R2R_STATE_FILE=str(report/'state.json'),XDG_STATE_HOME=str(report/'xdg-state'),XDG_CONFIG_HOME=str(report/'xdg-config'),
               FC_GOAL_CONFIG=str(report/'goal.yaml'),FC_GOAL_TOKEN=token,FC_ROBOT_CONFIG=str(report/'robot.yaml'),
               R2R_WORKER_BIN=str(build/'bin/r2r_worker'),R2R_PROCESS_POOL_SIZE='6',R2R_MULTIPROCESS='1',PYTHONNOUSERSITE='1',
               PYTHONHOME='/usr',PYTHONPATH=str(ROOT/'r2r_core/python_runtime')+':'+str(build/'lib')+':'+deps,
               LD_LIBRARY_PATH=str(build/'lib')+':/usr/lib/x86_64-linux-gnu')
    if getattr(args,'operation_audit',False):
        env['R2R_OPERATION_AUDIT_DIR']=str(report/'operation-audit')
    proc=None;server=None;summary={'status':'FAILED','runtime':'real daemon/Workers/WS/Stream','robot_camera_VLA_VLM':'explicit simulation'}
    try:
        server=ThreadingHTTPServer(('127.0.0.1',mp),Evaluator)
        threading.Thread(target=server.serve_forever,daemon=True).start()
        with (report/'daemon.log').open('w') as log:
            proc=subprocess.Popen([str(build/'bin/r2r_daemon'),str(report/'node.yaml')],cwd=report,env=env,stdout=log,stderr=subprocess.STDOUT,start_new_session=True)
            async def ready():
                if proc.poll() is not None:raise RuntimeError('daemon exited')
                try:
                    async with DaemonClient(f'ws://127.0.0.1:{ws}',timeout=1) as c:await c.list_nodes()
                    return True
                except (OSError,TimeoutError):return False
            await wait_until(ready,timeout=45,label='daemon readiness')
            tag=sock.translate(str.maketrans({'/':'_','@':'_',':':'_','.':'_'}))
            daemon_token=(report/'xdg-config/r2r'/('token_'+tag)).read_text().strip()
            async with DaemonClient(f'ws://127.0.0.1:{ws}',token=daemon_token,timeout=30) as client:
                catalog=await client.list_primitives(warm=True)
                write(report/'catalog.json',catalog)
                assert all(p['spec_declared'] for p in catalog['primitives']) and len([p for p in catalog['primitives'] if p['id']!='R2R.Core.TaskService'])==len(manifest['capabilities']), catalog
                summary['cases']=await exercise(client,report,gp,token)
            for path in [report/'daemon.log',*list((report/'artifacts').rglob('*.json')),*list((report/'simulation').rglob('*.jsonl'))]:
                assert token not in path.read_text(),'goal credential leaked'
            summary['status']='PASSED'
    except Exception as exc:
        summary['error']=repr(exc);raise
    finally:
        if proc:
            try:os.killpg(proc.pid,signal.SIGTERM)
            except ProcessLookupError:pass
            try:proc.wait(10)
            except subprocess.TimeoutExpired:summary['cleanup_forced']=True
            try:os.killpg(proc.pid,signal.SIGKILL)
            except ProcessLookupError:pass
            proc.wait()
        if server:server.shutdown();server.server_close()
        Path(sock).unlink(missing_ok=True)
        write(report/'summary.json',summary);print(json.dumps(summary,indent=2))

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--build-dir',type=Path,default=ROOT/'build-e2e')
    p.add_argument('--report-dir',type=Path,required=True)
    asyncio.run(main(p.parse_args()))
