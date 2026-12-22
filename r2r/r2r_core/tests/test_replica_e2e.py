"""Real Daemon/Worker replication, partition migration and merge convergence."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import subprocess
import shutil
import tempfile
import time
import unittest
import uuid

from test_step_management_e2e import BUILD, port, wait
from test_task_management_e2e import WebSocket


class ReplicaE2E(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='r2r-replicas-')
        self.root = Path(self.directory.name)
        primitives = self.root / 'primitives'
        primitives.mkdir()
        common = dict(replica_safe=True, ram_mb=1, min_replicas=1, max_replicas=2,
                      deadline_ms=1000, idle_timeout_ms=1000)
        for name in ('Pool', 'Partitioned', 'Mergeable'):
            scheduling = dict(common, routing_mode='affinity' if name == 'Partitioned' else 'pool')
            if name != 'Pool':
                scheduling.update(stateful_handoff=True, state_format='counter.v1',
                                  state_model='partitioned' if name == 'Partitioned' else 'mergeable')
            spec = dict(summary='replica runtime test', args=[], inputs=[], outputs=[], waits=[], emits=[],
                        scheduling=scheduling, execution=dict(side_effects=[]),
                        request_schema=dict(type='object', properties=dict(delay=dict(type='number'),
                            increment=dict(type='boolean')), additionalProperties=False))
            (primitives / ('R2R_Test_' + name + '.py')).write_text(f'''import os
import time
import r2r
@r2r.primitive(name='R2R.Test.{name}', version='1.0.0', author='R2R', spec={spec!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.counts = {{}}
    def serve(self, request, context):
        key = context.affinity_key if {name!r} == 'Partitioned' else context.service_id
        if request.get('increment', True):
            self.counts[key] = self.counts.get(key, 0) + 1
        started = time.monotonic()
        time.sleep(request.get('delay', .1))
        return context.result(dict(pid=os.getpid(), started=started, ended=time.monotonic(),
            count=self.counts.get(key, 0), total=sum(self.counts.values()), affinity_key=context.affinity_key,
            executor=os.environ['R2R_NODE_UUID']))
    def export_state(self, context):
        if {name!r} == 'Partitioned':
            return dict(count=self.counts.get(context.affinity_key, 0))
        return dict(counts=dict(self.counts))
    def import_state(self, state, context):
        if {name!r} == 'Partitioned':
            self.counts[context.affinity_key] = state['count']
        else:
            self.counts = dict(state['counts'])
    def export_delta(self, context):
        return dict(counts={{context.replica_id:self.counts.get(context.replica_id,0)}})
    def merge_state(self, delta, context):
        for key, count in delta['counts'].items():
            self.counts[key] = max(self.counts.get(key, 0), count)
''')
        sleep_spec = dict(summary='finite synchronization window',args=[],inputs=[],outputs=[],waits=[],emits=[])
        (primitives/'R2R_Test_Gap.py').write_text(f'''import time
import r2r
@r2r.primitive(name='R2R.Test.Gap', version='1.0.0', author='R2R', spec={sleep_spec!r})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        time.sleep(self.params.get('delay', 1.5))
        return self.create_result()
''')
        manifest = dict(uuid='replicas_' + uuid.uuid4().hex, morphology=dict(type='Generic'),
            capabilities=[dict(id='R2R.Test.' + name, implementations=[dict(name='python',driver='python',
                profiles=[dict(name='default',quality=1.,costs=dict(latency=.01,energy=0,compute=.01))])])
                for name in ('Pool','Partitioned','Mergeable','Gap')])
        from replica_stream_fixtures import primitive_sources
        for name, source in primitive_sources().items():
            (primitives / name).write_text(source)
            capability = 'R2R.Test.' + name.removeprefix('R2R_Test_').removesuffix('.py')
            manifest['capabilities'].append(dict(id=capability, implementations=[dict(
                name='python', driver='python', profiles=[dict(name='default', quality=1.,
                costs=dict(latency=.01, energy=0, compute=.01))])]))
        self.prepare_primitives(primitives, manifest)
        (self.root/'manifest.json').write_text(json.dumps(manifest))
        (self.root/'tasks.json').write_text('{"tasks":[]}')
        self.config = dict(security=dict(local_auth=True),node=dict(manifest_path='manifest.json',log_level='info'),
            network=dict(interface_ip='127.0.0.1',zenoh=dict(mode='peer',connect=[],listen_port=port()),visualization=dict(port=port())),
            tasks=dict(config_path='tasks.json',journal_dir=str(self.root/'sessions')),
            extensions=dict(python_primitive_dir=str(primitives),cpp_primitive_dir=str(self.root/'cpp'),worker_pool_size=8,worker_pool_min=8,worker_pool_max=8),
            collaboration=dict(bidding_window_ms=20,silent_threshold=0,safety=dict(min_battery_soc=0)),
            time_sync=dict(enabled=False),daemon=dict(socket_path=str(self.root/'daemon.sock')))
        (self.root/'node.json').write_text(json.dumps(self.config))
        self.env = dict(os.environ,R2R_STATE_FILE=str(self.root/'state.json'),XDG_STATE_HOME=str(self.root/'state'),
            XDG_CONFIG_HOME=str(self.root/'config'),R2R_WEBSOCKET_HOST='127.0.0.1',R2R_ZENOH_ISOLATED='1',
            PYTHONHOME=os.environ.get('R2R_TEST_PYTHON_HOME','/usr'))
        for key in ('R2R_DAEMON_TOKEN','R2R_PROCESS_POOL_SIZE','R2R_WORKER_COUNT','R2R_WORKER_BIN'):
            self.env.pop(key,None)
        self.log = (self.root/'daemon.log').open('w')
        self.daemon = subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(self.root/'node.json')],cwd=self.root,
            env=self.env,stdout=self.log,stderr=subprocess.STDOUT)
        self.ws = None

        def find_token():
            exit_code = self.daemon.poll()
            if exit_code is not None:
                log_tail = (self.root / 'daemon.log').read_text(errors='replace')[-8000:]
                raise RuntimeError(f'Daemon exited before authentication was ready ({exit_code}):\n{log_tail}')
            return next((self.root / 'config/r2r').glob('token_*'), None)

        try:
            token = wait(find_token)
            self.token = token.read_text()
            self.ws = wait(lambda: WebSocket(self.config['network']['visualization']['port']))
            wait(lambda: self.call('status')['resources']['available_ram_mb'])
        except Exception:
            self.tearDown()
            raise

    parallel_delay = .6

    def prepare_primitives(self, primitives, manifest):
        pass

    def primitive_source(self, name):
        path = self.root/'primitives'/(name.replace('.', '_')+'.py')
        return (path if path.exists() else path.with_suffix('.py.source')).read_text()

    def node(self, *args, **kwargs):
        from test_distributed_results_e2e import Node
        return Node(*args, prepare_primitives=self.prepare_primitives, **kwargs)

    def tearDown(self):
        if self.ws is not None:
            self.ws.socket.close()
        if self.daemon.poll() is None:
            self.daemon.terminate()
        try:
            self.daemon.wait(timeout=12)
        except subprocess.TimeoutExpired:
            self.daemon.kill()
            self.daemon.wait(timeout=5)
        self.log.close()
        destination = Path(tempfile.gettempdir()) / (self.root.name + '.log')
        shutil.copyfile(self.root/'daemon.log', destination)
        for source in self.root.rglob('daemon.log'):
            if source.parent != self.root:
                shutil.copyfile(source, str(destination)+'.'+source.parent.name)
        if self._outcome is not None and not self._outcome.success:
            print('Full daemon log:', destination)
            print((self.root/'daemon.log').read_text()[:12000])
        self.directory.cleanup()

    def call(self, command, params=None):
        response = self.ws.call(command,dict(params or {},__token=self.token))
        self.assertTrue(response['success'],response)
        return response['data']

    def start(self, name, steps):
        plan=dict(id='replica_'+uuid.uuid4().hex,services=dict(compute=dict(primitive='R2R.Test.'+name,
            scheduling=dict(enabled=True))),steps=steps)
        self.call('task_register',dict(plan=plan,expected_revision=self.call('task_list')['revision']))
        return self.call('task_run',dict(task_id=plan['id'],expected_revision=self.call('task_list')['revision']))['session_id']

    def report(self, session):
        return self.call('session_report',dict(session_id=session,include_events=True))

    def completed(self, session):
        report = wait(lambda: (value if value['summary']['status']!='RUNNING' else None)
                      if (value:=self.report(session)) else None)
        self.assertEqual(report['summary']['status'],'COMPLETED',report)
        return {event['step_id']:event['result'] for event in report['events']
                if event['status']=='COMPLETED' and event.get('step_id')}

    def pool(self, session):
        return next((pool for pool in self.call('scheduler_status')['replica_pools']
                     if pool['session_id']==session),None)

    def test_coordinator_restart_marks_incomplete_session_failed(self):
        sid = self.start('Pool', [dict(step_id='slow', service='compute', request=dict(delay=.8))])
        wait(lambda: self.pool(sid))
        wait(lambda: (pool and any(member['busy'] for member in pool['members'])) if (pool:=self.pool(sid)) else False)
        self.ws.socket.close()
        self.ws = None
        self.daemon.kill()
        self.daemon.wait(timeout=10)
        self.daemon = subprocess.Popen([str(BUILD/'bin/r2r_daemon'),str(self.root/'node.json')],
            cwd=self.root,env=self.env,stdout=self.log,stderr=subprocess.STDOUT)
        self.ws = wait(lambda: WebSocket(self.config['network']['visualization']['port']))
        self.token = next((self.root/'config/r2r').glob('token_*')).read_text()
        report = wait(lambda: (value if value['summary']['status']=='FAILED' else None)
                      if (value:=self.report(sid)) else None)
        self.assertIn('Coordinator restarted', report['summary']['first_error_detail'])
        self.assertIsNone(self.pool(sid))
        # New sessions are admitted normally; old members cannot consume capacity forever.
        next_sid = self.start('Pool', [dict(step_id='normal',service='compute',request={})])
        self.completed(next_sid)

    def test_continuous_stream_scales_out_and_drains_before_scale_in(self):
        trace = self.root / 'stream-results.jsonl'
        plan = dict(id='continuous_scale', graph_version=2,
            services=dict(compute=dict(primitive='R2R.Test.StreamCompute', scheduling=dict(enabled=True),
                inputs=dict(frames='observations'), outputs=dict(actions='actions'))),
            steps=[dict(step_id='activate', service='compute', request={}),
                dict(step_id='source', action='R2R.Test.StreamSource', depends_on=['activate'],
                     outputs=dict(frames='observations')),
                dict(step_id='sink', action='R2R.Test.StreamSink', params=dict(trace=str(trace)),
                     inputs=dict(actions='actions'))])
        self.call('task_register',dict(plan=plan,expected_revision=self.call('task_list')['revision']))
        sid=self.call('task_run',dict(task_id=plan['id'],expected_revision=self.call('task_list')['revision']))['session_id']
        states=[]
        deadline=time.monotonic()+25
        while time.monotonic()<deadline:
            pool=self.pool(sid)
            if pool:
                states.append(pool)
            report=self.report(sid)
            if report['summary']['status']!='RUNNING':
                break
            time.sleep(.08)
        self.assertEqual(report['summary']['status'],'COMPLETED',report)
        rows=[json.loads(line) for line in trace.read_text().splitlines()]
        self.assertEqual([row['sample_id'] for row in rows],list(range(56)))
        diagnostics=Path(tempfile.gettempdir())/(self.root.name+'.stream-pools.json')
        diagnostics.write_text(json.dumps(states,indent=2))
        self.assertGreaterEqual(len({row['pid'] for row in rows}),2,str(diagnostics))
        self.assertTrue(any(p['stream_retiring'] for p in states),states)
        shrunk=[p for p in states if p['placement_decision']=='scale_in']
        self.assertTrue(shrunk,states)
        self.assertTrue(any(sum(not m['stopped'] for m in p['members'])==1 for p in shrunk))
        self.assertTrue(all(not p['stream_fault'] for p in states))
        measured=[row for pool in states for row in pool.get('stream_routing_members',[]) if row.get('samples',0)>0]
        self.assertTrue(measured,str(diagnostics))
        self.assertTrue(any(p.get('stream_routing_policy')=='predicted_completion' for p in states))
        self.assertTrue(all(row['e2e_ms']>0 and row['processing_ms']>0 and row['overhead_ms']>=0 for row in measured))


    def test_late_joining_inference_node_is_discovered_and_reported_by_remote_aggregator(self):
        self.remote_aggregator_discovery()

    def test_remote_aggregator_discovers_coordinator_as_replica(self):
        self.remote_aggregator_discovery(coordinator_replica=True)

    def remote_aggregator_discovery(self, coordinator_replica=False):
        from test_distributed_results_e2e import Node
        from replica_stream_fixtures import primitive_sources
        sources={name.removesuffix('.py').replace('_','.') : source
                 for name,source in primitive_sources().items()}
        compute='R2R.Test.StreamCompute'
        sources[compute]=sources[compute].replace("'idle_timeout_ms': 1000", "'idle_timeout_ms': 30000")
        sources['R2R.Test.StreamSource']=sources['R2R.Test.StreamSource'].replace('time.sleep(.005 if sample < 48 else .2)',
            'time.sleep(.12)').replace('time.sleep(8)','time.sleep(2)')
        group,secret=uuid.uuid4().hex,uuid.uuid4().hex
        with ExitStack() as stack:
            listen=port()
            capabilities=['R2R.Test.StreamSource','R2R.Test.StreamSink']
            if coordinator_replica:capabilities.append(compute)
            a=self.node(stack,self.root,'discovery-coordinator',group,secret,
                capabilities,listen,primitive_sources=sources,profile_quality=.5,
                worker_pool_size=5 if coordinator_replica else 2)
            b=self.node(stack,self.root,'discovery-aggregator',group,secret,[compute],port(),
                f'tcp/127.0.0.1:{listen}',primitive_sources={compute:sources[compute]},profile_quality=1)
            wait(lambda:any(n['uuid']==b.uid and n['ready'] for n in a.api.call('list_nodes')['nodes']))
            trace=self.root/'late-join-stream.jsonl'
            plan=dict(id='late_join_stream',graph_version=2,
                services=dict(compute=dict(primitive=compute,scheduling=dict(enabled=True),
                    inputs=dict(frames='observations'),outputs=dict(actions='actions'))),
                steps=[dict(step_id='activate',service='compute',request={}),
                    dict(step_id='source',action='R2R.Test.StreamSource',depends_on=['activate'],
                        requirements=dict(uuid=a.uid),outputs=dict(frames='observations')),
                    dict(step_id='sink',action='R2R.Test.StreamSink',params=dict(trace=str(trace)),
                        requirements=dict(uuid=a.uid),inputs=dict(actions='actions'))])
            try:
                sid=a.run(plan)
            except Exception as error:
                logs='\n'.join((n.root/'daemon.log').read_text()[-16000:] for n in (a,b))
                raise AssertionError(logs) from error
            def pool():
                return next((p for p in a.api.call('scheduler_status')['replica_pools'] if p['session_id']==sid),None)
            initial=wait(lambda:(p if p and p['topology_committed'] and p['aggregator_node']==b.uid else None)
                         if (p:=pool()) else None)
            self.assertEqual(sum(not m['stopped'] for m in initial['members']),1,initial)
            wait(lambda:trace.exists() and len(trace.read_text().splitlines())>=3)
            c=a if coordinator_replica else self.node(stack,self.root,'late-inference',group,secret,[compute],port(),
                f'tcp/127.0.0.1:{listen}',primitive_sources={compute:sources[compute]},profile_quality=.9)
            states=[]
            def joined():
                p=pool()
                if p:states.append(p)
                return p if p and p['topology_committed'] and any(
                    m['node_uid']==c.uid and m['ready'] for m in p['members']) else None
            try:
                final=wait(joined,timeout=20)
            except TimeoutError as error:
                logs='\n'.join((n.root/'daemon.log').read_text()[-12000:] for n in (a,b))
                raise AssertionError(json.dumps(states[-1] if states else {})+'\n'+logs) from error
            discovery=final['stream_discoveries'][c.uid]
            self.assertEqual(discovery['status'],'ready',final)
            self.assertEqual(discovery['reporter'],b.uid,final)
            self.assertEqual(sum(m['node_uid']==c.uid and not m['stopped'] for m in final['members']),1)
            report=a.report(sid)
            self.assertEqual(report['summary']['status'],'COMPLETED',report)
            rows=[json.loads(line) for line in trace.read_text().splitlines()]
            self.assertEqual([row['sample_id'] for row in rows],list(range(56)))
            self.assertGreaterEqual(len({row['pid'] for row in rows}),2)
            self.assertTrue(all(not p['stream_fault'] for p in states))

    def test_automatic_pool_parallelism(self):
        session=self.start('Pool',[dict(step_id='a',service='compute',request=dict(delay=self.parallel_delay)),
                                   dict(step_id='b',service='compute',request=dict(delay=self.parallel_delay))])
        results=self.completed(session)
        self.assertNotEqual(results['a']['pid'],results['b']['pid'],results)
        self.assertLess(max(results['a']['started'],results['b']['started']),
                        min(results['a']['ended'],results['b']['ended']))

    def test_worker_capacity_rejection_preserves_business_result(self):
        from test_distributed_results_e2e import Node
        source=self.primitive_source('R2R.Test.Pool')
        with ExitStack() as stack:
            node=self.node(stack,self.root,'limited',uuid.uuid4().hex,uuid.uuid4().hex,
                ['R2R.Test.Pool'],port(),primitive_sources={'R2R.Test.Pool':source})
            session=node.run(dict(id='limited_pool',services=dict(compute=dict(
                primitive='R2R.Test.Pool',scheduling=dict(enabled=True))),steps=[
                dict(step_id='a',service='compute',request=dict(delay=.7)),
                dict(step_id='b',service='compute',request=dict(delay=.7))]))
            report=node.report(session)
            self.assertEqual(report['summary']['status'],'COMPLETED',report)
            self.assertEqual(report['summary']['failed_steps'],0,report)
            rejected=[e for e in report['events'] if e['status']=='SKIPPED' and
                      e.get('result',{}).get('replica_admission')=='rejected']
            self.assertTrue(rejected,report)
            self.assertIn('acquire Worker',rejected[0]['result']['reason'])

    def test_idle_pool_scale_in_preserves_minimum(self):
        session=self.start('Pool',[
            dict(step_id='a',service='compute',request=dict(delay=self.parallel_delay)),
            dict(step_id='b',service='compute',request=dict(delay=self.parallel_delay)),
            dict(step_id='gap',action='R2R.Test.Gap',params=dict(delay=3.5),depends_on=['a','b'])])
        wait(lambda: (value if value and len([m for m in value['members'] if m['ready']])==2 else None)
             if (value:=self.pool(session)) else None)
        def scaled_in():
            value=self.pool(session)
            if value and sum(not m['stopped'] for m in value['members'])==1 and any(m['stopped'] for m in value['members']):
                return value
        pool=wait(scaled_in)
        self.assertTrue(next(m for m in pool['members'] if not m['stopped'])['ready'])
        self.completed(session)

    def test_partitioned_parallelism_and_acknowledged_migration(self):
        session=self.start('Partitioned',[
            dict(step_id='a1',service='compute',affinity_key='arm-a',request=dict(delay=self.parallel_delay)),
            dict(step_id='b1',service='compute',affinity_key='arm-b',request=dict(delay=self.parallel_delay)),
            dict(step_id='gap',action='R2R.Test.Gap',params=dict(delay=2),depends_on=['a1','b1']),
            dict(step_id='a2',service='compute',affinity_key='arm-a',request={},depends_on=['gap']),
            dict(step_id='b2',service='compute',affinity_key='arm-b',request={},depends_on=['gap'])])
        def ready_to_move():
            value=self.pool(session)
            if value and len(value['shards'])==2 and all(s['version']==1 and not s['busy'] for s in value['shards']):
                return value
        pool=wait(ready_to_move)
        a=next(s for s in pool['shards'] if s['affinity_key']=='arm-a')
        target=next(m['step_id'] for m in pool['members'] if m['ready'] and m['step_id']!=a['owner'])
        command=subprocess.run([str(BUILD/'bin/r2r_cli'),'--url',
            'ws://127.0.0.1:'+str(self.config['network']['visualization']['port']),
            '--token',self.token,'scheduler','migrate',session,'compute','arm-a',target,'--json'],
            env=self.env,capture_output=True,text=True,timeout=10)
        self.assertEqual(command.returncode,0,command.stdout+command.stderr)
        migrated=json.loads(command.stdout)['data']
        self.assertEqual(migrated['epoch'],2)
        self.assertEqual(migrated['version'],1)
        results=self.completed(session)
        for key in ('a','b'):
            self.assertEqual(results[key+'1']['count'],1)
            self.assertEqual(results[key+'2']['count'],2)
        self.assertNotEqual(results['a1']['pid'],results['b1']['pid'])
        self.assertNotEqual(results['a1']['pid'],results['a2']['pid'])

    def test_partition_migration_between_authenticated_nodes(self):
        from test_distributed_results_e2e import Node
        group, secret = uuid.uuid4().hex, uuid.uuid4().hex
        sources = {name: self.primitive_source(name)
                   for name in ('R2R.Test.Partitioned', 'R2R.Test.Gap')}
        with ExitStack() as stack:
            listen = port()
            a = self.node(stack,self.root,'coordinator',group,secret,list(sources),listen,
                     primitive_sources=sources,profile_quality=1)
            b = self.node(stack,self.root,'executor',group,secret,list(sources),port(),
                     f'tcp/127.0.0.1:{listen}',primitive_sources=sources,profile_quality=.9)
            for me, peer in ((a,b),(b,a)):
                wait(lambda: any(n['uuid']==peer.uid and n['ready'] for n in me.api.call('list_nodes')['nodes']))
            session = a.run(dict(id='distributed_replicas',services=dict(compute=dict(
                primitive='R2R.Test.Partitioned',scheduling=dict(enabled=True))),steps=[
                dict(step_id='a1',service='compute',affinity_key='arm-a',request=dict(delay=1.2)),
                dict(step_id='b1',service='compute',affinity_key='arm-b',request=dict(delay=1.2)),
                dict(step_id='gap',action='R2R.Test.Gap',params=dict(delay=3),depends_on=['a1','b1']),
                dict(step_id='a2',service='compute',affinity_key='arm-a',request={},depends_on=['gap']),
                dict(step_id='b2',service='compute',affinity_key='arm-b',request={},depends_on=['gap'])]))
            def ready():
                pools=a.api.call('scheduler_status')['replica_pools']
                value=next((p for p in pools if p['session_id']==session),None)
                if not value or len(value['shards']) != 2 or not all(
                        s['version'] == 1 and not s['busy'] for s in value['shards']):
                    return None
                owner = next(s['owner'] for s in value['shards'] if s['affinity_key'] == 'arm-a')
                return value if any(m['ready'] and m['step_id'] != owner for m in value['members']) else None
            pool=wait(ready)
            shard=next(s for s in pool['shards'] if s['affinity_key']=='arm-a')
            target=next(m['step_id'] for m in pool['members'] if m['ready'] and m['step_id']!=shard['owner'])
            moved=a.api.call('scheduler_migrate',dict(session_id=session,service_id='compute',
                affinity_key='arm-a',target_replica=target))
            self.assertEqual(moved['epoch'],2)
            try:
                report=a.report(session)
            except Exception:
                (self.root/'failure-report.json').write_text(json.dumps(a.sessions.get(session,include_events=True),indent=2))
                print(json.dumps(a.sessions.get(session,include_events=True),indent=2))
                raise
            self.assertEqual(report['summary']['status'],'COMPLETED',report)
            result={e['step_id']:e['result'] for e in report['events'] if e['status']=='COMPLETED'}
            self.assertNotEqual(result['a1']['executor'],result['b1']['executor'])
            self.assertNotEqual(result['a1']['executor'],result['a2']['executor'])
            self.assertEqual(result['a2']['count'],2)
            self.assertEqual(result['b2']['count'],2)

    def test_mergeable_multi_active_convergence(self):
        session=self.start('Mergeable',[
            dict(step_id='a',service='compute',request=dict(delay=self.parallel_delay)),
            dict(step_id='b',service='compute',request=dict(delay=self.parallel_delay)),
            dict(step_id='gap',action='R2R.Test.Gap',params=dict(delay=.1),depends_on=['a','b']),
            dict(step_id='read_a',service='compute',request=dict(increment=False,delay=.4),depends_on=['gap']),
            dict(step_id='read_b',service='compute',request=dict(increment=False,delay=.4),depends_on=['gap'])])
        results=self.completed(session)
        self.assertNotEqual(results['a']['pid'],results['b']['pid'])
        self.assertNotEqual(results['read_a']['pid'],results['read_b']['pid'])
        self.assertEqual(results['read_a']['total'],2)
        self.assertEqual(results['read_b']['total'],2)


if __name__=='__main__':
    unittest.main()
