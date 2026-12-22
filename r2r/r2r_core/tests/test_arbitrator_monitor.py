"""Monitor code belongs to the arbitrator; framework owns bounded execution."""
import json
from pathlib import Path
import sys
import threading
import time
import unittest
if '--standalone' in sys.argv:sys.argv.remove('--standalone')
else:sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'python_runtime'))
import r2r
from r2r.monitoring import MonitorRunner, MonitorSample, MonitorContext
from r2r.msg import message_class
from r2r.camera import camera_message
from r2r.lifecycle import StepLifecycle
from r2r.invocation import declare_service


def wait(predicate, timeout=2):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        if predicate():return
        time.sleep(.005)
    raise AssertionError('monitor condition timed out')


class Fake(r2r.Arbitrator):
    def __init__(self):
        self.params={};self._session_id='session';self._step_id='';self.subscriptions={};self.events=[];self.calls=[]
    def setup(self):pass
    def subscribe(self, topic, callback, **kwargs):self.subscriptions[topic]=(callback,kwargs);return True
    def unsubscribe(self, topic):self.subscriptions.pop(topic,None)
    def emit_task_event(self, source, data, **kwargs):self.events.append((source,data,kwargs));return True
    def monitor(self, sample, context):
        self.calls.append(sample)
        return r2r.Detection('visitor',sample.message.data,{'count':int(sample.message.data)})
    def close_resources(self):pass
    def _release_exclusive_devices(self):pass


def config(**options):
    value={'source':'monitor_task','conditions':{'visitor':'Person present'},
           'inputs':{'front':{'topic':'camera/{session}','type':'std_msgs/msg/Bool','max_age_ms':500}},
           'interval_ms':1,'timeout_ms':100,'stable_ms':0,'release_ms':0,'cooldown_ms':0}
    value.update(options);return value


class MonitorTests(unittest.TestCase):
    def start(self, primitive=None, **options):
        primitive=primitive or Fake();runner=MonitorRunner(primitive,config(**options)).start()
        self.addCleanup(runner.close)
        return primitive,runner
    def send(self, runner, value):
        runner.receive('front',runner.config['inputs']['front'],message_class('std_msgs/msg/Bool')(data=value))
    def test_method_inference_and_old_arbitration_compatibility(self):
        spec={'arbitration_protocol':'r2r.arbitration.v2'};declare_service(spec,Fake)
        self.assertEqual(spec['arbitration']['monitor_protocol'],'r2r.arbitration.monitor.v1')
        automatic={};declare_service(automatic,Fake)
        self.assertEqual(automatic['arbitration_protocol'],'r2r.arbitration.v2')
        self.assertEqual(r2r.Arbitrator().monitor_status(),{'state':'DISABLED'})
    def test_monitor_uses_standard_samples_and_private_generated_source(self):
        primitive,runner=self.start()
        self.send(runner,True);wait(lambda:len(primitive.events)==1)
        self.assertEqual(primitive.calls[0].input,'front')
        self.assertEqual(primitive.events[0][0],'monitor_task')
        self.assertEqual(primitive.events[0][1]['key'],'visitor')
        self.assertEqual(primitive.events[0][1]['result'],{'count':1})
        self.assertNotEqual(threading.current_thread().name,runner.thread.name)
        self.assertEqual(next(iter(primitive.subscriptions.values()))[1]['queue_max_messages'],1)
        self.send(runner,True);wait(lambda:len(primitive.calls)==2)
        self.assertEqual(len(primitive.events),1)
        self.send(runner,False);wait(lambda:len(primitive.calls)==3)
        self.send(runner,True);wait(lambda:len(primitive.events)==2)
        self.assertNotEqual(primitive.events[0][2]['event_id'],primitive.events[1][2]['event_id'])
    def test_initial_conditions_are_explicitly_unknown(self):
        _,runner=self.start()
        self.assertEqual(runner.snapshot()['conditions'],{'visitor':{'present':None}})
        self.assertEqual(runner.snapshot()['processed'],0)
    def test_shutdown_unsubscribes_and_no_callback_after_close(self):
        primitive,runner=self.start();runner.close();self.send(runner,True)
        self.assertFalse(primitive.subscriptions);self.assertFalse(primitive.events)
        self.assertEqual(runner.snapshot()['state'],'STOPPED')
    def test_slow_monitor_keeps_one_latest_sample(self):
        entered=threading.Event();release=threading.Event()
        class Slow(Fake):
            def monitor(self,sample,context):
                self.calls.append(sample);entered.set();release.wait(.2);return None
        primitive,runner=self.start(Slow(),timeout_ms=500)
        self.send(runner,True);self.assertTrue(entered.wait(1))
        for _ in range(100):self.send(runner,False)
        self.assertEqual(runner.snapshot()['pending_inputs'],1)
        release.set();wait(lambda:len(primitive.calls)==2)
        self.assertFalse(primitive.calls[-1].message.data)
    def test_exception_invalid_result_and_timeout_do_not_trigger(self):
        class Broken(Fake):
            def monitor(self,sample,context):
                self.calls.append(sample)
                if len(self.calls)==1:raise RuntimeError('broken')
                if len(self.calls)==2:return r2r.Detection('not_authorized',True)
                time.sleep(.03);return r2r.Detection('visitor',True)
        primitive,runner=self.start(Broken(),timeout_ms=10)
        for count in range(1,4):
            self.send(runner,True);wait(lambda:runner.snapshot()['errors']==count)
        self.assertEqual(primitive.events,[])
    def test_stale_and_wrong_type_rejected_before_user_code(self):
        primitive,runner=self.start()
        runner.receive('front',runner.config['inputs']['front'],{'data':True})
        self.assertEqual(runner.snapshot()['rejected'],1);self.assertFalse(primitive.calls)
    def test_unknown_resets_stability_and_silence_is_not_departure(self):
        class Uncertain(Fake):
            def monitor(self,sample,context):
                self.calls.append(sample)
                return None if len(self.calls)==2 else r2r.Detection('visitor',True)
        primitive,runner=self.start(Uncertain(),stable_ms=70)
        self.send(runner,True);wait(lambda:len(primitive.calls)==1)
        time.sleep(.05);self.send(runner,True);wait(lambda:len(primitive.calls)==2)
        time.sleep(.04);self.send(runner,True);wait(lambda:len(primitive.calls)==3)
        self.assertFalse(primitive.events)
        time.sleep(.08);self.send(runner,True);wait(lambda:len(primitive.events)==1)
        time.sleep(.55)
        self.assertIsNone(runner.snapshot()['conditions']['visitor']['present'])
        self.assertEqual(len(primitive.events),1)
    def test_lifecycle_manages_monitor_without_user_super_calls(self):
        primitive=Fake();primitive.params['__arbitration_monitor']=config()
        lifecycle=StepLifecycle(primitive,resident=True).start()
        try:
            lifecycle.initialize()
            self.assertIn('monitor',lifecycle.snapshot()['health']['details'])
            lifecycle.release();self.assertFalse(primitive.subscriptions)
        finally:lifecycle.close()
    def test_optional_monitor_is_not_started_for_ordinary_arbiter(self):
        primitive=Fake();lifecycle=StepLifecycle(primitive,resident=True).start()
        try:
            lifecycle.initialize();self.assertFalse(hasattr(primitive,'_arbitration_monitor'))
            lifecycle.release()
        finally:lifecycle.close()
    def test_image_payload_honors_per_input_byte_limit(self):
        primitive,runner=self.start(inputs={'front':{'topic':'camera/front',
            'type':'sensor_msgs/msg/CompressedImage','max_bytes':8}})
        image=camera_message(b'\xff\xd8\xfftoo-large',
                             {'source_id':'front','captured_at_unix_ms':int(time.time()*1000)})
        runner.receive('front',runner.config['inputs']['front'],image)
        self.assertEqual(runner.snapshot()['rejected'],1)
        self.assertFalse(primitive.calls)

    def test_multiple_inputs_keep_independent_stability_and_freshness(self):
        class Multi(Fake):
            def monitor(self,sample,context):
                self.calls.append(sample)
                return r2r.Detection(sample.input,sample.message.data)
        primitive,runner=self.start(Multi(),conditions={'front':'front','rear':'rear'},
            inputs={key:{'topic':key,'type':'std_msgs/msg/Bool','max_age_ms':age}
                    for key,age in [('front',200),('rear',1000)]},stable_ms=30)
        def send(key):
            count=len(primitive.calls)
            runner.receive(key,runner.config['inputs'][key],message_class('std_msgs/msg/Bool')(data=True))
            wait(lambda:len(primitive.calls)>count)
        send('front');send('rear');time.sleep(.05);send('front');send('rear')
        wait(lambda:len(primitive.events)==2)
        time.sleep(.22)
        status=runner.snapshot()['conditions']
        self.assertIsNone(status['front']['present'])
        self.assertTrue(status['rear']['present'])

    def test_unknown_invalidates_status_without_rearming_active_condition(self):
        class Uncertain(Fake):
            def monitor(self,sample,context):
                self.calls.append(sample)
                return None if len(self.calls)==2 else r2r.Detection('visitor',True)
        primitive,runner=self.start(Uncertain())
        self.send(runner,True);wait(lambda:runner.snapshot()['processed']==1)
        self.assertTrue(runner.snapshot()['conditions']['visitor']['present'])
        self.send(runner,True);wait(lambda:runner.snapshot()['processed']==2)
        self.assertIsNone(runner.snapshot()['conditions']['visitor']['present'])
        self.send(runner,True);wait(lambda:runner.snapshot()['processed']==3)
        self.assertEqual(len(primitive.events),1)

    def test_publish_does_not_hold_monitor_lock(self):
        runner_ref=[]
        class Publisher(Fake):
            def emit_task_event(self,*args,**kwargs):
                done=threading.Event()
                thread=threading.Thread(target=lambda:(runner_ref[0].snapshot(),done.set()))
                thread.start()
                if not done.wait(1):raise RuntimeError('monitor lock held during publication')
                thread.join()
                return super().emit_task_event(*args,**kwargs)
        primitive,runner=self.start(Publisher());runner_ref.append(runner)
        self.send(runner,True);wait(lambda:len(primitive.events)==1)
        self.assertEqual(runner.snapshot()['errors'],0)

    def test_model_detector_uses_image_not_task_action_context(self):
        from r2r.model_detection import ModelDetector
        from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
        requests=[]
        class Handler(BaseHTTPRequestHandler):
            def log_message(self,*args):pass
            def do_POST(self):
                body=json.loads(self.rfile.read(int(self.headers['Content-Length'])));requests.append(body)
                content={'visitor':True}
                raw=json.dumps({'choices':[{'finish_reason':'stop','message':{'content':json.dumps(content)}}]}).encode()
                self.send_response(200);self.send_header('Content-Length',str(len(raw)));self.end_headers();self.wfile.write(raw)
        server=ThreadingHTTPServer(('127.0.0.1',0),Handler)
        thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
        try:
            detector=ModelDetector({'endpoint':f'http://127.0.0.1:{server.server_port}/chat','model':'test'})
            now=int(time.time()*1000);image=camera_message(b'\xff\xd8\xfftest',{'source_id':'front','captured_at_unix_ms':now})
            sample=MonitorSample('front',image,now,now,image._type)
            result=detector.detect(sample,MonitorContext(threading.Event(),1000,{'visitor':'person present'}))
            self.assertEqual(result,[r2r.Detection('visitor',True)])
            self.assertTrue(requests[0]['messages'][1]['content'][1]['image_url']['url'].startswith('data:image/jpeg;base64,'))
        finally:server.shutdown();server.server_close();thread.join()


if __name__=='__main__':unittest.main()
