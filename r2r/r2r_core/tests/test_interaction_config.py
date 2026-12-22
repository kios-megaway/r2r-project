"""Task-local models, local token retrieval and camera evidence (no hardware/network)."""
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import time
import types
import unittest
from unittest.mock import patch

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'python_runtime'))
from r2r.interaction_tokens import provision_tokens, read_tokens, token_path
from r2r.camera import FrameStore, SnapshotCamera
from r2r.model_media import image_parts


class ConfigurationTests(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory();self.addCleanup(self.temp.cleanup)
        self.root=Path(self.temp.name)
        self.state=self.root/'state.db';self.tokens=token_path(self.state)

    def test_generated_token_is_stable_and_private(self):
        config={'clients':['app']}
        first=provision_tokens(config,self.tokens)
        self.assertEqual(first,provision_tokens(config,self.tokens))
        self.assertGreaterEqual(len(first['app']),32)
        self.assertEqual(stat.S_IMODE(self.tokens.stat().st_mode),0o600)
        with patch.dict(os.environ,{'TEST_INTERACTION_TOKEN':'x'*32}):
            current=provision_tokens({'client_token_env':{'external':'TEST_INTERACTION_TOKEN'}},self.tokens)
        self.assertEqual(read_tokens(self.tokens),current)
        self.assertNotIn('app',current)

    def test_gateway_uses_exact_cli_registry_and_second_instance_cannot_rotate(self):
        from r2r.interaction_gateway import Gateway
        from test_interaction_p0 import Backend
        backend=Backend();agents={'robot':{'task_id':'task','source':'speech'}}
        config={'clients':['app']}
        gateway=Gateway(agents,None,tasks=backend,sessions=backend,state_path=str(self.state),token_config=config)
        try:
            actual=read_tokens(self.tokens)['app']
            self.assertEqual(gateway.authenticate(actual),'app')
            with self.assertRaises(ValueError):
                Gateway(agents,None,tasks=backend,sessions=backend,state_path=str(self.state),
                        token_config={'clients':['another']})
            self.assertEqual(read_tokens(self.tokens)['app'],actual)
        finally:gateway.close()

    def test_token_file_permissions_links_and_bad_config_fail_closed(self):
        provision_tokens({'clients':['app']},self.tokens)
        self.tokens.chmod(0o644)
        with self.assertRaises(ValueError):read_tokens(self.tokens)
        self.tokens.chmod(0o600)
        link=self.root/'link';link.symlink_to(self.tokens)
        with self.assertRaises(OSError):read_tokens(link)
        for config in [{'clients':['x','x']},{'clients':['../x']},
                       {'clients':['x'],'client_token_env':{'x':'SECRET'}}]:
            with self.assertRaises(ValueError):provision_tokens(config,self.tokens)

    def test_cli_reads_effective_token_without_daemon_and_rejects_unsafe_file(self):
        build=Path(os.environ.get('R2R_TEST_BUILD',Path(__file__).resolve().parents[2]/'build-e2e'))
        cli=build/'bin/r2r_cli'
        if not cli.exists():self.skipTest('r2r_cli has not been built')
        config=self.root/'gateway.json';config.write_text(json.dumps({'state_path':str(self.state),'clients':['app']}))
        token=provision_tokens({'clients':['app']},self.tokens)['app']
        cmd=[str(cli),'interaction','token','app','--config',str(config)]
        got=subprocess.run(cmd,text=True,capture_output=True)
        self.assertEqual(got.returncode,0,got.stderr);self.assertEqual(got.stdout.strip(),token)
        got=subprocess.run(cmd+['--json'],text=True,capture_output=True)
        self.assertEqual(json.loads(got.stdout)['token'],token)
        self.tokens.chmod(0o644)
        got=subprocess.run(cmd,text=True,capture_output=True)
        self.assertNotEqual(got.returncode,0);self.assertNotIn(token,got.stdout+got.stderr)

    def test_primitive_packaging_rejects_interaction_credentials(self):
        from r2r_package_tool import checked_tree
        package=self.root/'package';package.mkdir()
        (package/'interaction.sqlite3.tokens.json').write_text('{}')
        with self.assertRaisesRegex(ValueError,'credentials'):checked_tree(package)

    def test_project_export_omits_interaction_credentials(self):
        import tarfile
        build=Path(os.environ.get('R2R_TEST_BUILD',Path(__file__).resolve().parents[2]/'build-e2e'))
        cli=build/'bin/r2r_cli'
        if not cli.exists():self.skipTest('r2r_cli has not been built')
        project=self.root/'project';archive=self.root/'project.tar.gz'
        result=subprocess.run([str(cli),'project','create',str(project)],text=True,capture_output=True)
        self.assertEqual(result.returncode,0,result.stderr)
        (project/'config'/'private.tokens.json').write_text('{"token":"must-not-export"}')
        result=subprocess.run([str(cli),'project','export',str(project),'-o',str(archive)],text=True,capture_output=True)
        self.assertEqual(result.returncode,0,result.stderr)
        with tarfile.open(archive) as tar:
            self.assertFalse(any(name.endswith('.tokens.json') for name in tar.getnames()))

    def test_frame_store_immutable_bounded_and_multimodal(self):
        store=FrameStore(str(self.root),'front',max_files=1);self.addCleanup(store.close)
        stamp=int(time.time()*1000);jpeg=b'\xff\xd8\xffmock-image'
        result=store.save(jpeg,stamp,640,480)
        file=self.root/result['image_ref']
        self.assertEqual(file.read_bytes(),jpeg)
        self.assertEqual(stat.S_IMODE(file.stat().st_mode),0o600)
        parts=image_parts({'evidence':[{'success':True,'fresh':True,'data':result}]},
                          {'image_root':str(self.root),'max_image_age_ms':5000})
        self.assertTrue(parts[0]['image_url']['url'].startswith('data:image/jpeg;base64,'))
        with self.assertRaisesRegex(ValueError,'cache full'):store.save(jpeg,stamp,640,480)
        self.assertEqual(file.read_bytes(),jpeg)
        os.utime(file,(time.time()-121,time.time()-121))
        result=store.save(jpeg,stamp,640,480)
        self.assertFalse(file.exists());self.assertNotEqual(result['image_ref'],str(file.relative_to(self.root)))
        with self.assertRaises(ValueError):FrameStore(str(self.root),'../escape')
        with self.assertRaises(ValueError):FrameStore(str(self.root),'front')

    def test_camera_service_captures_only_when_configured(self):
        class Frame:
            shape=(480,640,3)
            def copy(self):return self
        class Encoded:
            def tobytes(self):return b'\xff\xd8\xffmock-frame'
        class Capture:
            def __init__(self,device):self.released=False
            def set(self,*args):pass
            def isOpened(self):return True
            def read(self):time.sleep(.01);return True,Frame()
            def release(self):self.released=True
        cv=types.SimpleNamespace(VideoCapture=Capture,CAP_PROP_BUFFERSIZE=1,
            IMWRITE_JPEG_QUALITY=2,imencode=lambda *args:(True,Encoded()))
        with patch.dict(sys.modules,{'cv2':cv}):
            camera=SnapshotCamera(image_root=str(self.root))
            try:
                first=camera.snapshot();second=camera.snapshot()
                self.assertEqual(first['width'],640)
                self.assertNotEqual(first['image_ref'],second['image_ref'])
                self.assertLess(abs(first['observed_at_ms']-int(time.time()*1000)),1000)
            finally:camera.close()
            self.assertFalse(camera.thread.is_alive())


if __name__=='__main__':unittest.main()
