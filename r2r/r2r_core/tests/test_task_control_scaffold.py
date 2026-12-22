import ast
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import yaml

CLI=Path(os.environ.get('R2R_TEST_CLI',Path(__file__).resolve().parents[2]/'build/bin/r2r_cli'))

class ScaffoldTests(unittest.TestCase):
    def run_cli(self,*args):
        result=subprocess.run([str(CLI),*args],capture_output=True,text=True,timeout=15)
        self.assertEqual(result.returncode,0,result.stdout+result.stderr)
        return result

    def test_service_and_calls_use_one_task_configuration(self):
        with tempfile.TemporaryDirectory(prefix='r2r-service-scaffold-') as tmp:
            root=Path(tmp)
            generated = self.run_cli('new','primitive','R2R.Test.VLM','--service','--author','demo','--summary','shared model','--dir',str(root))
            self.assertIn('setup()/serve()/teardown()', generated.stdout)
            self.assertNotIn('task.operations.steps', generated.stdout)
            source=(root/'R2R_Test_VLM__demo.py').read_text()
            ast.parse(source)
            self.assertIn('def serve(self, payload, context):', source)
            self.assertIn('def setup(self):', source)
            self.assertIn('def teardown(self):', source)
            self.assertNotIn('def execute(self):', source)
            self.assertIn('config_schema', source)
            self.assertIn('request_schema', source)
            self.assertIn('result_channels', source)
            self.assertNotIn('import json', source)
            self.assertNotIn('import os', source)
            self.assertNotIn('ResidentService', source)
            self.assertNotIn('\"resident\": True', source)
            self.run_cli('new','task','--id','reception','--service','vlm:R2R.Test.VLM__demo',
                '--param','vlm:config={"weights":"v1"}','--call','arrival:vlm','--request','arrival:prompt=arrived?',
                '--call','departure:vlm','--request','departure:prompt=left?',
                '--wait','departure:start=arrival.match','--out-dir',str(root))
            task=yaml.safe_load((root/'reception_tasks.yaml').read_text())['tasks'][0]
            self.assertEqual(task['graph_version'],2)
            self.assertNotIn('operations',task)
            self.assertNotIn('roles',task)
            self.assertEqual(task['services']['vlm']['primitive'],'R2R.Test.VLM__demo')
            self.assertEqual(task['services']['vlm']['params']['config']['weights'],'v1')
            self.assertEqual(task['steps'][0]['service'],'vlm')
            self.assertEqual(task['steps'][0]['request'],{'prompt':'arrived?'})
            self.assertEqual(task['steps'][1]['waits']['start'],'arrival.match')
            invalid=subprocess.run([str(CLI),'new','task','--id','bad','--call','x:missing','--out-dir',str(root)],capture_output=True,text=True)
            self.assertNotEqual(invalid.returncode,0)
            self.assertFalse((root/'bad_tasks.yaml').exists())

if __name__=='__main__':unittest.main()
