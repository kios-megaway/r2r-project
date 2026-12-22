import copy
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import yaml

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from flow_assets import (canonical_bytes, digest, make_lock, verify_lock, prepare_plan,
                         load_flow, strict_yaml, strict_json, write_new, read_file, contract)
from episodes import from_session_report


def fixture():
    plan = {'id': 'demo', 'steps': [{'step_id': 'act', 'action': 'R2R.Test.Action', 'params': {'x': 2}}]}
    catalog = [{'id': 'R2R.Test.Action', 'spec_declared': True, 'args': [
        {'name': 'x', 'type': 'int', 'required': False, 'default': 1},
        {'name': 'enabled', 'type': 'bool', 'required': False, 'default': True}],
        'inputs': [], 'outputs': [], 'resident': False}]
    return plan, catalog


class FlowAssetTests(unittest.TestCase):
    def test_committed_cross_language_golden_vectors(self):
        golden=json.loads((Path(__file__).parent/'fixtures/flow-assets-v1.json').read_text())
        for vector in golden['vectors']:
            self.assertEqual(canonical_bytes(vector['value']).hex(),vector['canonical_hex'])
            self.assertEqual(digest(vector['value']),vector['sha256'])
        self.assertEqual(verify_lock(golden['lock']),golden['executable']['metadata']['flow_ref'])

    def test_freeze_defaults_without_mutating_author_and_roundtrip(self):
        plan, catalog = fixture(); original = copy.deepcopy(plan)
        lock = make_lock(plan, 'demo-flow', catalog)
        self.assertEqual(plan, original)
        self.assertTrue(lock['plan']['steps'][0]['params']['enabled'])
        self.assertEqual(verify_lock(strict_json(json.dumps(lock).encode()))['revision'], lock['revision'])
        executable = prepare_plan(lock, 'run-1')
        self.assertEqual(executable['metadata']['context_id'], 'run-1')
        self.assertEqual(executable['metadata']['flow_ref']['revision'], lock['revision'])
        self.assertNotIn('metadata', lock['plan'])

    def test_revision_ignores_context_and_object_order_not_params_criteria_array_order(self):
        p, c = fixture(); base = make_lock(p, 'demo', c)['revision']
        p['metadata'] = {'context_id': 'runtime-only'}
        self.assertEqual(make_lock(p, 'demo', c)['revision'], base)
        p['steps'][0]['params']['x'] = 3
        self.assertNotEqual(make_lock(p, 'demo', c)['revision'], base)
        self.assertNotEqual(digest([1, 2]), digest([2, 1]))
        self.assertEqual(digest({'a':1,'b':2}),digest({'b':2,'a':1}))
        self.assertNotEqual(digest(1),digest(1.0))
        self.assertNotEqual(digest(-0.0),digest(0.0))

    def test_tampered_content_reference_and_unfrozen_defaults_rejected(self):
        p, c = fixture(); lock = make_lock(p, 'demo', c)
        lock['plan']['steps'][0]['params']['x'] = 9
        with self.assertRaises(ValueError): verify_lock(lock)
        lock['revision'] = digest({k:v for k,v in lock.items() if k!='revision'})
        verify_lock(lock)  # A NEW self-consistent revision is content, not authorization.
        del lock['plan']['steps'][0]['params']['enabled']
        lock['revision'] = digest({k:v for k,v in lock.items() if k!='revision'})
        with self.assertRaises(ValueError): verify_lock(lock)

    def test_missing_duplicate_or_undeclared_catalog_rejected(self):
        p, c = fixture()
        for bad in ([], c+c, [dict(c[0],spec_declared=False)]):
            with self.assertRaises(ValueError): make_lock(p,'demo',bad)

    def test_catalog_author_and_summary_not_executable_but_defaults_are(self):
        p,c=fixture();base=make_lock(p,'demo',c)['revision']
        c[0].update(author='New author',summary='Human docs')
        self.assertEqual(make_lock(p,'demo',c)['revision'],base)
        c[0]['args'][1]['default']=False
        self.assertNotEqual(make_lock(p,'demo',c)['revision'],base)

    def test_unknown_task_fields_retained_not_silently_discarded(self):
        p,c=fixture();base=make_lock(p,'demo',c)['revision']
        p['some_future_contract']={'value':'kept'}
        lock=make_lock(p,'demo',c)
        self.assertEqual(lock['plan']['some_future_contract'],{'value':'kept'})
        self.assertNotEqual(lock['revision'],base)

    def test_yaml_extensions_and_non_json_scalars_rejected(self):
        for raw in (b'a: 1\na: 2',b'a: &x [1]\nb: *x',b'a: !!str value',b'a: .nan',
                    b'a: 2026-09-17',b'1: value',b'a: x\n---\nb: y',b'a: 9007199254740992'):
            with self.subTest(raw=raw), self.assertRaises((ValueError, yaml.YAMLError)):
                strict_yaml(raw)
        self.assertEqual(strict_yaml(b'name: "true"\nvalue: 1.5'),{'name':'true','value':1.5})

    def test_json_nonfinite_duplicate_large_and_deep_rejected(self):
        for raw in (b'{"a":1,"a":2}',b'{"a":NaN}',b'{"a":9007199254740992}'):
            with self.assertRaises(ValueError): strict_json(raw)
        for val in (math.inf,float('nan'),{'key': 'x'*1048576},set([1])):
            with self.assertRaises(ValueError): canonical_bytes(val)
        deep=None
        for _ in range(50):deep=[deep]
        with self.assertRaises(ValueError):canonical_bytes(deep)

    def test_secrets_internal_fields_and_credential_urls_rejected(self):
        p,c=fixture()
        for values in ({'api_key':'secret'}, {'password':'secret'}, {'__goal_kind':'hidden'},
                       {'url':'https://user:secret@host'}, {'url':'https://host/?token=secret'}):
            bad=copy.deepcopy(p);bad['steps'][0]['params'].update(values)
            with self.assertRaises(ValueError):make_lock(bad,'demo',c)
        p['steps'][0]['params']['endpoint_profile']='safe-runtime-profile'
        verify_lock(make_lock(p,'demo',c))

    def test_credential_defaults_are_rejected_before_any_file_is_published(self):
        p,c=fixture()
        c[0]['args'].append({'name':'api_key','type':'string','default':'fixture-secret'})
        with self.assertRaises(ValueError):make_lock(p,'demo',c)
        # Even an unused evaluator contract must never export a secret default.
        p,c=fixture();p['steps'][0]['milestone']={'criteria':[]}
        c.append(dict(c[0],id='R2R.VLM.Milestone',args=[{'name':'password','default':'fixture-secret'}]))
        with self.assertRaises(ValueError):make_lock(p,'demo',c)

    def test_flow_first_version_rejects_unsupported_control_shapes(self):
        p,c=fixture()
        for key,val in (('foreach',{}),('loop',2),('race',True),('task','other'),('role','remote')):
            bad=copy.deepcopy(p);bad['steps'][0][key]=val
            with self.assertRaises(ValueError):make_lock(bad,'demo',c)
        for changes in ({'reinject':True},{'roles':[{'id':'remote'}]}):
            with self.assertRaises(ValueError):make_lock(dict(p,**changes),'demo',c)

    def test_milestone_capability_is_part_of_closure(self):
        p,c=fixture();p['steps'][0]['milestone']={'criteria':[{'id':'held','description':'object held'}]}
        with self.assertRaises(ValueError):make_lock(p,'demo',c)
        c.append(dict(c[0],id='R2R.VLM.Milestone',args=[]))
        lock=make_lock(p,'demo',c)
        self.assertIn('R2R.VLM.Milestone',lock['capabilities'])
        p['steps'][0]['milestone']['criteria'][0]['description']='different standard'
        self.assertNotEqual(make_lock(p,'demo',c)['revision'],lock['revision'])

    def test_descriptor_source_provenance_and_comments(self):
        p,c=fixture()
        with tempfile.TemporaryDirectory() as folder:
            root=Path(folder)
            (root/'flow.yaml').write_text('schema_version: r2r.flow.v1\nid: demo\ntask: {file: tasks.yaml, id: demo}\n')
            (root/'tasks.yaml').write_text(json.dumps({'tasks':[p]}))
            a,sa=load_flow(root/'flow.yaml',c)
            (root/'tasks.yaml').write_text('# added comment\n'+(root/'tasks.yaml').read_text())
            b,sb=load_flow(root/'flow.yaml',c)
            self.assertEqual(a['revision'],b['revision'])
            self.assertNotEqual(sa['task_yaml_sha256'],sb['task_yaml_sha256'])

    def test_path_traversal_symlink_and_unknown_entry_rejected(self):
        p,c=fixture()
        with tempfile.TemporaryDirectory() as folder:
            root=Path(folder);task=root/'tasks.yaml';task.write_text(json.dumps({'tasks':[p]}))
            (root/'alias.yaml').symlink_to(task)
            with self.assertRaises(OSError):read_file(root/'alias.yaml')
            (root/'aliasdir').symlink_to(root,target_is_directory=True)
            with self.assertRaises(OSError):read_file(root/'aliasdir/tasks.yaml')
            for filename,entry in (('../tasks.yaml','demo'),('/etc/passwd','demo'),('tasks.yaml','absent')):
                flow=root/'flow.yaml';flow.write_text(json.dumps({'schema_version':'r2r.flow.v1','id':'demo','task':{'file':filename,'id':entry}}))
                with self.assertRaises(ValueError):load_flow(flow,c)

    def test_atomic_output_does_not_overwrite_or_leave_partial_file(self):
        with tempfile.TemporaryDirectory() as folder:
            root=Path(folder);path=root/'lock.json'
            write_new(path,{'ok':True})
            before=path.read_bytes()
            with self.assertRaises(FileExistsError):write_new(path,{'ok':False})
            self.assertEqual(path.read_bytes(),before)
            self.assertEqual(path.stat().st_mode & 0o777,0o444)
            self.assertFalse(list(root.glob('.r2r-flow-*')))

    def test_cli_lock_verify_plan_no_robot_contact(self):
        p,c=fixture()
        with tempfile.TemporaryDirectory() as folder:
            root=Path(folder);script=Path(__file__).resolve().parents[1]/'flow_assets.py'
            (root/'flow.yaml').write_text('schema_version: r2r.flow.v1\nid: demo\ntask: {file: tasks.yaml, id: demo}\n')
            (root/'tasks.yaml').write_text(json.dumps({'tasks':[p]}));(root/'catalog.json').write_text(json.dumps({'primitives':c}))
            cmd=[sys.executable,str(script)]
            subprocess.run(cmd+['lock','--flow',str(root/'flow.yaml'),'--catalog',str(root/'catalog.json'),'--output',str(root/'lock.json')],check=True,capture_output=True)
            subprocess.run(cmd+['verify',str(root/'lock.json')],check=True,capture_output=True)
            subprocess.run(cmd+['plan',str(root/'lock.json'),'--output',str(root/'plan.json'),'--context-id','test'],check=True,capture_output=True)
            executable=json.loads((root/'plan.json').read_text())
            self.assertEqual(executable['metadata']['context_id'],'test')

    def test_episode_flow_attribution_is_explicit_and_session_bound(self):
        p,c=fixture();ref=verify_lock(make_lock(p,'demo',c))
        report={'summary':{'session_id':'session','status':'COMPLETED','flow_ref':ref},'events':[]}
        ep=from_session_report(report)[0]
        self.assertEqual(ep['flow_ref'],ref)
        self.assertEqual(ep['learning']['eligibility'],'diagnostic_only')
        del report['summary']['flow_ref']
        self.assertIsNone(from_session_report(report)[0]['flow_ref'])



class OperationsFlowTests(unittest.TestCase):
    def fixture(self):
        return json.loads((Path(__file__).parent/'fixtures/flow-operations-v1.json').read_text())

    def test_shared_lowering_fixture_and_default_stability(self):
        from task_operations import expand_operations
        f = self.fixture()
        self.assertEqual(expand_operations(f['lock']['plan']), f['expanded'])
        self.assertEqual(make_lock(f['author'], 'operations-demo', f['catalog']), f['lock'])
        self.assertEqual(verify_lock(f['lock']), f['executable']['metadata']['flow_ref'])
        plan = copy.deepcopy(f['author'])
        plan['operations']['ready_timeout_ms'] = 30000
        plan['operations']['steps'][1] = {'step_id': 'pack'}
        plan['metadata'] = {'context_id': 'another-session'}
        self.assertEqual(make_lock(plan, 'operations-demo', f['catalog']), f['lock'])
        self.assertNotIn('channel', f['lock']['plan']['steps'][1]['params'])

    def test_expansion_and_contract_tampering_even_after_rehash(self):
        from flow_assets import COMPILER_CONTRACT
        f = self.fixture()
        for field, value in [('expanded_digest', '0'*64), ('compiler_contract', COMPILER_CONTRACT)]:
            lock = copy.deepcopy(f['lock']); lock[field] = value
            lock['revision'] = digest({k:v for k,v in lock.items() if k != 'revision'})
            with self.assertRaises(ValueError): verify_lock(lock)

    def test_sequence_criteria_timeout_and_builtin_change_revision(self):
        f = self.fixture()
        for mutation in ('sequence', 'criteria', 'timeout', 'builtin'):
            plan, catalog = copy.deepcopy(f['author']), copy.deepcopy(f['catalog'])
            if mutation == 'sequence': plan['operations']['steps'].reverse()
            elif mutation == 'criteria': plan['steps'][2]['params']['milestone']['criteria'][0]['description'] = 'new criterion'
            elif mutation == 'timeout': plan['operations']['operation_timeout_ms'] = 12000
            else: catalog[-1]['args'][2]['default'] = False
            self.assertNotEqual(make_lock(plan, 'operations-demo', catalog)['revision'], f['lock']['revision'])

    def test_invalid_author_operations_rejected(self):
        f = self.fixture()
        for mutation in ('channel', 'collision', 'shared', 'missing', 'timeout', 'option', 'finite'):
            plan = copy.deepcopy(f['author'])
            if mutation == 'channel': plan['steps'][1]['params']['channel'] = 'manual'
            elif mutation == 'collision': plan['steps'][0]['step_id'] = 'r2r_task_service'
            elif mutation == 'shared': plan['operations']['steps'].append('pick')
            elif mutation == 'missing': plan['operations']['steps'].append('absent')
            elif mutation == 'timeout': plan['operations']['ready_timeout_ms'] = True
            elif mutation == 'option': plan['operations']['retry'] = 2
            else: plan['steps'][1]['background'] = False
            with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                make_lock(plan, 'operations-demo', f['catalog'])
        with self.assertRaises(ValueError): make_lock(f['author'], 'demo', f['catalog'][:-1])

if __name__=='__main__':unittest.main()
