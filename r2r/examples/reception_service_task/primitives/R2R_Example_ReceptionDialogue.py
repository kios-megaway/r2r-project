"""Scripted speech interaction adapter used by the reception Task example."""
import json
import os
from pathlib import Path
import uuid
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.ReceptionDialogue', version='0.1.0', author='R2R', spec={
    "summary": "模拟迎宾语音交互；生产实现可连接 TTS、麦克风与 ASR",
    "args": [{"name": "report_path", "type": "string", "default": ""}],
    "request_schema": {
        "type": "object",
        "additionalProperties": False,
        "required": [],
        "properties": {
            "phase": {"type": "string"},
            "visitor_id": {"type": "string"},
            "prompt": {"type": "string"},
            "utterance": {"type": "string"},
        },
    },
    "inputs": [],
    "outputs": [],
    "waits": [],
    "emits": [],
    "result_channels": [
        {"name": "phase", "type": "string"},
        {"name": "transcript", "type": "string"},
        {"name": "status", "type": "string"},
        {"name": "load_id", "type": "string"},
        {"name": "call_index", "type": "int"},
    ],
})
class UserPrimitive(R2RPrimitiveBase):
    def setup(self):
        self.load_id = uuid.uuid4().hex
        self.calls = 0

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        if context.cancelled():
            return context.result(success=False, message='Dialogue cancelled')
        phase = request.get('phase', '')
        visitor_id = request.get('visitor_id', '')
        if not isinstance(phase, str) or not isinstance(visitor_id, str):
            return context.result(success=False, message='Invalid dialogue request')
        self.calls += 1
        transcript = request.get('utterance', '')
        if not isinstance(transcript, str):
            transcript = ''
        result = {
            'phase': phase,
            'transcript': transcript.strip(),
            'status': 'heard' if transcript.strip() else 'no_response',
            'load_id': self.load_id,
            'call_index': self.calls,
        }
        self._record(dict(result, visitor_id=visitor_id,
                          request_id=context.request_id))
        return result

    def _record(self, record):
        path = self.params.get('report_path', '')
        if path:
            target = Path(path)
            target.parent.mkdir(parents=True, exist_ok=True)
            with target.open('a') as stream:
                stream.write(json.dumps(record, ensure_ascii=False) + '\n')

    def teardown(self):
        self.load_id = None
