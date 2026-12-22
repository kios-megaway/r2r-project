"""Exercise generated contracts and graphs with the real offline CLI."""
import ast
import fcntl
import struct
import termios
from types import SimpleNamespace
import importlib.util
import json
import os
from pathlib import Path
from test_resource_scaffold import Terminal
import shutil
import subprocess
import sys
import tempfile
import unittest
import yaml

ROOT=Path(__file__).resolve().parents[2]
CLI=Path(os.environ.get("R2R_TEST_CLI",ROOT/"build/bin/r2r_cli")).resolve()
sys.path.insert(0,str(ROOT/"r2r_core/python_runtime"))
SCHEMA={"type":"object","required":["text"],"additionalProperties":False,
        "properties":{"text":{"type":"string"},"count":{"type":"integer","minimum":1,"default":1}}}
CHANNELS=[{"name":"text","type":"string"}]

class ScaffoldCapabilities(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory(prefix="r2r-capability-scaffold-")
        self.addCleanup(self.temp.cleanup)
        self.root=Path(self.temp.name)
        self.env=dict(os.environ,PYTHONPATH=str(ROOT/"r2r_core/python_runtime"),
            R2R_PYTHON_RUNTIME_DIR=str(ROOT/"r2r_core/python_runtime"),TERM="xterm-256color")
    def cli(self,*args,ok=True):
        result=subprocess.run([str(CLI),*map(str,args)],cwd=self.root,env=self.env,
                              capture_output=True,text=True,timeout=90)
        self.assertEqual(result.returncode==0,ok,result.stdout+result.stderr)
        return result
    def primitive(self,name,*args,ok=True):
        return self.cli("new","primitive","R2R.Test."+name,"--author","acme","--dir",self.root,*args,ok=ok)
    def load(self,name):
        path=self.root/("R2R_Test_"+name+"__acme.py")
        spec=importlib.util.spec_from_file_location("scaffold_"+name,path)
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        return module.UserPrimitive
    def task(self,name,*args,ok=True):
        self.cli("new","task","--id",name,"--out-dir",self.root,*args,ok=ok)
        path=self.root/(name+"_tasks.yaml")
        if ok:return yaml.safe_load(path.read_text())["tasks"][0]
        self.assertFalse(path.exists())
    def test_reentrant_stage_template_has_explicit_lifecycle_and_frame_contract(self):
        self.primitive('Reentrant', '--kind', 'replica-stage')
        cls = self.load('Reentrant')
        spec = cls.__r2r_spec__
        self.assertTrue(spec['supports_service'])
        self.assertTrue(spec['scheduling']['replica_safe'])
        self.assertEqual(spec['scheduling']['stream']['partition_key'], 'json.sample_id')
        declaration = cls.__r2r_replica_stages__['compute']
        self.assertEqual(declaration['inputs'], ['frames'])
        self.assertEqual(declaration['outputs'], ['results'])
        obj = cls(); obj.load_compute({})
        frame = object()
        self.assertEqual(obj.compute(frames=frame), {'results': frame})
        obj.close_compute({})
        source = (self.root/'R2R_Test_Reentrant__acme.py').read_text()
        self.assertIn('completion.sources', source)
        self.primitive('BadStage', '--kind', 'replica-stage', '--input', 'data:bytes', ok=False)
        self.primitive('CppStage', '--lang', 'cpp', '--kind', 'replica-stage', ok=False)

    def test_service_ports_and_scheduling_are_preserved(self):
        plan = self.task('scheduled', '--service', 'seg:R2R.Test.Compute',
            '--bind-input', 'seg:frames=frames', '--bind-output', 'seg:results=results',
            '--service-scheduling', 'seg:{"enabled":true}', '--call', 'infer:seg')
        self.assertEqual(plan['services']['seg']['inputs'], {'frames': 'frames'})
        self.assertEqual(plan['services']['seg']['outputs'], {'results': 'results'})
        self.assertEqual(plan['services']['seg']['scheduling'], {'enabled': True})
        self.task('bad_scheduling', '--service', 'seg:R2R.Test.Compute',
            '--service-scheduling', 'seg:{"stage":"infer"}', '--call', 'infer:seg', ok=False)

    def test_false_service_scheduling_is_rejected(self):
        self.task('disabled_scheduling', '--service', 'seg:R2R.Test.Compute',
            '--service-scheduling', 'seg:{"enabled":false}', '--call', 'infer:seg', ok=False)

    def test_reentrant_wizard_and_spec_edit_preserve_scheduling(self):
        terminal = Terminal(['new', 'primitive', '--dir', self.root, '--author', 'acme'], self.root, self.env)
        try:
            terminal.read_until('原语 ID'); terminal.keys(b'\r'); terminal.read_until('原语 ID（')
            terminal.keys(b'R2R.Test.WizardStage\r'); terminal.read_until('执行模式')
            for _ in range(14): terminal.keys(b'\x1b[B')
            terminal.keys(b'\r'); terminal.read_until('replica-stage')
            for _ in range(6): terminal.keys(b'\x1b[C')
            terminal.keys(b'\r'); terminal.read_until('replica-stage')
            terminal.keys(b's'); self.assertEqual(terminal.finish(), 0, terminal.log.decode(errors='replace'))
        finally:
            terminal.close()
        cls = self.load('WizardStage')
        before = cls.__r2r_spec__['scheduling']
        path = self.root/'R2R_Test_WizardStage__acme.py'
        body = path.read_text().split('class ', 1)[1]
        terminal = Terminal(['edit', 'primitive', path], self.root, self.env)
        try:
            terminal.read_until('执行模式'); terminal.keys(b's')
            self.assertEqual(terminal.finish(), 0, terminal.log.decode(errors='replace'))
        finally:
            terminal.close()
        self.assertEqual(self.load('WizardStage').__r2r_spec__['scheduling'], before)
        self.assertEqual(path.read_text().split('class ', 1)[1], body)

    def test_new_template_and_service_scheduling_help_are_translated(self):
        for command, option in [('primitive', 'replica-stage'), ('task', '--service-scheduling')]:
            result = self.cli('--locale', 'en', 'new', command, '--help')
            self.assertTrue(result.stdout.startswith('Usage:'), result.stdout)
            self.assertIn(option, result.stdout)

    def test_python_handler_keeps_initialization_and_request_separate(self):
        self.primitive("Handler","--kind","handler","--arg","weights:string=model.bin",
            "--request-schema",json.dumps(SCHEMA),"--result-channels",json.dumps(CHANNELS))
        cls=self.load("Handler");spec=cls.__r2r_spec__
        self.assertEqual(spec["request_schema"],SCHEMA)
        self.assertEqual(spec["result_channels"],CHANNELS)
        self.assertTrue(spec["supports_service"])
        source=(self.root/"R2R_Test_Handler__acme.py").read_text()
        self.assertIn("self.params.get(\"weights\"",source)
        self.assertNotIn("request.get(\"weights\"",source)
        context=SimpleNamespace(cancelled=lambda:True,result=lambda **result:result)
        self.assertEqual(cls.serve(object(),{},context),{"success":False,"message":"Cancelled"})
    def test_handler_with_ports_still_uses_serve(self):
        self.primitive("Ports","--kind","handler","--input","image:sensor_msgs/msg/Image")
        self.assertTrue(self.load("Ports").__r2r_spec__["supports_service"])
        self.assertIn("def serve(",(self.root/"R2R_Test_Ports__acme.py").read_text())
    def test_schema_files_and_explicit_service_contract_are_preserved(self):
        schema=self.root/"request.json";schema.write_text(json.dumps(SCHEMA))
        self.primitive("Custom","--service","--request-schema","@"+str(schema),
            "--result-channels",json.dumps(CHANNELS))
        cls=self.load("Custom")
        self.assertEqual(cls.__r2r_spec__["request_schema"],SCHEMA)
        self.assertEqual(cls.__r2r_spec__["result_channels"],CHANNELS)
        self.assertNotIn("payload['prompt']",(self.root/"R2R_Test_Custom__acme.py").read_text())
    def test_both_arbitrator_templates_describe_real_interfaces(self):
        for name,kind in [("Rules","arbiter"),("Model","model-arbiter")]:
            result=self.primitive(name,"--kind",kind)
            self.assertIn("入口填写 arbiter: <名称>",result.stdout)
            self.assertNotIn("里用 action:",result.stdout)
            cls=self.load(name);spec=cls.__r2r_spec__
            self.assertTrue(spec["supports_arbitration"])
            self.assertEqual(spec["arbitration_protocol"],"r2r.arbitration.v2")
            self.assertNotIn("def execute(",(self.root/("R2R_Test_"+name+"__acme.py")).read_text())
            if kind=="model-arbiter":
                self.assertTrue(any(a["name"]=="model" and a["required"] for a in spec["args"]))
    def test_stream_template_has_bounded_loop(self):
        self.primitive("Camera","--kind","stream","--output","image:sensor_msgs/msg/Image")
        source=(self.root/"R2R_Test_Camera__acme.py").read_text()
        self.assertIn("while not r2r.is_cancelled()",source)
        self.assertIn("time.sleep",source)
        self.assertTrue(self.load("Camera").__r2r_spec__["resident"])
    def test_incompatible_modes_and_invalid_contracts_leave_no_output(self):
        cases=[("Conflict",["--kind","arbiter","--resident"]),
               ("CppModel",["--kind","model-arbiter","--lang","cpp"]),
               ("Invalid",["--request-schema",'{"type":"array"}']),
               ("Missing",["--request-schema","@/file/does/not/exist"]),
               ("Rpc",["--kind","handler","--rpc-output","blob:bytes"])]
        for name,args in cases:
            self.primitive(name,*args,ok=False)
            self.assertFalse((self.root/("R2R_Test_"+name+"__acme.py")).exists())
            self.assertFalse((self.root/("R2R_Test_"+name+"__acme")).exists())
    def test_arbitration_task_keeps_compact_requests_and_inlines_model_params(self):
        plan=self.task("reception","--template","arbitration","--service","echo:R2R.Test.Echo@0.1.0", "--call","answer:echo")
        self.assertEqual(plan["steps"],[{"step_id":"answer","service":"echo","arbiter":"main"}])
        self.assertEqual(plan["data_sources"]["dialogue"]["target"],"arbitrators.main")
        self.assertIn("model",plan["arbitrators"]["main"]["params"])
        self.assertNotIn("roles",plan)
    def test_named_peer_arbitrators_have_separate_external_inputs(self):
        plan=self.task("peers","--template","arbitration", "--arbiter","a:R2R.Test.Rule@0.1.0",
            "--arbiter","b:R2R.Test.Rule@0.1.0","--service","echo:R2R.Test.Echo@0.1.0",
            "--call","one:echo","--call","two:echo","--intent","one:a","--intent","two:b")
        self.assertEqual([s["arbiter"] for s in plan["steps"]],["a","b"])
        self.assertEqual(plan["data_sources"]["a_dialogue"]["target"],"arbitrators.a")
        self.assertEqual(plan["data_sources"]["b_dialogue"]["target"],"arbitrators.b")
    def test_unknown_arbiter_and_ambiguous_peer_binding_fail(self):
        self.task("bad_target","--template","arbitration","--step","s:R2R.Test.X","--intent","s:missing",ok=False)
        self.task("ambiguous","--template","arbitration","--arbiter","a:R2R.Test.A","--arbiter","b:R2R.Test.B","--step","s:R2R.Test.X",ok=False)
    def test_composed_service_wraps_multiple_steps_with_one_public_request(self):
        plan=self.task("pipeline","--template","composed-service", "--request-schema",json.dumps(SCHEMA),
            "--step","clean:R2R.Test.Trim","--param","clean:text=${request.text}",
            "--step","save:R2R.Test.Save","--param","save:text=${steps.clean.result.text}",
            "--result",'{"text":"${steps.save.result.text}"}',"--input",'{"text":" hello "}')
        self.assertEqual(plan["services"]["flow"]["request_schema"],SCHEMA)
        self.assertEqual(len(plan["services"]["flow"]["steps"]),2)
        self.assertEqual(plan["steps"],[{"step_id":"invoke","service":"flow","request":{"from":"input"}}])
        self.assertNotIn("roles",plan)
    def test_arbitration_imports_reusable_composed_service_and_external_order(self):
        definition={"request_schema":SCHEMA,"steps":[{"step_id":"trim","action":"R2R.Test.Trim","params":{"text":"${request.text}"}}],
            "result":{"text":"${steps.trim.result.text}"},"on_event":{"trigger":"orders","request":{"text":"${event.data.data}"}},"publish":{"source":"receipts"}}
        file=self.root/"flow.json";file.write_text(json.dumps(definition))
        plan=self.task("composed_intent","--template","arbitration","--composed-service","flow:@"+str(file),"--call","answer:flow",
            "--data-source",'orders:{"external":"input","type":"std_msgs/msg/String"}',
            "--data-source",'receipts:{"external":"output","type":"r2r_msgs/msg/Json"}')
        self.assertEqual(plan["services"]["flow"],definition)
        self.assertNotIn("request",plan["steps"][0])
    def test_from_preserves_nested_groups_aliases_types_and_extra_fields(self):
        original={"id":"source","name":"Original","graph_version":2,"input":{"literal":"true","enabled":True},
            "steps":[{"step_id":"outer","steps":[{"step_id":"inner","action":"R2R.Test.X"}],"result":{"x":"${steps.inner.result}"}}],
            "extensions":{"keep":True}}
        file=self.root/"source.yaml";file.write_text(yaml.safe_dump(original))
        plan=self.task("copy","--from",file)
        self.assertEqual(plan,{**original,"id":"copy"})
    def test_ports_background_and_control_dependencies_survive_generation(self):
        plan=self.task("ports","--step","camera:R2R.Test.Camera","--background","camera",
            "--bind-output","camera:image=frames","--step","infer:R2R.Test.Infer", "--bind-input","infer:image=frames")
        self.assertTrue(plan["steps"][0]["background"])
        self.assertEqual(plan["steps"][1]["inputs"],{"image":"frames"})
        graph=self.task("ordered","--step","a:R2R.Test.A","--step","b:R2R.Test.B","--depends-on","b:a")
        self.assertEqual(graph["steps"][1]["depends_on"],"a")
    def test_invalid_task_combinations_do_not_publish(self):
        cases=[("owner_only",["--service","echo:R2R.Test.Echo"]),
               ("unknown",["--call","x:missing"]),
               ("schema_missing",["--template","composed-service","--step","x:R2R.Test.X"]),
               ("unused_schema",["--request-schema",json.dumps(SCHEMA),"--step","x:R2R.Test.X"]),
               ("self",["--step","x:R2R.Test.X","--depends-on","x:x"])]
        for name,args in cases:self.task(name,*args,ok=False)
    def test_cpp_arbiter_and_custom_service_contract_compile(self):
        sdk=self.root/"sdk"
        shutil.copytree(ROOT/"cpp_sdk/include",sdk/"include")
        shutil.copytree(ROOT/"cpp_sdk/cmake",sdk/"lib/cmake/R2RPrimitiveSDK")
        shutil.copytree(CLI.parent.parent/"sdk/include/nlohmann",sdk/"include/nlohmann")
        for name,args in [("NativeArbiter",["--kind","arbiter"]),("NativeService",["--service","--request-schema",json.dumps(SCHEMA),"--result-channels",json.dumps(CHANNELS)])]:
            self.primitive(name,"--lang","cpp",*args)
            path=self.root/("R2R_Test_"+name+"__acme")
            self.cli("build",path,"--sdk",sdk)
            self.assertTrue((path/"lib/primitive.so").exists())
            if name=="NativeService":self.assertEqual(yaml.safe_load((path/"r2r_package.yaml").read_text())["request_schema"],SCHEMA)
    def test_optional_monitor_uses_existing_arbitrator_interface(self):
        for name,kind in [("MonitorRules","arbiter"),("MonitorModel","model-arbiter")]:
            self.primitive(name,"--kind",kind,"--monitor")
            spec=self.load(name).__r2r_spec__
            self.assertEqual(spec["arbitration"]["monitor_protocol"],"r2r.arbitration.monitor.v1")
            self.assertIn("def monitor(self, sample, context):",(self.root/("R2R_Test_"+name+"__acme.py")).read_text())
        self.primitive("InvalidMonitor","--monitor",ok=False)
    def test_execute_template_is_explicit_even_without_ports(self):
        self.primitive("Finite","--kind","execute")
        source=(self.root/"R2R_Test_Finite__acme.py").read_text()
        self.assertIn("def execute(self):",source)
        self.assertNotIn("def serve(",source)
    def test_custom_event_ports_keep_default_dialogue_and_reply(self):
        plan=self.task("custom_ports","--template","arbitration","--service","echo:R2R.Test.Echo@0.1.0",
            "--call","s:echo","--data-source",'orders:{"type":"std_msgs/msg/String","external":"input"}')
        self.assertEqual(set(plan["data_sources"]),{"orders","dialogue","reply"})
    def test_primitive_wizard_creates_model_arbitrator(self):
        terminal=Terminal(["new","primitive","--dir",self.root,"--author","acme"],self.root,self.env)
        try:
            terminal.read_until("执行模式");terminal.keys(b"\r");terminal.read_until("原语 ID")
            terminal.keys(b"R2R.Test.WizardModel\r");terminal.read_until("执行模式")
            for _ in range(14):terminal.keys(b"\x1b[B")
            terminal.keys(b"\r");terminal.read_until("model-arbiter")
            for _ in range(5):terminal.keys(b"\x1b[C")
            terminal.keys(b"\r");terminal.read_until("模型仲裁器")
            terminal.keys(b"s");self.assertEqual(terminal.finish(),0,terminal.log.decode(errors="replace"))
        finally:terminal.close()
        self.assertTrue(self.load("WizardModel").__r2r_spec__["supports_arbitration"])
    def test_primitive_wizard_scrolls_in_small_terminal(self):
        terminal=Terminal(["new","primitive","--dir",self.root,"--author","acme"],self.root,self.env)
        try:
            fcntl.ioctl(terminal.master,termios.TIOCSWINSZ,struct.pack("HHHH",18,100,0,0))
            footer="↑↓ 移动   Enter 编辑   空格 切模式   s 生成   q 取消   ? 帮助"
            terminal.read_until(footer)
            for _ in range(19):
                terminal.keys(b"\x1b[B")
                terminal.read_until(footer)
            terminal.read_until("\x1b[7m  主动监测方法")
            screen=terminal.log.split(b"\x1b[2J")[-1]
            self.assertIn("↑↓ 滚动".encode(),screen)
            self.assertNotIn("原语 ID".encode(),screen)
            self.assertLessEqual(screen.count(b"\r\n"),18)
            terminal.keys(b"q");self.assertEqual(terminal.finish(),0)
        finally:terminal.close()
    def test_task_wizard_selects_arbitration_template(self):
        terminal=Terminal(["new","task","--id","wizard","--primitives-dir",self.root,"--out-dir",self.root],self.root,self.env)
        try:
            terminal.read_until("任务模式")
            for _ in range(3):terminal.keys(b"\x1b[B")
            terminal.keys(b"\r");terminal.read_until("任务模板")
            for _ in range(3):terminal.keys(b"\x1b[C")
            terminal.keys(b"\r");terminal.read_until("arbitration")
            terminal.keys(b"q");terminal.read_until("放弃未生成")
            terminal.keys(b"\x1b[C\r");self.assertEqual(terminal.finish(),0)
        finally:terminal.close()
        self.assertFalse((self.root/"wizard_tasks.yaml").exists())
    def test_cycles_and_unknown_data_references_are_rejected(self):
        self.task("cycle","--step","a:R2R.Test.A","--step","b:R2R.Test.B","--depends-on","a:b","--depends-on","b:a",ok=False)
        self.task("unknown_data","--step","a:R2R.Test.A","--param","a:text=${steps.missing.result.text}",ok=False)
    def test_default_auto_template_uses_request_contract_even_with_ports(self):
        self.primitive("AutoRequest","--input","image:sensor_msgs/msg/Image","--request-schema",json.dumps(SCHEMA))
        self.assertTrue(self.load("AutoRequest").__r2r_spec__["supports_service"])
    def test_scalar_text_stays_text_after_task_export(self):
        plan=self.task("strings","--step","s:R2R.Test.X","--param",'s:payload={"literal":"true","number":"001","enabled":true}')
        self.assertEqual(plan["steps"][0]["params"]["payload"],{"literal":"true","number":"001","enabled":True})
    def test_arbiter_spec_edit_preserves_protocol_and_business_body(self):
        self.primitive("Edit","--kind","arbiter")
        path=self.root/"R2R_Test_Edit__acme.py"
        before=path.read_text();body=before[before.index("class "):]
        terminal=Terminal(["edit","primitive",path],self.root,self.env)
        try:
            terminal.read_until("执行模式");terminal.keys(b"s")
            self.assertEqual(terminal.finish(),0,terminal.log.decode(errors="replace"))
        finally:terminal.close()
        self.assertEqual(self.load("Edit").__r2r_spec__["arbitration_protocol"],"r2r.arbitration.v2")
        self.assertEqual(path.read_text()[path.read_text().index("class "):],body)

if __name__=="__main__":unittest.main()
