"""Deterministic VLM stand-in: one model owner, different stage prompts."""
import json
import os
import time
import uuid
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.SharedVLM', version='0.1.0', author='R2R', spec={
    "resident": False,
    "summary": "常驻 VLM 模拟：模型加载一次，每个阶段独立传入提示词和观察值",
    "args": [
        {"name": "weights", "type": "string", "default": "mock-v1"},
        {"name": "report", "type": "string", "default": ""},
    ],
    "request_schema": {
        "type": "object",
        "additionalProperties": False,
        "required": [],
        "properties": {
            "prompt": {"type": "string"},
            "delay_ms": {"type": "integer", "minimum": 0, "maximum": 5000},
            "depart_after_ms": {"type": "integer", "minimum": 0},
            "observation": {"type": "any"},
            "visitor_id": {
                "type": "any",
                "description": "Opaque visitor key (string or integer in these tasks)",
            },
            "choice": {"type": "any"},
            "previous": {"type": "any"},
            "sample_id": {"type": "string"},
            "confirm_stop": {"type": "boolean"},
            "stop_delay_ms": {"type": "integer", "minimum": 0, "maximum": 4000},
        },
    },
    "result_channels": [
        {"name": "weights", "type": "string"},
        {"name": "load_id", "type": "string"},
        {"name": "pid", "type": "int"},
        {"name": "call_index", "type": "int"},
        {"name": "request_id", "type": "string"},
        {"name": "prompt", "type": "string"},
        {"name": "visitor_id", "type": "any"},
        {"name": "choice", "type": "any"},
        {"name": "previous", "type": "any"},
        {"name": "observation", "type": "any"},
        {"name": "sample_id", "type": "any"},
        {"name": "activation", "type": "object"},
        {"name": "verdict", "type": "string"},
        {"name": "stop_receipt", "type": "object", "required": False},
    ],
    "inputs": [],
    "outputs": [],
    "waits": [],
    "emits": [{"name": "state"}],
})
class UserPrimitive(R2RPrimitiveBase):
    def setup(self):
        # A real implementation acquires a ResourceManager lease here, builds
        # the model from the pinned weights/config and releases it in cleanup.
        # Prompt text belongs in request.payload, never in this model identity.
        self.model = {'weights':self.params.get('weights','mock-v1'), 'load_id':uuid.uuid4().hex}
        self.calls = 0

    def execute(self):
        return self.execute_once()

    def serve(self, payload, context):
        self.calls += 1
        deadline = time.monotonic() + min(max(payload.get('delay_ms',0),0),5000)/1000
        departure = time.monotonic() + payload.get('depart_after_ms', 5001)/1000
        reported_departure = False
        while time.monotonic() < deadline and not context.cancelled():
            if not reported_departure and time.monotonic() >= departure:
                reported_departure = True
                self.emit_signal('state', {'present': False})
            time.sleep(.005)
        observation = payload.get('observation')
        result = dict(self.model, pid=os.getpid(), call_index=self.calls,
            request_id=context.request_id, prompt=payload.get('prompt',''),
            visitor_id=payload.get('visitor_id'), choice=payload.get('choice'),
            previous=payload.get('previous'), observation=observation, sample_id=payload.get('sample_id'),
            activation=context.activation,
            verdict='match' if observation is True else 'no_match' if observation is False else 'uncertain')
        if payload.get('confirm_stop') and (context.cancelled() or context.device_grants):
            # Simulate an acknowledgment arriving after a phase stop deadline.
            time.sleep(min(max(payload.get('stop_delay_ms', 100), 0), 4000) / 1000)
            result.update(context.stopped(evidence={'controller_state': 'STOPPED'}))
        if self.params.get('report'):
            with open(self.params['report'],'a') as out:
                out.write(json.dumps(result)+'\n')
        return result

    def teardown(self):
        self.model = None
