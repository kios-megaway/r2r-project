#!/usr/bin/env python3
"""Runtime foreach tests: one session, batch arrives AFTER task dispatch.
Reuses only isolated daemon setup; materialization/iterations run inside C++ scheduler.
"""
import argparse
import asyncio
import base64
import copy
import hashlib
import json
import yaml
from pathlib import Path
import sys
import time
import run_fulfillment as base
from fc_goal import canonical,validate_snapshot
from run_milestone_e2e import write,rows,wait_until


class BatchEvaluator(base.Evaluator):
    requests=[]
    case='success'
    def do_POST(self):
        try:
            request=json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            parts=request['messages'][1]['content'];facts=json.loads(parts[0]['text'])
            goal=validate_snapshot(canonical(facts['goal']),facts['goal']['session_id'])
            image=base64.b64decode(parts[1]['image_url']['url'].split(',',1)[1])
            assert hashlib.sha256(image).hexdigest()==facts['observation']['image_sha256']
            state=facts['observation']['simulation_state'];index=goal['item_index'];step=facts['logical_step_id']
            valid=(state['held'] is not None and state['held']['goal_sha256']==goal['goal_sha256']) if step.endswith('grasp') else (state['held'] is None and len(state['packed'])==index+1 and state['packed'][-1]['goal_sha256']==goal['goal_sha256'])
            verdict='PASS' if valid else 'FAIL'
            if self.case=='fail_second' and index==1:verdict='FAIL'
            type(self).requests.append({'step':step,'goal':goal,'verdict':verdict,'received_ms':time.time_ns()//1_000_000})
            time.sleep(1 if self.case=='cancel_second' and index==1 else .15)
            checks=[{'id':x['id'],'verdict':verdict,'confidence':.99,'reason':'simulation state only','evidence_refs':['image']} for x in facts['criteria']]
            data={'choices':[{'finish_reason':'tool_calls','message':{'tool_calls':[{'type':'function','function':{'name':'report_milestone','arguments':json.dumps({'criteria':checks})}}]}}]}
            self.send_response(200);self.end_headers();self.wfile.write(json.dumps(data).encode())
        except (BrokenPipeError,ConnectionResetError):pass
        except Exception:
            self.send_response(500);self.end_headers()


async def exercise(client,report,goal_port,token):
    template=yaml.safe_load((base.ROOT/'config/fulfillment/foreach-tasks.yaml').read_text())['tasks'][0]
    warmup=await client.call('warmup_task',{'task_name':'fc_foreach_collect'})
    write(report/'warmup.json',warmup)
    assert not list((report/'simulation').rglob('events.jsonl')), 'warmup must not execute producers/actions'
    results=[]
    for case in ('success','named','fail_second','no_goal','deadline','cancel_wait','cancel_second'):
        BatchEvaluator.case=case
        plan=copy.deepcopy(template);plan['metadata']={'context_id':'foreach-'+case,'description':'runtime batch '+case}
        plan['steps'][3]['timeout_ms']=1500 if case=='no_goal' else 3500 if case=='deadline' else 60000
        valid=await client.validate_plan(plan);write(report/(case+'-validation.json'),valid);assert valid['valid'],valid
        if case=='named':await client.call('execute_task',{'task_name':'fc_foreach_collect'})
        else:await client.inject_plan(plan)
        async def discover():return next((s['session_id'] for s in (await client.list_sessions(limit=100))['sessions']
                                          if (case=='named' and s.get('task_name')=='fc_foreach_collect') or s.get('context_id')=='foreach-'+case),None)
        sid=await wait_until(discover,timeout=15,label='foreach waiting session')
        folder=report/'simulation'/sid
        await asyncio.sleep(.3)
        before=await client.session_report(sid,include_events=True)
        assert before['summary']['status']=='RUNNING',before
        assert not [e for e in rows(folder/'events.jsonl') if e['event']=='action_start']
        receipt=None
        if case=='cancel_wait':
            await client.cancel()
        elif case!='no_goal':
            ws=await base.connect_goal('ws://127.0.0.1:'+str(goal_port),token,sid)
            try:
                targets=yaml.safe_load((report/'goal.yaml').read_text())['robot_01_user_goal']['targets']
                items=[dict(target=t,instruction='collect '+t,quantity=q,**targets[t]) for t,q in [('一瓶瓶装水',2),('一个盒装商品',1)]]
                message={'type':'submit_batch','session_id':sid,'request_id':'batch-same-id','items':items}
                empty=await base.exchange(ws,dict(message,items=[]));assert empty['type']=='error'
                too_big=copy.deepcopy(message);too_big['items'][0]['quantity']=17
                assert (await base.exchange(ws,too_big))['code']=='batch_limit'
                receipt=await base.exchange(ws,message);assert receipt['type']=='goal_accepted',receipt
                assert await base.exchange(ws,message)==receipt
                assert (await base.exchange(ws,dict(message,request_id='new')))['code']=='busy'
                if case=='cancel_second':
                    async def second():return any(r['goal']['session_id']==sid and r['goal']['item_index']==1 for r in BatchEvaluator.requests)
                    await wait_until(second,timeout=45,label='second iteration request')
                    await client.cancel()
            finally:await ws.close()
        async def done():
            r=await client.session_report(sid,include_events=True)
            return r if r['summary']['status'] in ('COMPLETED','FAILED','CANCELLED') else None
        terminal=await wait_until(done,timeout=75,label='foreach '+case)
        write(report/(case+'-session.json'),terminal)
        await asyncio.sleep(1.3 if case=='cancel_second' else .4)
        status='COMPLETED' if case in ('success','named') else 'CANCELLED' if case.startswith('cancel') else 'FAILED'
        assert terminal['summary']['status']==status,terminal
        events=rows(folder/'events.jsonl');actions=[e for e in events if e['event']=='action_done']
        requests=[r for r in BatchEvaluator.requests if r['goal']['session_id']==sid]
        journals=terminal['events']
        if case in ('success','named'):
            assert len(actions)==16,(len(actions),actions)
            state=json.loads((folder/'state.json').read_text())
            assert state['location']=='handoff' and len(state['packed'])==3
            assert [x['target'] for x in state['packed']]==['一瓶瓶装水','一瓶瓶装水','一个盒装商品']
            assert len({x['goal_sha256'] for x in state['packed']})==3
            assert [r['goal']['item_index'] for r in requests]==[0,0,1,1,2,2]
            assert len([e for e in journals if e['status']=='FOREACH_ITEM_COMPLETED'])==3
            assert len([e for e in journals if e['status']=='COMPLETED' and e.get('step_id')=='collect'])==1
            assert len([e for e in journals if e['status']=='SESSION_COMPLETED'])==1
            assert len([e for e in events if e['event']=='camera_started'])==1
            assert len([e for e in events if e['event']=='joints_started'])==1
            import socket
            with socket.socket() as probe:
                assert probe.connect_ex(('127.0.0.1',goal_port))!=0, 'goal endpoint must close before successful session completion'

            for i in range(1,3):
                prev=next(e for e in events if e['event']=='action_done' and e['step_id']==f'fe_collect_{i-1}_retract')
                nxt=next(e for e in events if e['event']=='action_start' and e['step_id']==f'fe_collect_{i}_ready')
                assert nxt['timestamp_ms']>=prev['timestamp_ms']
        elif case=='deadline':
            assert not [e for e in actions if e['step_id']=='navigate_handoff']
            assert not [e for e in journals if e['status']=='SESSION_COMPLETED']
        elif case in ('fail_second','cancel_second'):
            assert len(json.loads((folder/'state.json').read_text())['packed'])==1
            assert not [e for e in events if e.get('step_id','').startswith('fe_collect_2_')]
            assert not [e for e in actions if e['step_id']=='navigate_handoff']
            assert [r['goal']['item_index'] for r in requests]==[0,0,1]
        else:assert not actions and not requests
        # Every gate checks exactly the injected item used by its action.
        for req in requests:
            action=next(e for e in events if e['event']=='action_done' and e['step_id']=='__ms_action_'+req['step'])
            assert action['goal']['goal_sha256']==req['goal']['goal_sha256']
        results.append({'case':case,'session_id':sid,'status':status,'actions':len(actions),'model_requests':len(requests)})
        write(report/'cases.json',results)
    for label,change in [('nested',lambda p:p['steps'][3]['foreach']['steps'][0].update(foreach={})),
                         ('missing_source',lambda p:p['steps'][3]['foreach'].update({'from':'missing'})),
                         ('spoof_binding',lambda p:p['steps'][3]['foreach']['steps'][0]['params'].update(__foreach_goal={})),
                         ('broken_order',lambda p:p['steps'][3]['foreach']['steps'][1].update(waits={'start':'grasp'}))]:
        bad=copy.deepcopy(template);change(bad);v=await client.validate_plan(bad)
        assert not v['valid'],(label,v);write(report/(label+'-validation.json'),v)
    write(report/'model-requests.json',BatchEvaluator.requests)
    return results

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--build-dir',type=Path,default=base.ROOT/'build-e2e');p.add_argument('--report-dir',type=Path,required=True)
    base.Evaluator=BatchEvaluator;base.exercise=exercise
    args=p.parse_args();args.task_file=base.ROOT/'config/fulfillment/foreach-tasks.yaml'
    asyncio.run(base.main(args))
