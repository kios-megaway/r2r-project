"""Deployment profiles, bounded model input and strict output validation."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
import sys
if '--standalone' in sys.argv:
    sys.argv.remove('--standalone')
else:
    sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'python_runtime'))
from r2r.model_arbitration import ModelArbitrator, strict_json, load_profile, _SYSTEM


class Response:
    def __init__(self, value): self.raw=value
    def __enter__(self): return self
    def __exit__(self,*args): pass
    def read1(self,size):
        value,self.raw=self.raw[:size],self.raw[size:]
        return value


class ModelArbitration(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory()
        self.path=Path(self.temp.name)/'profiles.json'
        self.profile={'endpoint':'http://127.0.0.1/chat','model':'test-model','api_key_env':'TEST_MODEL_SECRET'}
        self.path.write_text(json.dumps({'profiles':{'test':self.profile}}))
        self.env=patch.dict(os.environ,{'R2R_ARBITRATION_PROFILES':str(self.path),'TEST_MODEL_SECRET':'test-secret'})
        self.env.start();self.addCleanup(self.env.stop);self.addCleanup(self.temp.cleanup)
        self.context={'schema_version':'r2r.arbitration.context.v2','base':{'decision_id':'d1'}}

    def test_inline_model_without_any_profile_file(self):
        self.path.unlink()
        adapter=ModelArbitrator(self.profile)
        self.assertEqual(adapter.profile['model'],'test-model')
        self.assertNotIn('stream',self.profile)
        for extra in [{'api_key':'never-inline'}, {'timeout_ms':False}, {'unknown':1}]:
            with self.assertRaises(ValueError):ModelArbitrator(dict(self.profile,**extra))

    def test_protocol_examples_have_explicit_decision_objects(self):
        self.assertIn('"decision":{"kind":"intent"', _SYSTEM)
        self.assertIn('"decision":{"kind":"wait","reason":"clarification"}', _SYSTEM)
        self.assertIn('never a string', _SYSTEM)

    def test_string_decision_is_rejected_without_repair(self):
        adapter=ModelArbitrator('test')
        wire=json.dumps({'choices':[{'finish_reason':'stop','message':{'content':
            '{"decision":"intent","intent":{"intent":"drink","slots":{}}}'}}]}).encode()
        adapter.opener.open=lambda *args,**kwargs:Response(wire)
        with self.assertRaises(ValueError):
            adapter.arbitrate({},self.context)

    def test_strict_json_rejects_duplicate_keys_and_nonfinite(self):
        for value in ['{"decision":{},"decision":{}}','{"a":NaN}','{"a":Infinity}']:
            with self.assertRaises(ValueError):strict_json(value)

    def test_credentials_never_enter_model_input_and_one_request_has_one_result(self):
        adapter=ModelArbitrator('test');captured=[]
        wire=json.dumps({'choices':[{'finish_reason':'stop','message':{'content':'{"decision":{"kind":"wait","reason":"no_change"}}'}}]}).encode()
        def send(request,timeout):
            captured.append(request)
            self.assertEqual(request.get_header('Authorization'),'Bearer test-secret')
            self.assertNotIn(b'test-secret',request.data)
            return Response(wire)
        adapter.opener.open=send
        result=adapter.arbitrate({'event_id':'e1'},self.context)
        self.assertEqual(result['decision']['kind'],'wait');self.assertEqual(len(captured),1)

    def test_incomplete_or_forged_model_output_is_never_retried(self):
        for content in ['{"decision":{"kind":"intent","intent":"ok"},"base":{}}','not json',
                        '{"decision":{"kind":"wait","reason":"clarification"}}']:
            adapter=ModelArbitrator('test');sent=[]
            wire=json.dumps({'choices':[{'message':{'content':content}}]}).encode()
            adapter.opener.open=lambda *a,**kw:sent.append(1) or Response(wire)
            with self.assertRaises(ValueError):adapter.arbitrate({},self.context)
            self.assertEqual(len(sent),1)

    def test_profile_stream_and_multimodal_request_are_explicit(self):
        self.profile.update(stream=True,image_root=self.temp.name,max_image_bytes=1024)
        self.path.write_text(json.dumps({'profiles':{'test':self.profile}}))
        image=Path(self.temp.name)/'frame.png';image.write_bytes(b'\x89PNG\r\n\x1a\n'+b'content')
        adapter=ModelArbitrator('test');captured=[]
        content='{"decision":{"kind":"wait","reason":"no_change"}}'
        chunks=[{'choices':[{'index':0,'delta':{'content':content}}]},
                {'choices':[{'index':0,'delta':{},'finish_reason':'stop'}]}]
        raw=(''.join('data: '+json.dumps(c)+'\n\n' for c in chunks)+'data: [DONE]\n\n').encode()
        def send(request,timeout):captured.append(json.loads(request.data));return Response(raw)
        adapter.opener.open=send
        context=dict(self.context,inputs={'image_ref':'frame.png','observed_at_ms':int(__import__('time').time()*1000)})
        self.assertEqual(adapter.arbitrate({'event_id':'e1'},context)['decision']['kind'],'wait')
        self.assertTrue(captured[0]['stream'])
        self.assertEqual(captured[0]['messages'][1]['content'][1]['type'],'image_url')
        self.assertTrue(captured[0]['messages'][1]['content'][1]['image_url']['url'].startswith('data:image/png;base64,'))

    def test_budget_overflow_does_not_silently_remove_candidates(self):
        adapter=ModelArbitrator('test');adapter.profile['max_context_bytes']=1024
        adapter.opener.open=lambda *a,**k:self.fail('oversized context must not reach endpoint')
        with self.assertRaisesRegex(ValueError,'complete arbitration context'):
            adapter.arbitrate({},dict(self.context,contract={'intents':{'large':'x'*2048}}))

    def test_profile_rejects_inline_credentials_and_redirect_urls(self):
        for extra in [{'api_key':'secret'}, {'endpoint':'http://user:password@host/chat'},
                      {'endpoint':'http://host/chat?token=secret'}, {'timeout_ms':False}]:
            self.path.write_text(json.dumps({'profiles':{'test':dict(self.profile,**extra)}}))
            with self.assertRaises(ValueError):load_profile('test')
        with self.assertRaises(ValueError):load_profile('../test')

if __name__=='__main__':unittest.main()
