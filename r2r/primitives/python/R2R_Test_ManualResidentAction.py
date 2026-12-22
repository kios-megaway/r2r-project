"""Manual execute()/while lifecycle fixture. No robot hardware or model weights.

Unlike the callback example, initialization and the business loop remain visibly
inside execute(). Only operation I/O and identities belong to OperationEndpoint.
"""
import json
from pathlib import Path
import os
import time

import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Test.ManualResidentAction', cost=.1, spec={
    'operation_protocol': 'r2r.operation.v1',
    'summary': 'TEST ONLY: primitive-owned execute/while with explicit READY, receive and completion',
    'args': [{'name': 'channel', 'type': 'string', 'required': True},
             {'name': 'evidence_dir', 'type': 'string', 'required': True},
             {'name': 'load_ms', 'type': 'int', 'default': 500},
             {'name': 'init_fail', 'type': 'bool', 'default': False}],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': []}, version="0.1.0", author="R2R Team")
class R2R_Test_ManualResidentAction(R2RPrimitiveBase):
    def execute(self):
        folder = Path(self.params['evidence_dir'])
        folder.mkdir(parents=True, exist_ok=True)

        def log(event, **data):
            record = dict(event=event, pid=os.getpid(), step_id=self._step_id,
                          time_ms=time.time_ns() // 1_000_000, **data)
            with (folder / (self._step_id + '.jsonl')).open('a') as f:
                f.write(json.dumps(record) + '\n')

        ops = self.operation_endpoint()
        original_emit = ops.emit

        def traced_emit(status, **fields):
            log(status, instance_id=ops.epoch, **fields)
            return original_emit(status, **fields)

        ops.emit = traced_emit
        resources = None
        try:
            with ops:
                log('load_started')
                deadline = time.monotonic() + self.params.get('load_ms', 500) / 1000
                while not r2r.is_cancelled() and time.monotonic() < deadline:
                    time.sleep(.02)
                if self.params.get('init_fail'):
                    raise RuntimeError('fixture initialization failure')
                resources = {'calls': 0}
                log('load_completed')
                if r2r.is_cancelled():
                    return self.create_result(False, 'Cancelled before resource READY')
                ops.ready()  # Only the primitive knows initialization really ended.

                # This is the author's loop, not a callback managed by a scheduler.
                while not r2r.is_cancelled():
                    request = ops.next_request(timeout_ms=100)
                    if request is None:
                        continue
                    if r2r.is_cancelled():
                        ops.fail(request, message='cancelled before action')
                        break
                    resources['calls'] += 1
                    payload = request['payload']
                    log('operation', request_id=request['request_id'], operation_id=request['operation_id'],
                        calls=resources['calls'], payload=payload)
                    if not isinstance(payload, dict):
                        ops.fail(request, message='fixture expects object payload')
                        continue
                    if payload.get('fail_action', False):
                        ops.fail(request, message='test action failure', data={'held': False})
                    else:
                        ops.complete(request, data={'held': True, 'target': payload.get('target'),
                                                    'calls': resources['calls'], 'worker_pid': os.getpid()})
        finally:
            # Resource ownership stays with the author; endpoint owns only I/O.
            if resources is not None:
                log('cleanup')
        return self.create_result(False, 'Manual resident fixture stopped')


UserPrimitive = R2R_Test_ManualResidentAction
