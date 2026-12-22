"""Generated task graphs execute through the real Daemon and Workers."""
import json
import os
from pathlib import Path
import subprocess
import unittest
import yaml
from test_arbitration_e2e import ArbitrationE2E, BUILD

class GeneratedTasks(ArbitrationE2E):
    def generate(self,*args):
        cli=Path(os.environ.get("R2R_TEST_CLI",BUILD/"bin/r2r_cli"))
        result=subprocess.run([str(cli),"new","task","--out-dir",str(self.root),*map(str,args)],
                              capture_output=True,text=True,timeout=30)
        self.assertEqual(result.returncode,0,result.stdout+result.stderr)
        task_id=args[args.index("--id")+1]
        return yaml.safe_load((self.root/(task_id+"_tasks.yaml")).read_text())["tasks"][0]

    def test_generated_multi_step_composition_runs_with_defaulted_request(self):
        schema={"type":"object","properties":{"text":{"type":"string","default":"  coffee  "}},"additionalProperties":False}
        plan=self.generate("--id","generated_flow","--template","composed-service",
            "--request-schema",json.dumps(schema),"--service","text:R2R.Mock.Reception.Text@0.1.0",
            "--call","trim:text","--request","trim:text=${request.text}",
            "--call","again:text","--request","again:text=${steps.trim.result.text}",
            "--result",'{"text":"${steps.again.result.text}"}')
        sid=self.launch(plan);report=self.terminal(sid)
        self.assertEqual(report["summary"]["status"],"COMPLETED",report)
        result=next(e["result"] for e in report["events"] if e["step_id"]=="invoke" and e["status"]=="COMPLETED")
        self.assertEqual(result,{"text":"coffee"})

    def test_generated_arbiter_calls_multi_step_service_using_its_contract(self):
        def decide(event,context):
            if event["source"]=="dialogue":return {"decision":{"kind":"intent","intent":"answer","slots":{"text":"  coffee  "}}}
            return {"decision":{"kind":"wait","reason":"no_change"}}
        calls,_,_=self.model_server(responder=decide)
        model=json.loads((self.root/"profiles.json").read_text())["profiles"]["test"]
        schema={"type":"object","required":["text"],"properties":{"text":{"type":"string"}},"additionalProperties":False}
        definition={"request_schema":schema,"steps":[
            {"step_id":"trim","service":"text","request":{"text":"${request.text}"}},
            {"step_id":"again","service":"text","request":{"text":"${steps.trim.result.text}"}}],
            "result":{"text":"${steps.again.result.text}"}}
        plan=self.generate("--id","generated_arbitration","--template","arbitration",
            "--arbiter","main:R2R.Core.ConversationalArbiter@0.1.0", "--arbiter-param","main:model="+json.dumps(model),
            "--service","text:R2R.Mock.Reception.Text@0.1.0","--composed-service","flow:"+json.dumps(definition),"--call","answer:flow")
        self.assertNotIn("request",plan["steps"][0])
        sid=self.launch(plan)
        self.send(sid,source="dialogue",typ="r2r_msgs/msg/Prompt",data={"text":"coffee"})
        completed=self.expect(sid,"ACTIVITY_COMPLETED","answer")
        self.assertEqual(completed["result"]["result"]["run"],{"text":"coffee"})
        self.assertEqual(calls[0]["context"]["contract"]["intents"]["answer"]["slots_schema"],schema)
        self.assertEqual(self.report(sid)["summary"]["status"],"RUNNING")
        self.call("cancel",{"session_id":sid});self.terminal(sid)

def load_tests(loader,standard,pattern):
    return unittest.TestSuite(GeneratedTasks(name) for name in (
        "test_generated_multi_step_composition_runs_with_defaulted_request",
        "test_generated_arbiter_calls_multi_step_service_using_its_contract"))

if __name__=="__main__":
    raise SystemExit(not unittest.TextTestRunner(verbosity=2).run(load_tests(None,None,None)).wasSuccessful())
