import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch
root = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root / 'r2r_core' / 'python_runtime'))
sys.path.insert(1, str(root / 'primitives' / 'python'))
from R2R_VLM_Milestone import criteria_list, evaluate_reply, inspect_image, response_tool
from R2R_Test_CameraStream import png_1x1

CRITERIA=[{"id":"green_visible","description":"green marker visible"}]
def reply(args, finish='tool_calls'):
    return {"choices":[{"finish_reason":finish,"message":{"tool_calls":[{"type":"function","function":{"name":"report_milestone","arguments":json.dumps(args)}}]}}]}
class MilestoneTests(unittest.TestCase):
    def test_image_and_criteria(self):
        info=inspect_image(png_1x1(), 1024)
        self.assertEqual((info['mime_type'], info['width'], info['height']), ('image/png',1,1))
        self.assertEqual(criteria_list(CRITERIA), CRITERIA)
    def test_aggregate_threshold_and_evidence(self):
        args={"criteria":[{"id":"green_visible","verdict":"PASS","confidence":.95,"reason":"visible","evidence_refs":["image"]}]}
        self.assertEqual(evaluate_reply(reply(args),CRITERIA,.8)[0], 'PASS')
        args['criteria'][0]['confidence']=.5
        self.assertEqual(evaluate_reply(reply(args),CRITERIA,.8)[0], 'UNCERTAIN')
        args['criteria'][0]['confidence']=.95; args['criteria'][0]['evidence_refs']=[]
        self.assertEqual(evaluate_reply(reply(args),CRITERIA,.8)[0], 'UNCERTAIN')
    def test_fail_precedes_pass_and_schema_rejects(self):
        cs=[{"id":"a","description":"a"},{"id":"b","description":"b"}]
        args={"criteria":[{"id":"a","verdict":"PASS","confidence":1,"reason":"a","evidence_refs":["image"]},{"id":"b","verdict":"FAIL","confidence":1,"reason":"b","evidence_refs":["image"]}]}
        self.assertEqual(evaluate_reply(reply(args),cs,.8)[0], 'FAIL')
        for bad in ({'criteria':[]},{'criteria':[{'id':'x','verdict':'PASS','confidence':1,'reason':'x','evidence_refs':['image']}]},):
            with self.assertRaises(ValueError): evaluate_reply(reply(bad),CRITERIA,.8)
        with self.assertRaises(ValueError): evaluate_reply(reply({"criteria":[]}, finish='stop'),CRITERIA,.8)
    def test_invalid_image_rejected(self):
        for data in (b'', b'not-image', b'\x89PNG\r\n\x1a\n' + b'bad'):
            with self.assertRaises(ValueError): inspect_image(data,1024)

class StreamContractTests(unittest.TestCase):
    def frame(self, **updates):
        import hashlib
        from R2R_Test_CameraStream import encode_frame
        image = png_1x1()
        meta = dict(schema_version='r2r.camera_frame.v1', source_id='front', stream_epoch='epoch',
                    frame_id='12', captured_at_unix_ms=1000, image_sha256=hashlib.sha256(image).hexdigest())
        meta.update(updates)
        return encode_frame(image, meta)

    def test_stream_roundtrip(self):
        from R2R_VLM_Milestone import decode_frame
        image, meta, info = decode_frame(self.frame(), 900, 200, 1100)
        self.assertEqual(image, png_1x1())
        self.assertEqual(meta['image_sha256'], info['sha256'])

    def test_old_frames_filtered(self):
        from R2R_VLM_Milestone import decode_frame
        self.assertIsNone(decode_frame(self.frame(), 1001, 200, 1100))
        self.assertIsNone(decode_frame(self.frame(), 900, 10, 1100))

    def test_invalid_identity_hash_future_and_blob_rejected(self):
        from R2R_VLM_Milestone import decode_frame
        for raw in (self.frame(source_id=''), self.frame(image_sha256='bad'),
                    self.frame(captured_at_unix_ms=1200), png_1x1(), b'bad', b'\xff\xff\xff\xffX'):
            with self.assertRaises(ValueError): decode_frame(raw, 900, 200, 1100)

    def test_fail_uncertain_error_are_distinct(self):
        from R2R_VLM_Milestone import policy_success
        self.assertTrue(policy_success({}, 'PASS', None))
        for verdict, error, key in [('FAIL', None, 'on_fail'), ('UNCERTAIN', None, 'on_uncertain'), (None, 'MODEL_REQUEST_FAILED', 'on_error')]:
            self.assertFalse(policy_success({}, verdict, error))
            self.assertTrue(policy_success({key: 'continue'}, verdict, error))
        self.assertFalse(policy_success({'on_error': 'continue'}, None, 'CANCELLED'))

    def test_spec_has_stream_input_and_no_blob_outputs(self):
        from R2R_VLM_Milestone import R2R_VLM_Milestone
        spec = R2R_VLM_Milestone.__r2r_spec__
        self.assertEqual(spec['inputs'][0]['method'], 'stream')
        self.assertEqual(spec['outputs'], [])


class MilestoneToolTests(unittest.TestCase):
    def test_tools_advertise_optional_gate_only_for_stream_capability(self):
        from tool_schema import build_tools
        spec = {'id':'R2R.VLM.Milestone','spec_declared':True,'inputs':[{'name':'image','method':'stream'}]}
        def step(tools):
            return tools[1]['function']['parameters']['properties']['steps']['items']['properties']
        self.assertNotIn('milestone', step(build_tools([])))
        props = step(build_tools([spec]))
        self.assertIn('milestone', props)
        self.assertIn('outputs', props)
        self.assertNotIn('R2R.VLM.Milestone', props['action']['enum'])
        spec['inputs'][0]['method'] = 'rpc'
        self.assertNotIn('milestone', step(build_tools([spec])))


class GlobalConfigTests(unittest.TestCase):
    def setUp(self):
        import os
        import tempfile
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.env = patch.dict(os.environ, {"HOME": str(self.root), "XDG_CONFIG_HOME": str(self.root / "config"),
                                         "XDG_STATE_HOME": str(self.root / "state")}, clear=True)
        self.env.start(); self.addCleanup(self.env.stop)
        self.path = self.root / "config/r2r/milestone.json"
        self.settings = {"base_url": "http://localhost:8000/v1", "model": "local-vlm"}

    def save(self, settings=None, mode=0o600, path=None):
        target = path or self.path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(json.dumps(self.settings if settings is None else settings))
        target.chmod(mode)
        return target

    def load(self, name=None):
        from R2R_VLM_Milestone import load_profile
        return load_profile(name)

    def test_default_global_path_and_artifacts(self):
        self.save()
        result = self.load()
        self.assertEqual(result['model'], 'local-vlm')
        self.assertEqual(result['_profile_name'], 'default')
        self.assertEqual(result['artifact_dir'], str(self.root / 'state/r2r/milestones'))
        self.assertEqual(result['_api_key'], '')

    def test_home_fallback(self):
        import os
        os.environ.pop('XDG_CONFIG_HOME'); os.environ.pop('XDG_STATE_HOME')
        self.save(path=self.root / '.config/r2r/milestone.json')
        self.assertEqual(self.load()['artifact_dir'], str(self.root / '.local/state/r2r/milestones'))

    def test_inline_key_and_environment_precedence(self):
        import os
        self.save(dict(self.settings, api_key='test-file-key'))
        self.assertEqual(self.load()['_api_key'], 'test-file-key')
        os.environ['R2R_VLM_API_KEY'] = 'test-env-key'
        self.assertEqual(self.load()['_api_key'], 'test-env-key')
        os.environ['R2R_VLM_API_KEY'] = ''
        self.assertEqual(self.load()['_api_key'], '')  # Explicitly disable authentication.

    def test_world_readable_inline_secret_is_rejected(self):
        for mode in (0o644, 0o640, 0o700):
            self.save(dict(self.settings, api_key='test-key'), mode=mode)
            with self.assertRaisesRegex(ValueError, '0600'): self.load()
        self.save(mode=0o644)
        self.assertEqual(self.load()['model'], 'local-vlm')  # No secret: ordinary readable config is fine.

    def test_custom_key_environment(self):
        import os
        self.save(dict(self.settings, api_key_env='SITE_VLM_KEY'))
        os.environ['SITE_VLM_KEY'] = 'test-site-key'
        self.assertEqual(self.load()['_api_key'], 'test-site-key')

    def test_environment_only_configuration(self):
        import os
        os.environ.update(R2R_VLM_BASE_URL='http://localhost:9000/v1', R2R_VLM_MODEL='env-model', R2R_VLM_API_KEY='test-key')
        self.assertEqual(self.load()['model'], 'env-model')
        self.assertEqual(self.load()['_api_key'], 'test-key')
        with self.assertRaises(ValueError): self.load('missing')

    def test_named_profile_does_not_inherit_other_endpoint_credentials(self):
        import os
        self.save(dict(self.settings, api_key='default-only', profiles={
            'alternate': {'base_url':'http://localhost:9000/v1','model':'alternate','api_key_env':'ALTERNATE_KEY'}}))
        os.environ['R2R_VLM_BASE_URL'] = 'http://localhost:9999/v1'
        self.assertEqual(self.load()['base_url'], 'http://localhost:9999/v1')
        result = self.load('alternate')
        self.assertEqual(result['base_url'], 'http://localhost:9000/v1')
        self.assertEqual(result['_api_key'], '')
        with self.assertRaises(ValueError): self.load('unknown')

    def test_explicit_file_and_legacy_compatibility(self):
        import os
        self.save()
        path = self.save({'old':dict(self.settings, model='legacy')}, path=self.root/'legacy.json')
        os.environ['R2R_VLM_PROFILES_FILE'] = str(path)
        self.assertEqual(self.load('old')['model'], 'legacy')
        os.environ['R2R_MILESTONE_CONFIG'] = str(self.path)
        self.assertEqual(self.load()['model'], 'local-vlm')
        os.environ['R2R_MILESTONE_CONFIG'] = str(self.root / 'absent')
        with self.assertRaises(ValueError): self.load()

    def test_invalid_config_key_and_profile_rejected(self):
        for settings in ([], dict(self.settings, api_key='bad\nkey'), dict(self.settings, api_key_env='BAD-ENV'),
                         dict(self.settings, model=2), dict(self.settings, unknown=True)):
            self.save(settings)
            with self.assertRaises(ValueError): self.load()
        self.save()
        for name in ('../other', '', 2):
            with self.assertRaises(ValueError): self.load(name)

if __name__ == '__main__': unittest.main()
