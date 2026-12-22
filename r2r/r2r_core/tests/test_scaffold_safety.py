"""Scaffold safety and project integration against the real offline CLI."""
import importlib.util
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import yaml

from test_resource_scaffold import Terminal

ROOT = Path(__file__).resolve().parents[2]
CLI = Path(os.environ.get('R2R_TEST_CLI', ROOT/'build/bin/r2r_cli')).resolve()
RUNTIME = ROOT/'r2r_core/python_runtime'


class ScaffoldSafetyTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='r2r-scaffold-safety-')
        self.root = Path(self.temp.name)
        self.env = dict(os.environ, LD_LIBRARY_PATH=str(CLI.parent.parent/'lib')+':'+os.environ.get('LD_LIBRARY_PATH',''),
                        PYTHONPATH=str(RUNTIME), R2R_PYTHON_RUNTIME_DIR=str(RUNTIME), TERM='xterm-256color')

    def tearDown(self):
        self.temp.cleanup()

    def cli(self, *args, ok=True, cwd=None):
        result = subprocess.run([str(CLI), *map(str, args)], cwd=cwd or self.root, env=self.env,
                                text=True, capture_output=True, timeout=120 if args and args[0] == 'build' else 30)
        if ok:
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout+result.stderr)
        return result

    def primitive(self, name, *args, **kwargs):
        return self.cli('new', 'primitive', 'R2R.Audit.'+name, '--official', '--author', 'audit', *args, **kwargs)

    def save_project(self, project):
        terminal = Terminal(['project','edit',project], self.root, self.env)
        try:
            terminal.read_until('工程目录')
            terminal.keys(b's')
            self.assertEqual(terminal.finish(), 0, terminal.log.decode(errors='replace'))
        finally:
            terminal.close()

    def test_invalid_models_are_rejected_before_creating_files(self):
        for i, model in enumerate(('Unitree/', '/G1', 'Unitree/G1/extra', ' Unitree', ',', 'Unitree/G1,')):
            with self.subTest(model=model):
                dest = self.root / str(i)
                self.primitive('BadModel', '--compatible', model, '--dir', dest, ok=False)
                self.assertFalse((dest / 'R2R_Audit_BadModel.py').exists())
        project = self.root / 'invalid-model-project'
        self.cli('project', 'create', project, '--product', 'G1', ok=False)
        self.assertFalse((project / 'project.yaml').exists())

    def test_shell_characters_in_paths_are_literal(self):
        dest = self.root/'path$(touch sentinel)'
        self.primitive('Path','--dir',dest)
        self.assertTrue((dest/'R2R_Audit_Path.py').is_file())
        self.assertFalse((self.root/'sentinel').exists())

    def test_failed_force_keeps_original_file_and_package(self):
        for package in (False,True):
            dest = self.root/('package' if package else 'single')
            options = ['--package'] if package else []
            self.primitive('Safe',*options,'--dir',dest)
            source = dest/'R2R_Audit_Safe'/'primitive.py' if package else dest/'R2R_Audit_Safe.py'
            original = source.read_bytes()
            self.primitive('Safe',*options,'--dir',dest,'--force','--arg','value:any=(',ok=False)
            self.assertEqual(source.read_bytes(),original)

    def test_editor_preserves_custom_config_and_all_capability_forms(self):
        project = self.root/'project'
        self.cli('project','create',project,'--interface-ip','127.0.0.1')
        self.primitive('File','--dir',project/'primitives/python')
        self.primitive('Package','--package','--dir',project/'primitives/python')
        self.primitive('Native','--lang','cpp','--dir',project/'primitives/cpp')
        sdk = self.root/'sdk'
        shutil.copytree(ROOT/'cpp_sdk/include',sdk/'include')
        shutil.copytree(ROOT/'cpp_sdk/cmake',sdk/'lib/cmake/R2RPrimitiveSDK')
        shutil.copytree(CLI.parent.parent/'sdk/include/nlohmann',sdk/'include/nlohmann')
        native = project/'primitives/cpp/R2R_Audit_Native'
        self.cli('build',native,'--sdk',sdk)
        self.assertTrue((native/'lib/primitive.so').is_file())
        self.assertTrue((native/'native-build.json').is_file())
        node = project/'config/node.yaml'
        data = yaml.safe_load(node.read_text())
        data['network']['link_monitor'] = {'enabled':False}
        data['network']['file_transfer'] = {'window':4}
        data['network']['zenoh']['mode'] = 'client'
        data['network']['zenoh']['connect'] = ['tcp/127.0.0.1:7448']
        data['custom_extension'] = {'keep':True}
        node.write_text(yaml.safe_dump(data))
        manifest = project/'config/manifest.yaml'
        existing = {'id':'R2R.Custom.Remote','description':'keep me','implementations':[{'name':'special','driver':'cpp'}]}
        data = yaml.safe_load(manifest.read_text())
        data['capabilities'] = [existing]
        data['custom_field'] = {'keep':True}
        manifest.write_text(yaml.safe_dump(data))
        metadata = project/'project.yaml'
        data = yaml.safe_load(metadata.read_text()); data['custom_metadata'] = {'keep':True}
        metadata.write_text(yaml.safe_dump(data, sort_keys=False))
        self.save_project(project)
        data = yaml.safe_load(node.read_text())
        self.assertEqual(data['network']['link_monitor'], {'enabled':False})
        self.assertEqual(data['network']['file_transfer'], {'window':4})
        self.assertEqual(data['network']['zenoh']['mode'], 'client')
        self.assertEqual(data['custom_extension'], {'keep':True})
        data = yaml.safe_load(manifest.read_text())
        caps = {cap['id']:cap for cap in data['capabilities']}
        self.assertEqual(caps['R2R.Custom.Remote'], existing)
        self.assertEqual(caps['R2R.Audit.Native']['implementations'][0]['driver'],'cpp')
        self.assertIn('R2R.Audit.Package',caps)
        self.assertIn('R2R.Audit.File',caps)
        self.assertEqual(data['custom_field'], {'keep':True})
        self.assertEqual(yaml.safe_load(metadata.read_text())['custom_metadata'], {'keep':True})
        before = {p:p.read_text() for p in (node,manifest,metadata)}
        self.save_project(project)
        self.assertEqual({p:p.read_text() for p in before}, before)

    def test_project_editor_keeps_coinstalled_versions_under_one_capability(self):
        project=self.root/'project'
        self.cli('project','create',project,'--interface-ip','127.0.0.1')
        self.primitive('Releases','--dir',self.root/'source','--version','1.0.0')
        source=self.root/'source/R2R_Audit_Releases.py'
        self.cli('install',source,'--dir',project/'primitives/python')
        source.write_text(source.read_text().replace('1.0.0','2.0.0'))
        self.cli('install',source,'--dir',project/'primitives/python')
        self.save_project(project)
        manifest=yaml.safe_load((project/'config/manifest.yaml').read_text())
        identities=[cap['id'] for cap in manifest['capabilities']]
        self.assertEqual(identities.count('R2R.Audit.Releases'),1)
        self.assertFalse(any('@' in identity for identity in identities))

    def test_project_cli_registers_primitives_and_task_sources_from_subdirectories(self):
        project=self.root/'project'
        self.cli('project','create',project,'--interface-ip','127.0.0.1')
        self.primitive('Local',cwd=project/'logs')
        self.assertTrue((project/'primitives/python/R2R_Audit_Local.py').exists())
        self.cli('new','task','--id','local','--step','s1:R2R.Audit.Local',cwd=project/'logs')
        config=yaml.safe_load((project/'config/node.yaml').read_text())
        self.assertNotIn('config_path',config['tasks'])
        self.assertEqual(config['tasks']['config_paths'],['tasks.yaml','local_tasks.yaml'])
        manifest=yaml.safe_load((project/'config/manifest.yaml').read_text())
        self.assertIn('R2R.Audit.Local',[row['id'] for row in manifest['capabilities']])
        self.cli('lint','--config',project/'config/node.yaml')
        self.cli('new','task','--id','local','--step','s1:R2R.Audit.Local','--force',cwd=project)
        self.assertEqual(yaml.safe_load((project/'config/node.yaml').read_text())['tasks']['config_paths'],config['tasks']['config_paths'])

    def test_python_cpp_share_defaults_and_metadata(self):
        args=['--arg','enabled:bool=yes','--arg','items:array=[true,null,{"a":1}]',
              '--arg','options:object={"url":"tcp://host:7447","nested":{"x":true}}:settings',
              '--arg','scale:float=1E3','--arg',"legacy:object={'flag': True, 'empty': None}",
              '--arg','mode:int=2','--enum','mode=1,2,3','--compatible','Unitree/G1,AgileX',
              '--node-req','type=Humanoid','--cost','0.25',
              '--input','image:bytes','--output','result:bytes','--wait','start','--emit','done']
        specs=[]
        for lang in ('python','cpp'):
            dest=self.root/lang
            self.primitive('Defaults','--lang',lang,'--dir',dest,*args)
            if lang=='cpp':
                spec=yaml.safe_load((dest/'R2R_Audit_Defaults/r2r_package.yaml').read_text())
            else:
                sys.path.insert(0,str(RUNTIME))
                loader=importlib.util.spec_from_file_location('_audit_defaults',dest/'R2R_Audit_Defaults.py')
                module=importlib.util.module_from_spec(loader);loader.loader.exec_module(module)
                spec=module.UserPrimitive.__r2r_spec__
            specs.append(spec)
        for key in ('args','cost','compatible','node_requirements','inputs','outputs','waits','emits'):
            self.assertEqual(specs[0][key],specs[1][key])
        defaults={arg['name']:arg['default'] for arg in specs[0]['args']}
        self.assertEqual(defaults['options']['url'],'tcp://host:7447')
        self.assertEqual(defaults['scale'],1000.0)
        self.assertEqual(defaults['legacy'],{'flag':True,'empty':None})
        self.assertEqual(defaults['items'],[True,None,{'a':1}])

    def test_invalid_defaults_and_cost_fail_before_any_source_is_created(self):
        cases=[['--arg','flag:bool=typo'],['--cost','oops'],['--cost','0.5oops'],
               ['--arg','value:float=nan'],['--arg','value:float=inf'],['--arg','value:array={}'],
               ['--arg','value:any=not_a_literal'],['--arg','options:object={broken'],
               ['--service','--operation'],['--operation','--service'],
               ['--resident','--operation'],['--resident','--service']]
        for lang in ('python','cpp'):
            for index,options in enumerate(cases):
                dest=self.root/f'{lang}-{index}'
                self.primitive('Invalid','--lang',lang,'--dir',dest,*options,ok=False)
                self.assertFalse(any(dest.glob('R2R*')))

    def test_self_dependency_and_empty_waits_are_rejected(self):
        for dependency in ('s1:start=s1.done','s1:start=s1','s1:start=','s1:=s1'):
            self.cli('new','task','--id','cycle','--step','s1:R2R.Audit.X','--wait',dependency,ok=False)
        self.assertFalse((self.root/'cycle_tasks.yaml').exists())

    def test_cpp_modes_build_with_matching_lifecycle_and_safe_failure(self):
        sdk=self.root/'sdk'
        shutil.copytree(ROOT/'cpp_sdk/include',sdk/'include')
        shutil.copytree(ROOT/'cpp_sdk/cmake',sdk/'lib/cmake/R2RPrimitiveSDK')
        shutil.copytree(CLI.parent.parent/'sdk/include/nlohmann',sdk/'include/nlohmann')
        for name,options in [('Once',[]),('Continuous',['--resident']),('Operation',['--operation']),('Service',['--service'])]:
            self.primitive(name,'--lang','cpp','--dir',self.root/'native',*options)
            source=self.root/'native'/('R2R_Audit_'+name)
            text=(source/'primitive.cpp').read_text()
            self.assertNotIn('"hello"',text)
            if name=='Continuous':
                self.assertIn('while (!ctx.cancelled())',text)
                self.assertIn('sleep_for',text)
            else:
                self.assertIn('serve(',text)
                self.assertIn('throw std::runtime_error',text)
            self.cli('build',source,'--sdk',sdk)
            self.assertTrue((source/'lib/primitive.so').is_file())


    def test_parallel_generation_has_isolated_validation_and_complete_registration(self):
        from concurrent.futures import ThreadPoolExecutor
        project=self.root/'project'
        self.cli('project','create',project,'--interface-ip','127.0.0.1')
        def generate(index):
            self.primitive('Parallel'+str(index),cwd=project/'logs')
            self.cli('new','task','--id','parallel'+str(index),'--step','s1:R2R.Audit.Parallel'+str(index),cwd=project/'logs')
        with ThreadPoolExecutor(max_workers=6) as pool:
            list(pool.map(generate,range(8)))
        config=yaml.safe_load((project/'config/node.yaml').read_text())
        self.assertEqual(len(config['tasks']['config_paths']),9)
        manifest=yaml.safe_load((project/'config/manifest.yaml').read_text())
        self.assertEqual(len(manifest['capabilities']),8)
        self.cli('lint','--config',project/'config/node.yaml')

    def test_duplicate_task_registration_rolls_back_new_or_overwritten_source(self):
        project=self.root/'project'
        self.cli('project','create',project,'--interface-ip','127.0.0.1')
        original=project/'config/tasks.yaml'
        original.write_text('tasks:\n  - id: duplicate\n    type: graph\n    steps: []\n')
        target=project/'config/duplicate_tasks.yaml'
        config=(project/'config/node.yaml').read_bytes()
        for existing in (False,True):
            if existing: target.write_text('# existing source must survive\ntasks: []\n')
            previous=target.read_bytes() if existing else None
            args=['--force'] if existing else []
            self.cli('new','task','--id','duplicate','--step','s1:R2R.Audit.X',*args,cwd=project,ok=False)
            self.assertEqual((project/'config/node.yaml').read_bytes(),config)
            if existing:self.assertEqual(target.read_bytes(),previous)
            else:self.assertFalse(target.exists())

    def test_force_packages_preserve_custom_modules_and_assets(self):
        for lang in ('python','cpp'):
            directory=self.root/lang
            self.primitive('Preserve','--lang',lang,'--package','--dir',directory)
            package=directory/'R2R_Audit_Preserve'
            (package/'assets').mkdir(exist_ok=True)
            (package/'assets/custom.bin').write_bytes(b'asset')
            (package/'helper.py').write_text('value = 3\n')
            manifest=package/'r2r_package.yaml'
            declaration=yaml.safe_load(manifest.read_text())
            declaration['assets']=['assets/custom.bin'];declaration['dependencies']=['custom-dependency']
            manifest.write_text(yaml.safe_dump(declaration))
            self.primitive('Preserve','--lang',lang,'--package','--dir',directory,'--force','--summary','Updated')
            self.assertEqual((package/'assets/custom.bin').read_bytes(),b'asset')
            self.assertEqual((package/'helper.py').read_text(),'value = 3\n')
            declaration=yaml.safe_load(manifest.read_text())
            self.assertEqual(declaration['assets'],['assets/custom.bin'])
            self.assertEqual(declaration['dependencies'],['custom-dependency'])

    def test_custom_roots_and_environment_registration_preserve_deployment_options(self):
        project=self.root/'project'
        self.cli('project','create',project,'--interface-ip','127.0.0.1')
        node=project/'config/node.yaml'
        config=yaml.safe_load(node.read_text())
        config['extensions']['python_primitive_dir']='../custom/python'
        config['extensions']['cpp_primitive_dir']='../custom/cpp'
        config['extensions']['environments']=[dict(name='existing',primitive_dir='../custom/env',pool_size=7,custom={'keep':True})]
        node.write_text(yaml.safe_dump(config))
        (project/'custom/env').mkdir(parents=True)
        self.primitive('Custom',cwd=project/'logs')
        self.primitive('Env','--environment','existing',cwd=project/'logs')
        self.assertTrue((project/'custom/python/R2R_Audit_Custom.py').exists())
        self.assertTrue((project/'custom/env/R2R_Audit_Env.py').exists())
        metadata=project/'project.yaml'
        doc=yaml.safe_load(metadata.read_text());doc['environments']=[dict(name='existing',python='3.10',custom={'keep':True})]
        metadata.write_text(yaml.safe_dump(doc))
        self.cli('project','env','create','fresh','--link',sys.executable,'--project',project)
        config=yaml.safe_load(node.read_text())
        envs={row['name']:row for row in config['extensions']['environments']}
        self.assertEqual(envs['existing']['pool_size'],7)
        self.assertEqual(envs['existing']['custom'],{'keep':True})
        self.assertIn('fresh',envs)
        self.assertEqual(yaml.safe_load(metadata.read_text())['environments'][0]['custom'],{'keep':True})
        self.save_project(project)
        manifest=yaml.safe_load((project/'config/manifest.yaml').read_text())
        self.assertIn('R2R.Audit.Env',[row['id'] for row in manifest['capabilities']])

    def test_invalid_project_and_malformed_metadata_do_not_replace_configs(self):
        project=self.root/'invalid'
        self.cli('project','create',project,'--mode','client',ok=False)
        self.assertFalse(project.exists())
        self.cli('project','create',project,'--interface-ip','127.0.0.1')
        self.primitive('Keep',cwd=project)
        node=project/'config/node.yaml';manifest=project/'config/manifest.yaml'
        before=[node.read_bytes(),manifest.read_bytes()]
        (project/'project.yaml').write_text('name: [invalid\n')
        self.cli('project','create',project,'--force',ok=False)
        self.assertEqual([node.read_bytes(),manifest.read_bytes()],before)

    def test_keyword_argument_names_and_multiline_descriptions_are_safe(self):
        self.primitive('Keywords','--dir',self.root,'--arg','class:int=1','--arg','request:int=2',
                       '--arg','self:object={"x":true}','--summary','line one\ntriple """ and \\ control')
        sys.path.insert(0,str(RUNTIME))
        loader=importlib.util.spec_from_file_location('_audit_keyword',self.root/'R2R_Audit_Keywords.py')
        module=importlib.util.module_from_spec(loader);loader.loader.exec_module(module)
        with self.assertRaisesRegex(NotImplementedError,'implement request handler'):
            module.UserPrimitive().execute_wrapper('{}')

    def test_unbuilt_cpp_project_lints_with_explicit_build_warning(self):
        project=self.root/'project'
        self.cli('project','create',project,'--interface-ip','127.0.0.1')
        self.primitive('Source','--lang','cpp',cwd=project/'logs')
        result=self.cli('lint','--config',project/'config/node.yaml')
        self.assertIn('native-source-unbuilt',result.stdout+result.stderr)
        manifest=yaml.safe_load((project/'config/manifest.yaml').read_text())
        self.assertEqual(manifest['capabilities'][0]['implementations'][0]['driver'],'cpp')


    def test_same_package_parallel_create_never_overwrites_winner(self):
        from concurrent.futures import ThreadPoolExecutor
        for lang in ('python','cpp'):
            directory=self.root/lang
            def generate(_):
                return subprocess.run([str(CLI),'new','primitive','R2R.Audit.Race','--official','--author','audit',
                    '--lang',lang,'--package','--dir',str(directory)],cwd=self.root,env=self.env,capture_output=True,text=True,timeout=30)
            with ThreadPoolExecutor(max_workers=5) as pool:results=list(pool.map(generate,range(5)))
            self.assertEqual(sum(result.returncode==0 for result in results),1,[r.stdout+r.stderr for r in results])
            package=directory/'R2R_Audit_Race'
            self.assertTrue((package/('primitive.cpp' if lang=='cpp' else 'primitive.py')).is_file())

    def test_project_task_wizard_merges_empty_sequence_and_rejects_duplicate(self):
        project=self.root/'project'
        self.cli('project','create',project,'--interface-ip','127.0.0.1')
        self.primitive('Wizard','--operation',cwd=project)
        terminal=Terminal(['project','edit',project],self.root,self.env)
        try:
            terminal.read_until('工程目录')
            terminal.keys(b'\x1b[B'*8+b'\r');terminal.read_until('当前任务数')
            terminal.keys(b'\r');terminal.read_until('任务 ID')
            terminal.keys(b'\r');terminal.read_until('编辑')
            terminal.keys(b'wizard\r');terminal.read_until('任务模式')
            terminal.keys(b'\x1b[B'*2+b'\r');terminal.read_until('新增步骤')
            terminal.keys(b'\r');terminal.read_until('选择原语')
            terminal.keys(b'\r');terminal.read_until('编辑步骤')
            terminal.keys(b'q');terminal.read_until('步骤列表')
            terminal.keys(b'q');terminal.read_until('任务模式')
            terminal.keys(b's');terminal.read_until('当前任务数')
            terminal.keys(b'q');terminal.read_until('工程目录')
            terminal.keys(b's');self.assertEqual(terminal.finish(),0,terminal.log.decode(errors='replace'))
        finally:terminal.close()
        tasks=yaml.safe_load((project/'config/tasks.yaml').read_text())['tasks']
        self.assertEqual([task['id'] for task in tasks],['wizard'])
        self.cli('lint','--config',project/'config/node.yaml')

    def test_spec_edit_preserves_quoted_string_defaults(self):
        self.primitive('Quoted','--dir',self.root,'--arg',"text:string='\\\"quoted\\\"'")
        source=self.root/'R2R_Audit_Quoted.py'
        def read_spec():
            loader=importlib.util.spec_from_file_location('_audit_quoted',source)
            module=importlib.util.module_from_spec(loader);loader.loader.exec_module(module)
            return module.UserPrimitive.__r2r_spec__
        before=read_spec()
        terminal=Terminal(['edit','primitive',source],self.root,self.env)
        try:
            terminal.read_until('[只读]');terminal.keys(b's')
            self.assertEqual(terminal.finish(),0,terminal.log.decode(errors='replace'))
        finally:terminal.close()
        self.assertEqual(read_spec()['args'],before['args'])


    def test_task_wizard_discovers_python_packages_and_cpp_sources(self):
        for language in ('python','cpp'):
            project=self.root/language
            self.cli('project','create',project,'--interface-ip','127.0.0.1')
            self.primitive('Discovered','--lang',language,'--package',cwd=project)
            terminal=Terminal(['new','task','--id','discover'],project/'logs',self.env)
            try:
                terminal.read_until('任务模式')
                terminal.keys(b'\x1b[B'*2+b'\r');terminal.read_until('新增步骤')
                terminal.keys(b'\r');terminal.read_until('R2R.Audit.Discovered')
                terminal.keys(b'\r');terminal.read_until('编辑步骤')
                terminal.keys(b'q');terminal.read_until('步骤列表')
                terminal.keys(b'q');terminal.read_until('任务模式')
                terminal.keys(b's');self.assertEqual(terminal.finish(),0,terminal.log.decode(errors='replace'))
            finally:terminal.close()
            task=yaml.safe_load((project/'config/discover_tasks.yaml').read_text())['tasks'][0]
            self.assertEqual(task['steps'][0]['action'],'R2R.Audit.Discovered')

    def test_task_parameters_are_typed_and_keys_cannot_inject_yaml(self):
        self.cli('new','task','--id','params','--step','s1:R2R.Audit.X',
                 '--param','s1:scale=1E3','--param','s1:options={"flag":true,"empty":null}',
                 '--param','s1:unsafe\nkey=value')
        params=yaml.safe_load((self.root/'params_tasks.yaml').read_text())['tasks'][0]['steps'][0]['params']
        self.assertEqual(params['scale'],1000.0)
        self.assertEqual(params['options'],{'flag':True,'empty':None})
        self.assertEqual(params['unsafe\nkey'],'value')


if __name__ == '__main__':
    unittest.main()
