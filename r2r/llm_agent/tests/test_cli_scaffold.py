"""Actual CLI binary, offline generator/import/runtime and PTY wizard contracts.

Build r2r_cli first. Tests are skipped when no binary is available, never secretly
compile or modify the caller's project. All generated files live in temp dirs.
"""
import ast
import copy
import importlib.util
import json
import os
from pathlib import Path
import pty
import select
import subprocess
import sys
import tempfile
import time
import unittest
import yaml

ROOT = Path(__file__).resolve().parents[2]
CLI = Path(os.environ.get('R2R_TEST_CLI', ROOT/'build-e2e/bin/r2r_cli'))
RUNTIME = ROOT/'r2r_core/python_runtime'
if os.environ.get('R2R_REQUIRE_CLI_TESTS') == '1' and not CLI.is_file():
    raise RuntimeError('Build r2r_cli before running cli_operation_scaffold')
sys.path.insert(0, str(RUNTIME))


def environment():
    env=os.environ.copy()
    env.update(LD_LIBRARY_PATH=str(CLI.parent.parent/'lib')+':'+env.get('LD_LIBRARY_PATH',''),
               R2R_PYTHON_RUNTIME_DIR=str(RUNTIME),PYTHONPATH=str(RUNTIME),TERM='xterm-256color')
    return env


def load(path):
    spec=importlib.util.spec_from_file_location('_scaffold_test_'+str(time.time_ns()),path)
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    return module.UserPrimitive


class Terminal:
    def __init__(self,args,cwd):
        master,slave=pty.openpty();self.master=master;self.log=b''
        self.process=subprocess.Popen([str(CLI),*args],stdin=slave,stdout=slave,stderr=slave,
                                      cwd=cwd,env=environment(),start_new_session=True)
        os.close(slave)
    def read_until(self,text,timeout=12):
        target=text.encode();deadline=time.monotonic()+timeout
        while target not in self.log:
            if time.monotonic()>deadline:raise AssertionError('PTY timeout for '+text+'\n'+self.log.decode(errors='replace')[-3000:])
            if select.select([self.master],[],[],.1)[0]:
                try:raw=os.read(self.master,65536)
                except OSError:raw=b''
                if not raw:raise AssertionError('PTY closed: '+self.log.decode(errors='replace')[-3000:])
                self.log+=raw
    def keys(self,data):
        self.log=b'';os.write(self.master,data)
        time.sleep(.06)
    def finish(self):
        deadline=time.monotonic()+15
        while self.process.poll() is None:
            if time.monotonic()>deadline:raise AssertionError('PTY command did not exit')
            if select.select([self.master],[],[],.1)[0]:
                try:self.log+=os.read(self.master,65536)
                except OSError:pass
        return self.process.returncode
    def close(self):
        if self.process.poll() is None:self.process.kill();self.process.wait()
        os.close(self.master)


@unittest.skipUnless(CLI.is_file(), 'build r2r_cli to run real scaffold tests')
class ScaffoldTests(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory(prefix='r2r-cli-scaffold-');self.root=Path(self.temp.name)
    def tearDown(self):self.temp.cleanup()
    def cli(self,*args,ok=True):
        if args[:2] == ('new','primitive'):
            args=(*args,'--official')
            if '--author' not in args: args=(*args,'--author','tests')
        result=subprocess.run([str(CLI),*args],cwd=self.root,env=environment(),capture_output=True,text=True,timeout=20)
        if ok:self.assertEqual(result.returncode,0,result.stdout+result.stderr)
        else:self.assertNotEqual(result.returncode,0,result.stdout+result.stderr)
        return result
    def generate(self,name='R2R.Test.Generated',*flags):
        self.cli('new','primitive',name,'--dir',str(self.root),*flags)
        return self.root/(name.replace('.','_')+'.py')

    def test_default_handler_and_legacy_continuous_template(self):
        finite=self.generate('R2R.Test.Once')
        continuous=self.generate('R2R.Test.Camera','--resident','--output','frames:bytes')
        for path in (finite,continuous):ast.parse(path.read_text())
        self.assertNotIn('while not r2r.is_cancelled()',finite.read_text())
        self.assertIn('while not r2r.is_cancelled()',continuous.read_text())
        self.assertNotIn('operation_endpoint()',continuous.read_text())
        self.assertTrue(load(finite).__r2r_spec__['supports_service'])
        self.assertIn('def serve(self, request, context):', finite.read_text())
        self.assertNotIn('def execute(self):', finite.read_text())
        self.assertNotIn('import os', finite.read_text())
        self.assertNotIn('import json', finite.read_text())
        with self.assertRaisesRegex(NotImplementedError, 'implement request handler'):
            load(finite)().execute_wrapper('{}')
        self.assertTrue(load(continuous).__r2r_spec__['resident'])

    def test_operation_template_protocol_and_no_invented_success(self):
        path=self.generate('R2R.Test.Pick','--operation','--input','image:bytes','--output','commands:bytes',
                           '--arg','resources:string=operator_value','--version','2.1','--author','robot-team')
        cls=load(path);spec=cls.__r2r_spec__;source=path.read_text()
        self.assertEqual(spec['operation_protocol'],'r2r.operation.v1')
        self.assertTrue(spec['resident']);self.assertEqual(spec['version'],'2.1')
        self.assertEqual(spec['author'],'robot-team')
        self.assertIn('with self.operation_endpoint() as ops:',source)
        self.assertIn('ops.ready()',source);self.assertIn('ops.fail(request, message="TODO: implement operation")',source)
        self.assertIn('get_input_stream("image").read(',source)
        self.assertFalse(any(a['name']=='channel' for a in spec['args']))
        self.assertNotIn('resources = self.params',source)

    def test_generated_operation_executes_real_endpoint_but_reports_unimplemented(self):
        cls=load(self.generate('R2R.Test.DefaultFailure','--operation'))
        instance=cls();instance._session_id='session';instance._step_id='pick';instance.params={'channel':'demo'}
        wire=[];subscriptions={};cancelled=[False];sent=[False]
        def publish(topic,event):
            wire.append(copy.deepcopy(event))
            if event['status']=='READY' and not sent[0]:
                sent[0]=True
                cb=next(iter(subscriptions.values()))
                cb({'schema_version':'r2r.operation.v1','session_id':'session','service_id':'pick',
                    'instance_id':event['instance_id'],'request_id':'order','operation_id':'op','payload':{'target':'cup'}})
            if event['status']=='OPERATION_FAILED':cancelled[0]=True
            return True
        instance.publish=publish
        instance.subscribe=lambda t,cb:subscriptions.update({t:cb})
        instance.unsubscribe=lambda t:subscriptions.pop(t,None)
        from unittest.mock import patch
        with patch('r2r.is_cancelled',side_effect=lambda:cancelled[0]):result=instance.execute().to_dict()
        self.assertFalse(result['success']);self.assertFalse(subscriptions)
        self.assertEqual([e['status'] for e in wire][:3],['INITIALIZING','READY','OPERATION_STARTED'])
        self.assertEqual(sum(e['status']=='OPERATION_FAILED' for e in wire),1)
        self.assertFalse(any(e['status']=='OPERATION_COMPLETED' for e in wire))

    def test_operation_incompatible_flags_rejected_without_creating_file(self):
        for flags in (('--resident','--operation'),('--operation','--resident'),('--operation','--rpc-output','result:bytes'),
                      ('--operation','--rpc-input','image:bytes'),('--operation','--wait','start'),('--operation','--emit','done'),
                      ('--operation','--arg','channel:string=x')):
            self.cli('new','primitive','R2R.Test.Invalid','--dir',str(self.root),*flags,ok=False)
            self.assertFalse((self.root/'R2R_Test_Invalid.py').exists())

    def test_package_operation_and_no_overwrite(self):
        self.cli('new','primitive','R2R.Test.Package','--operation','--package','--dir',str(self.root))
        path=self.root/'R2R_Test_Package/primitive.py';cls=load(path)
        self.assertEqual(cls.__r2r_spec__['operation_protocol'],'r2r.operation.v1')
        ast.parse(path.read_text());before=path.read_bytes()
        self.cli('new','primitive','R2R.Test.Package','--operation','--package','--dir',str(self.root),ok=False)
        self.assertEqual(path.read_bytes(),before)

    def test_operation_task_does_not_generate_control_wiring(self):
        self.cli('new','task','--id','orders','--operations','--step','pick:R2R.Test.Pick',
                 '--step','pack:R2R.Test.Pack','--param','pick:mode=careful','--out-dir',str(self.root))
        task=yaml.safe_load((self.root/'orders_tasks.yaml').read_text())['tasks'][0]
        self.assertEqual(task['operations']['steps'],['pick','pack'])
        self.assertNotIn('roles',task)
        self.assertTrue(all('role' not in s and 'waits' not in s for s in task['steps']))
        self.assertNotIn('OperationPipeline',str(task));self.assertNotIn('operation_requests',str(task))
        self.assertEqual(task['steps'][0]['params'],{'mode':'careful'})
        self.cli('new','task','--id','finite','--step','a:R2R.Test.Once','--out-dir',str(self.root))
        self.assertIn('roles',yaml.safe_load((self.root/'finite_tasks.yaml').read_text())['tasks'][0])

    def test_invalid_operation_task_does_not_silently_drop_waits_or_roles(self):
        for flags in (('--wait','a:start=a'),('--param','a:channel=wrong')):
            self.cli('new','task','--id','invalid','--operations','--step','a:R2R.Test.Pick',*flags,
                     '--out-dir',str(self.root),ok=False)
        self.cli('new','task','--id','invalid','--operations','--step','a:R2R.Test.Pick:custom',
                 '--out-dir',str(self.root),ok=False)
        self.assertFalse((self.root/'invalid_tasks.yaml').exists())

    def test_tui_shows_and_saves_author_qualified_id(self):
        terminal=Terminal(['new','primitive','--author','acme','--dir',str(self.root)],self.root)
        try:
            terminal.read_until('执行模式');terminal.keys(b'\r');terminal.read_until('原语 ID')
            terminal.keys(b'R2R.Test.Authored\r');terminal.read_until('R2R.Test.Authored__acme')
            terminal.keys(b's');self.assertEqual(terminal.finish(),0,terminal.log.decode(errors='replace'))
        finally:terminal.close()
        path=self.root/'R2R_Test_Authored__acme.py'
        self.assertEqual(load(path).__r2r_spec__['id'],'R2R.Test.Authored__acme')
        self.assertEqual(load(path).__r2r_spec__['author'],'acme')

    def test_tui_new_primitive_cycles_all_three_modes(self):
        terminal=Terminal(['new','primitive','--official','--author','tests','--dir',str(self.root)],self.root)
        try:
            terminal.read_until('执行模式');terminal.keys(b'\r');terminal.read_until('原语 ID')
            terminal.keys(b'R2R.Test.Wizard\r');terminal.read_until('执行模式')
            for _ in range(8):terminal.keys(b'\x1b[B')
            terminal.keys(b' ');terminal.read_until('持续采集/发布')
            terminal.keys(b' ');terminal.read_until('常驻操作 (r2r.operation.v1)')
            terminal.keys(b' ');terminal.read_until('一次性')
            terminal.keys(b' ');terminal.read_until('持续采集/发布')
            terminal.keys(b' ');terminal.read_until('常驻操作 (r2r.operation.v1)')
            terminal.keys(b's');self.assertEqual(terminal.finish(),0,terminal.log.decode(errors='replace'))
        finally:terminal.close()
        self.assertEqual(load(self.root/'R2R_Test_Wizard.py').__r2r_spec__['operation_protocol'],'r2r.operation.v1')

    def test_service_edit_preserves_request_config_and_result_contracts(self):
        path = self.generate('R2R.Test.ServiceEdit', '--service')
        before = load(path).__r2r_spec__
        body = path.read_text().split('class R2R_Test_ServiceEdit')[1]
        terminal = Terminal(['edit','primitive',str(path)], self.root)
        try:
            terminal.read_until('执行模式')
            terminal.keys(b's')
            self.assertEqual(terminal.finish(), 0, terminal.log.decode(errors='replace'))
        finally:
            terminal.close()
        after = load(path).__r2r_spec__
        for field in ('config_schema','request_schema','result_channels'):
            self.assertEqual(before[field], after[field])
        self.assertEqual(path.read_text().split('class R2R_Test_ServiceEdit')[1], body)

    def test_edit_preserves_protocol_body_metadata_and_locks_lifecycle(self):
        for protocol,resident in (('r2r.operation.v1',True),('r2r.operation.v1',False),('r2r.operation.v9',False)):
            path=self.generate('R2R.Test.Edit','--operation','--version','1.2','--author','writer','--force')
            source=path.read_text().replace('r2r.operation.v1',protocol)
            if not resident:source=source.replace('        "resident": True,\n','')
            path.write_text(source)
            body=source[source.index('class R2R_Test_Edit'):]
            terminal=Terminal(['edit','primitive',str(path)],self.root)
            try:
                terminal.read_until('执行模式');terminal.read_until('[只读]')
                for _ in range(2):terminal.keys(b'\x1b[B')
                terminal.keys(b'\r');terminal.read_until('摘要')
                terminal.keys(b' revised\r');terminal.read_until('执行模式')
                for _ in range(6):terminal.keys(b'\x1b[B')
                terminal.keys(b' ');terminal.read_until(protocol)
                terminal.keys(b'\r');terminal.read_until(protocol)
                terminal.keys(b's');self.assertEqual(terminal.finish(),0,terminal.log.decode(errors='replace'))
            finally:terminal.close()
            self.assertEqual(path.read_text()[path.read_text().index('class R2R_Test_Edit'):],body)
            spec=load(path).__r2r_spec__
            self.assertEqual(spec['operation_protocol'],protocol)
            self.assertEqual(spec.get('resident',False),resident)
            self.assertEqual(spec['version'],'1.2');self.assertEqual(spec['author'],'writer')
            self.assertTrue(spec['summary'].endswith(' revised'))

    def test_tui_task_mode_generates_operations_without_role_or_waits(self):
        self.generate('R2R.Test.WizardAction','--operation')
        terminal=Terminal(['new','task','--id','wizard_task','--operations',
                           '--primitives-dir',str(self.root),'--out-dir',str(self.root)],self.root)
        try:
            terminal.read_until('常驻操作 (operations)')
            terminal.keys(b'\x1b[B');terminal.keys(b'\x1b[B');terminal.keys(b'\r')
            terminal.read_until('新增步骤');terminal.keys(b'\r');terminal.read_until('选择原语')
            terminal.keys(b'\r');terminal.read_until('operations 不使用')
            terminal.keys(b'q');terminal.read_until('步骤列表')
            terminal.keys(b'q');terminal.read_until('任务模式')
            terminal.keys(b's');self.assertEqual(terminal.finish(),0,terminal.log.decode(errors='replace'))
        finally:terminal.close()
        task=yaml.safe_load((self.root/'wizard_task_tasks.yaml').read_text())['tasks'][0]
        self.assertEqual(task['operations']['steps'],['step1'])
        self.assertNotIn('roles',task);self.assertNotIn('role',task['steps'][0])

    def test_edit_package_body_keeps_protocol_and_exact_business_source(self):
        self.cli('new','primitive','R2R.Test.EditPackage','--operation','--package','--dir',str(self.root))
        path=self.root/'R2R_Test_EditPackage/primitive.py';before=path.read_text()
        body=before[before.index('class R2R_Test_EditPackage'):]
        terminal=Terminal(['edit','primitive',str(path)],self.root)
        try:
            terminal.read_until('[只读]');terminal.keys(b's')
            self.assertEqual(terminal.finish(),0,terminal.log.decode(errors='replace'))
        finally:terminal.close()
        self.assertEqual(load(path).__r2r_spec__['operation_protocol'],'r2r.operation.v1')
        self.assertEqual(path.read_text()[path.read_text().index('class R2R_Test_EditPackage'):],body)

    def test_generated_initialization_failure_never_reports_ready(self):
        path=self.generate('R2R.Test.InitFailure','--operation')
        src=path.read_text().replace('resources = {}  # 替换为真实资源对象',
                                    'raise RuntimeError("fixture init failure")')
        path.write_text(src);cls=load(path)
        instance=cls();instance._session_id='session';instance._step_id='action';instance.params={'channel':'test'}
        wire=[];unsub=[]
        instance.publish=lambda t,e:wire.append(e) or True
        instance.subscribe=lambda *a:None
        instance.unsubscribe=lambda t:unsub.append(t)
        from unittest.mock import patch
        with patch('r2r.is_cancelled',return_value=False),self.assertRaises(RuntimeError):instance.execute()
        self.assertNotIn('READY',[e['status'] for e in wire])
        self.assertIn('FAULT',[e['status'] for e in wire]);self.assertEqual(len(unsub),1)

    def test_help_explains_distinct_operation_and_continuous_modes(self):
        text=self.cli('new','primitive','--help').stdout
        self.assertIn('--operation',text);self.assertIn('持续采集/发布',text)
        self.assertIn('--operations',self.cli('new','task','--help').stdout)


if __name__=='__main__':unittest.main()
