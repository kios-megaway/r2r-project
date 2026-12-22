#!/usr/bin/env python3
"""Runtime regression for readiness and RPC isolation (uses isolated UUID/groups).
No secrets; remote SSH requires an existing user-managed ControlPath.
"""
import argparse, concurrent.futures, importlib.util, inspect, json, textwrap, time, types
from pathlib import Path
repo=Path(__file__).resolve().parents[2]
spec=importlib.util.spec_from_file_location('bugreport_repro',repo/'tests/bugreport_050/reproduce.py')
m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
p=argparse.ArgumentParser();p.add_argument('--runtime',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
p.add_argument('--case',choices=['startup','rpc','reload'],required=True);p.add_argument('--slow-plugin',type=Path)
p.add_argument('--port',type=int,default=35600);p.add_argument('--python-home',default='/usr/local')
p.add_argument('--remote-host');p.add_argument('--remote-root');p.add_argument('--remote-runtime');p.add_argument('--ssh-control',default='')
p.add_argument('--local-ip',default='127.0.0.1');p.add_argument('--remote-ip',default='192.168.20.187')
a=p.parse_args();a.output=a.output.resolve();a.runtime=a.runtime.resolve();a.output.mkdir(parents=True,exist_ok=False)
a.fixtures=repo/'tests/bugreport_050/fixtures';a.assert_fixed=True
c=m.Cluster(a,a.case);result={}
def own_counts(views):
 return [len([n for n in v['data']['nodes'] if n.get('uuid','').startswith(f'bug_{m.os.getpid()}_')]) for v in views]
if a.case=='startup':
 if not a.slow_plugin: p.error('startup requires --slow-plugin')
 cfgpath=c.project/'config/n2.yaml';cfg=m.yaml.safe_load(cfgpath.read_text());cfg['extensions']['plugins']=[str(a.slow_plugin.resolve())];cfgpath.write_text(m.yaml.safe_dump(cfg))
 source=textwrap.dedent(inspect.getsource(m.Cluster.start))
 source=source.replace("all_ready = all(self.query(n, 'status').get('success') for n in range(1, 4))", "all_ready = self.query(1, 'status').get('success')")
 source=source.replace('    time.sleep(2)\n','');ns=dict(vars(m));exec(compile(source,'controlled-startup','exec'),ns);c.start=types.MethodType(ns['start'],c)
else:
 # Intentionally noncooperative: deadline recovery must not rely on Python code
 # polling is_cancelled. A dead worker must be replaced even in a fixed-size pool.
 f=c.project/'primitives/python/R2R_Bug_Sleep.py';s=f.read_text()
 s=s.replace('        while time.time() - t0 < sec:', '''        if tag.startswith("uncooperative"):
            time.sleep(sec)
            mark(tag, state="done")
            return self.create_result(True, "unexpected late completion")
        while time.time() - t0 < sec:''');f.write_text(s)
try:
 c.start();result['before']=[c.query(i,'list_nodes') for i in (1,2,3)] if a.case=='rpc' else [c.query(1,'list_nodes')]
 if a.case=='startup':
  nodes=result['before'][0]['data']['nodes'];target=next(n for n in nodes if n.get('uuid','').startswith(f'bug_{m.os.getpid()}_n2@'))
  result['starting_target']=target
  assert target.get('starting') and not target.get('ready'),target
  result['early_task']=c.run_task('b8_simple',duration=18)
  assert result['early_task']['report']['data']['summary']['status']=='COMPLETED',result['early_task']
  result['later_nodes']=c.query(1,'list_nodes')
 elif a.case=='reload':
  bad=c.project/'config/bad.yaml';bad.write_text('node: [invalid yaml\n')
  result['failed_load']=c.query(2,'load_project',{'config_path':str(bad),'force':True},timeout=8)
  assert not result['failed_load']['success'],result['failed_load']
  result['failed_status']=c.query(2,'status')
  assert not result['failed_status']['data']['ready'] and not result['failed_status']['data']['starting']
  time.sleep(1.2)
  result['failed_task']=c.run_task('b8_simple',duration=4)
  assert result['failed_task']['report']['data']['summary']['status']=='FAILED'
  result['recovered_load']=c.query(2,'load_project',{'config_path':str(c.project/'config/n2.yaml'),'force':True},timeout=12)
  assert result['recovered_load']['success'],result['recovered_load']
  time.sleep(1.2)
  result['recovered_task']=c.run_task('b8_simple',duration=5)
  assert result['recovered_task']['report']['data']['summary']['status']=='COMPLETED'
 else:
  uid=next(n['uuid'] for n in result['before'][0]['data']['nodes'] if n.get('is_local'))
  result['waves']=[]
  # Kill every original worker across waves, then require pool capacity recovery.
  for wave in range(3):
   with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
    responses=list(pool.map(lambda origin:c.query(origin,'call_remote_blob',{'target_uuid':uid,'primitive':'R2R.Bug.Sleep','params':{'sec':18,'tag':f'uncooperative-{wave}-{origin}'},'blob_count':0},timeout=4),(2,3)))
   time.sleep(.3)
   views=[c.query(i,'list_nodes') for i in (1,2,3)]
   counts=own_counts(views);assert counts==[3,3,3],counts
   assert all(not r.get('data',{}).get('remote_success') for r in responses),responses
   assert all(r.get('elapsed_s',99)<2 for r in responses),responses
   result['waves'].append({'responses':responses,'nodes':views,'own_counts':counts})
  # Exercise the real transport queue, not merely the executor unit test.
  with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
   result['overload']=list(pool.map(lambda n:c.query((3 if a.remote_host else 2+(n%2)),'call_remote_blob',{'target_uuid':uid,'primitive':'R2R.Bug.Sleep','params':{'sec':18,'tag':f'uncooperative-overload-{n}'},'blob_count':0},timeout=4),range(32)))
  assert all(not r.get('data',{}).get('remote_success') for r in result['overload']),result['overload']
  assert any('overloaded' in r.get('data',{}).get('remote_message','') for r in result['overload']),result['overload']
  time.sleep(.4)
  result['overload_views']=[c.query(i,'list_nodes') for i in (1,2,3)]
  assert own_counts(result['overload_views'])==[3,3,3]
  # Execute onto the deadline-cancelled node, proving last-worker replacement.
  result['recovery_rpc']=c.query(2,'call_remote_blob',{'target_uuid':uid,'primitive':'R2R.Bug.Sleep','params':{'sec':.1,'tag':'rpc-recovered'},'blob_count':0},timeout=4)
  assert result['recovery_rpc'].get('data',{}).get('remote_success'),result['recovery_rpc']
  result['task_during']=c.run_task('b8_simple',duration=4)
  assert result['task_during']['report']['data']['summary']['status']=='COMPLETED',result['task_during']
  result['after']=[c.query(i,'list_nodes') for i in (1,2,3)];assert own_counts(result['after'])==[3,3,3]
  result['markers']=c.markers_now()
  assert not any(v.get('state')=='done' for k,v in result['markers'].items() if 'uncooperative' in k),result['markers']
 result['passed']=True
finally:
 (a.output/'result.json').write_text(json.dumps(result,indent=2,ensure_ascii=False));c.stop()
print(json.dumps({'case':a.case,'passed':result.get('passed',False),'output':str(a.output)},ensure_ascii=False))
