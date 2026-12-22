"""Built-in local goal ingress; single owner of the existing OperationPipeline.

External callers use authenticated daemon commands, not this private UNIX socket.
No application goal producer, Stream wiring, or new scheduler is required.
"""
import json
import os
from pathlib import Path
import queue
import socket
import stat
import time

import r2r
from r2r import R2RPrimitiveBase
from r2r.operations import OperationPipeline, clone, identifier, root_topic, result_event
from r2r.observations import ObservationWriter, decode


def audit_root():
    explicit = os.environ.get('R2R_OPERATION_AUDIT_DIR')
    if explicit is not None:
        if not Path(explicit).is_absolute():
            raise ValueError('absolute R2R_OPERATION_AUDIT_DIR required')
        return Path(explicit)
    xdg = os.environ.get('XDG_STATE_HOME', '')
    if xdg.startswith('/'):
        return Path(xdg) / 'r2r/operation-audit'
    home = os.environ.get('HOME', '')
    if not home.startswith('/'):
        raise ValueError('absolute HOME or audit directory required')
    return Path(home) / '.local/state/r2r/operation-audit'


class GoalSocket:
    """A bounded single local connection per poll, never a remote server."""
    def __init__(self, session_id):
        root = Path('/tmp') / ('r2r-goals-' + str(os.getuid()))
        try:
            root.mkdir(mode=0o700)
        except FileExistsError:
            pass
        info = root.lstat()
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
            raise ValueError('unsafe goal socket directory')
        self.path = root / (identifier(session_id) + '.sock')
        if len(os.fsencode(self.path)) >= 108:
            raise ValueError('goal socket path too long')
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.identity = None
        try:
            self.socket.bind(str(self.path))  # No unlink of another active/stale instance.
            os.chmod(self.path, 0o600)
            info = self.path.lstat()
            self.identity = (info.st_dev, info.st_ino)
            self.socket.listen(4)
            self.socket.settimeout(.03)
        except BaseException:
            self.close()
            raise

    def poll(self, handler):
        try:
            connection, _ = self.socket.accept()
        except socket.timeout:
            return
        with connection:
            connection.settimeout(.05)
            try:
                if hasattr(socket, 'SO_PEERCRED'):
                    import struct
                    _, uid, _ = struct.unpack('3i', connection.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
                    if uid != os.getuid():
                        return
                raw = bytearray()
                deadline = time.monotonic() + .1
                while not raw.endswith(b'\n'):
                    if time.monotonic() >= deadline or len(raw) >= 65536:
                        return
                    part = connection.recv(min(4096, 65536-len(raw)))
                    if not part:
                        return
                    raw.extend(part)
                request = decode(raw)
                response = handler(request)
                encoded = json.dumps(response, ensure_ascii=False, allow_nan=False).encode() + b'\n'
                if len(encoded) > 131072:
                    return
                connection.sendall(encoded)
            except (OSError, ValueError, TypeError):
                # A lost reply is ambiguous, never an instruction to repeat with a new ID.
                return

    def close(self):
        self.socket.close()
        if self.identity is not None:
            try:
                info = self.path.lstat()
                if (info.st_dev, info.st_ino) == self.identity:
                    self.path.unlink()
            except FileNotFoundError:
                pass
            self.identity = None


class GoalIngress:
    """Small admission adapter around OperationPipeline; no extra action state machine."""
    def __init__(self, pipeline, session_id):
        self.pipeline = pipeline
        self.session_id = session_id

    def handle(self, request):
        if not isinstance(request, dict) or request.get('session_id') != self.session_id:
            return {'accepted': False, 'code': 'INVALID_REQUEST'}
        command = request.get('command')
        if command == 'status':
            if set(request) - {'command', 'session_id', 'request_id'}:
                return {'accepted': False, 'code': 'INVALID_REQUEST'}
            if 'request_id' not in request:
                return {'session_id': self.session_id, 'ready': self.pipeline.available(),
                        'busy': self.pipeline.active is not None,
                        'state': 'RECOVERY_REQUIRED' if self.pipeline.poisoned else 'READY' if self.pipeline.available() else 'INITIALIZING'}
            try:
                rid = identifier(request['request_id'])
            except ValueError:
                return {'accepted': False, 'code': 'INVALID_REQUEST'}
            if rid in self.pipeline.results:
                return clone(self.pipeline.results[rid][1])
            if self.pipeline.active and self.pipeline.active['request_id'] == rid:
                return {'session_id': self.session_id, 'request_id': rid, 'status': 'RUNNING', 'scope': 'request'}
            return {'session_id': self.session_id, 'request_id': rid, 'status': 'NOT_FOUND', 'scope': 'request'}
        if command != 'submit' or set(request) != {'command', 'session_id', 'request_id', 'payload'}:
            return {'accepted': False, 'code': 'INVALID_REQUEST'}
        before = self.pipeline.active
        try:
            rid = identifier(request['request_id'])
            payload = clone(request['payload'])
            if len(json.dumps(payload, ensure_ascii=False).encode()) > 32768:
                return {'accepted': False, 'code': 'GOAL_TOO_LARGE'}
            reply = self.pipeline.submit(rid, payload)
            return dict(accepted=True, session_id=self.session_id, request_id=rid, result=reply)
        except (ValueError, TypeError):
            if before is None and self.pipeline.active is not None:
                raise RuntimeError('goal admission UNKNOWN; audit/dispatch failed')
            return {'accepted': False, 'code': 'CONFLICT_OR_INVALID_GOAL'}
        except RuntimeError:
            # Only admission failures are rejected; once active, dispatch/record
            # failures may already have had an effect and must remain UNKNOWN.
            if self.pipeline.active and self.pipeline.active.get('request_id') == request.get('request_id'):
                raise
            return {'accepted': False, 'code': 'RECOVERY_REQUIRED' if self.pipeline.poisoned else 'BUSY_OR_NOT_READY'}


class TaskService(R2RPrimitiveBase):
    def execute(self):
        session_id = identifier(self._session_id)
        root = root_topic(session_id, self.params['channel'])
        folder = audit_root() / session_id
        folder.mkdir(parents=True, exist_ok=True)
        events = queue.Queue(maxsize=256)
        overflow = [False]
        def receive(event):
            try:
                events.put_nowait(clone(event))
            except (ValueError, TypeError, queue.Full):
                overflow[0] = True
        writer = ObservationWriter(audit_root(), session_id, self._step_id,
                                   self.params['channel'], self.params['steps'])
        listener = None
        subscribed = False
        def record(event):
            writer.write(event)
            if not self.publish(root + '/results', event):
                raise RuntimeError('goal result publication failed')
        pipeline = OperationPipeline(session_id, self.params['steps'],
            lambda service, command: self.publish(root+'/command/'+service, command), record,
            timeout_s=self.params.get('operation_timeout_ms', 30000)/1000, require_protocol=True)
        try:
            subscribed = True
            if self.subscribe(root+'/events', receive) is False:
                raise RuntimeError('goal event subscription unavailable')
            listener = GoalSocket(session_id)
            ingress = GoalIngress(pipeline, session_id)
            deadline = time.monotonic() + self.params.get('ready_timeout_ms',30000)/1000
            ever_ready = False
            fault_recorded = False
            while not r2r.is_cancelled():
                if writer.failed:
                    raise RuntimeError('goal audit failed; no more work admitted')
                if overflow[0]:
                    pipeline.cancel()
                    raise RuntimeError('goal event overflow; explicit recovery required')
                for _ in range(256):
                    try:
                        pipeline.handle(events.get_nowait())
                    except queue.Empty:
                        break
                pipeline.tick()
                if pipeline.available():
                    ever_ready = True
                if not ever_ready and time.monotonic() >= deadline:
                    pipeline.poisoned = True
                if pipeline.poisoned and not fault_recorded:
                    record(result_event(session_id,'RECOVERY_REQUIRED','resource'))
                    fault_recorded = True
                listener.poll(ingress.handle)
            pipeline.cancel()
        finally:
            try:
                if listener is not None:
                    listener.close()
            finally:
                try:
                    if subscribed:
                        self.unsubscribe(root+'/events')
                finally:
                    writer.close()
        return self.create_result(False, 'Task service stopped; business outcomes are separate')
