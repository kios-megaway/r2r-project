"""Daemon-owned, versioned conversation history shared by Python and native handlers."""
import hashlib
import json
import os
import uuid
from .management import DaemonClient, DaemonError


class MemoryConflict(RuntimeError):
    """The model reply was based on an obsolete snapshot and was not committed."""


class MemoryCommitUnknown(RuntimeError):
    """A write lost its receipt. retry() replays that exact write, never the model."""
    def __init__(self, client, pending):
        super().__init__('memory commit outcome unknown; retry the retained write, not model generation')
        self.client, self.pending = client, _copy(pending)

    def retry(self):
        pending = _copy(self.pending)
        action = pending.pop('action')
        return self.client.request(action, **pending)


def _copy(value):
    return json.loads(json.dumps(value, ensure_ascii=False, allow_nan=False))


def _size(value):
    return len(json.dumps(value, ensure_ascii=False, allow_nan=False, separators=(',', ':')).encode())


class MemoryClient(DaemonClient):
    def __init__(self, *, socket_path=None, token=None, timeout=10, node=None):
        if token is None and os.environ.get('R2R_LOCAL_TOKEN_FILE'):
            with open(os.environ['R2R_LOCAL_TOKEN_FILE'], encoding='utf-8') as stream:
                token = stream.read(4097).strip()
            if len(token) > 4096:
                raise ValueError('oversized daemon token')
        super().__init__(socket_path=socket_path or os.environ.get('R2R_DAEMON_SOCKET', '/tmp/r2r_daemon.sock'),
                         token=token, timeout=timeout)
        self.node = node

    def request(self, action, **params):
        if self.node is not None:
            params['node'] = self.node
        return self.call('memory', dict(action=action, **params))

    def conversation(self, namespace, key='default', **limits):
        conversation = Memory(self, namespace, key)
        conversation.open(**limits)
        return conversation

    def list(self, namespace, *, offset=0, limit=100):
        return self.request('list', namespace=namespace, offset=offset, limit=limit)

    def stats(self):
        return self.request('stats')

    def gc(self):
        return self.request('gc')


class Memory:
    def __init__(self, client, namespace, key='default'):
        self.client, self.namespace, self.key = client, namespace, key

    def _call(self, action, **params):
        return self.client.request(action, namespace=self.namespace, key=self.key, **params)

    def open(self, **limits):
        """Create if absent. Opening an existing memory preserves its limits and TTL."""
        return self._call('open', **limits)

    def snapshot(self):
        return self._call('read')

    @staticmethod
    def messages(snapshot, *, max_bytes=131072, system=None):
        """Project newest whole turns; exceeding the newest-turn budget is explicit."""
        if type(max_bytes) is not int or max_bytes < 1:
            raise ValueError('max_bytes must be positive')
        prefix = [] if system is None else [dict(role='system', content=system)]
        selected = []
        for turn in reversed(snapshot['turns']):
            candidate = turn['messages'] + selected
            if _size(prefix + candidate) > max_bytes:
                if not selected:
                    raise ValueError('latest memory turn exceeds context budget; compact explicitly')
                break
            selected = candidate
        result = prefix + selected
        if _size(result) > max_bytes:
            raise ValueError('system message exceeds context budget')
        return _copy(result)

    def append(self, messages, *, expected, request_id, metadata=None):
        return self._write('append', expected, request_id, messages=messages, metadata=metadata or {})

    def replace(self, messages, *, expected, request_id, metadata=None):
        """Explicit compaction/import: atomically replace history against a snapshot."""
        return self._write('replace', expected, request_id, messages=messages, metadata=metadata or {})

    def clear(self, *, expected, request_id):
        return self._write('clear', expected, request_id)

    def delete(self, *, expected):
        return self._call('delete', memory_id=expected['memory_id'], expected_revision=expected['revision'])

    def _write(self, action, expected, request_id, **params):
        pending = dict(action=action, namespace=self.namespace, key=self.key,
                       memory_id=expected['memory_id'], expected_revision=expected['revision'],
                       request_id=request_id, **_copy(params))
        try:
            return self.client.request(**pending)
        except (OSError, DaemonError) as error:
            if isinstance(error, DaemonError) and error.code != 'MEMORY_UNAVAILABLE':
                raise
            raise MemoryCommitUnknown(self.client, pending) from error

    def run(self, content, complete, *, request_id=None, system=None, max_context_bytes=131072,
            cancelled=None):
        """One callback invocation, then one atomic user/assistant turn. Never retries a model.

        complete(messages) returns an assistant message or text. Collect streaming
        deltas in that callback and return only the final message. If the commit
        receipt is lost, MemoryCommitUnknown.retry() replays only that write.
        """
        request_id = request_id or uuid.uuid4().hex
        snapshot = self.snapshot()
        user = dict(role='user', content=_copy(content))
        identity = hashlib.sha256(json.dumps(dict(user=user, system=system), sort_keys=True,
            ensure_ascii=False, allow_nan=False).encode()).hexdigest()
        for turn in snapshot['turns']:
            if turn['request_id'] == request_id:
                if turn['metadata'].get('input_sha256') != identity:
                    raise ValueError('memory request ID reused with different input')
                return _copy(turn['messages'][-1])
        if cancelled and cancelled():
            raise InterruptedError('model call cancelled')
        messages = self.messages(snapshot, max_bytes=max_context_bytes, system=system)
        # Drop only complete historical turns to reserve space for the new input.
        while _size(messages + [user]) > max_context_bytes:
            old = snapshot['turns']
            if not old:
                raise ValueError('new input exceeds context budget')
            snapshot = dict(snapshot, turns=old[1:])
            messages = self.messages(snapshot, max_bytes=max_context_bytes, system=system)
        assistant = complete(messages + [user])
        if isinstance(assistant, str):
            assistant = dict(role='assistant', content=assistant)
        if not isinstance(assistant, dict) or assistant.get('role') != 'assistant':
            raise ValueError('complete must return assistant text or an assistant message')
        if cancelled and cancelled():
            raise InterruptedError('model result cancelled before memory commit')
        try:
            self.append([user, assistant], expected=snapshot, request_id=request_id,
                        metadata=dict(input_sha256=identity))
        except DaemonError as error:
            if error.code == 'MEMORY_CONFLICT':
                raise MemoryConflict('memory changed during generation; reply was not committed') from error
            raise
        return _copy(assistant)
