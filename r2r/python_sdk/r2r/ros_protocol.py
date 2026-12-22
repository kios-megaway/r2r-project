"""Bounded request ledger. Terminal outcomes survive lost replies and bridge restarts."""
import copy
import collections
import fcntl
import hashlib
import json
import os
import sqlite3
import threading
import time
import uuid

TERMINAL = frozenset(('SUCCEEDED', 'ABORTED', 'CANCELED', 'REJECTED', 'UNKNOWN'))


class ProtocolError(Exception):
    def __init__(self, code, message):
        self.code = code
        super().__init__(message)


def encode(value):
    data = json.dumps(value, ensure_ascii=False, separators=(',', ':'), allow_nan=False).encode()
    if len(data) > 4 * 1024 * 1024:
        raise ProtocolError('TOO_LARGE', 'bridge message exceeds 4 MiB')
    return data


def serialized_size(value):
    try:
        import r2r_worker_zenoh as native
    except ImportError:
        return len(encode(value))
    if not callable(getattr(native, 'json_size', None)):
        return len(encode(value))
    try:
        return native.json_size(value)
    except (RuntimeError, OverflowError, TypeError):
        return len(encode(value))


def fingerprint(value):
    try:
        import r2r_worker_zenoh as native
    except ImportError:
        return hashlib.sha256(encode(value)).hexdigest()
    if not callable(getattr(native, 'json_fingerprint', None)):
        return hashlib.sha256(encode(value)).hexdigest()
    try:
        return native.json_fingerprint(value)
    except (RuntimeError, OverflowError, TypeError):
        return hashlib.sha256(encode(value)).hexdigest()


def result_wait_ms(request):
    value = request.get('result_wait_ms', 0)
    if type(value) is not int or not 0 <= value <= 10:
        raise ProtocolError('INVALID_REQUEST', 'result_wait_ms must be an integer in 0..10')
    return value


class Ledger:
    def __init__(self, path='', max_records=4096, retention_s=3600, max_bytes=64*1024*1024):
        self.epoch = uuid.uuid4().hex
        self.lock = threading.RLock()
        self.changed = threading.Condition(self.lock)
        self.records = {}
        self.sizes = {}
        self.total_bytes = 0
        self.active = collections.Counter()
        self.last_gc = 0
        self.max_records, self.retention, self.max_bytes = max_records, retention_s, max_bytes
        self.db = None
        self.lock_fd = None
        try:
            if path:
                directory = os.path.dirname(os.path.abspath(path))
                os.makedirs(directory, mode=0o700, exist_ok=True)
                self.lock_fd = os.open(path+'.lock', os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
                try:
                    fcntl.flock(self.lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BaseException:
                    os.close(self.lock_fd)
                    self.lock_fd = None
                    raise
                descriptor = os.open(path, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
                os.close(descriptor)
                os.chmod(path, 0o600)
                self.db = sqlite3.connect(path, check_same_thread=False)
                self.db.execute('PRAGMA journal_mode=DELETE')
                self.db.execute('PRAGMA synchronous=FULL')
                self.db.execute('PRAGMA secure_delete=ON')
                self.db.execute('CREATE TABLE IF NOT EXISTS requests (id TEXT PRIMARY KEY, body TEXT NOT NULL)')
                rows = self.db.execute('SELECT id, body FROM requests LIMIT ?', (max_records+1,)).fetchall()
                if len(rows) > max_records:
                    raise ValueError('existing ledger exceeds record limit')
                for ident, body in rows:
                    record = json.loads(body)
                    if record['state'] not in TERMINAL:
                        record.update(state='UNKNOWN', message='bridge restarted; execution outcome is unknown')
                    self.records[ident] = record
                    self.sizes[ident] = serialized_size(record)
                    self.total_bytes += self.sizes[ident]
                    self._save(record)
                self._gc()
                if self.total_bytes > self.max_bytes:
                    raise ValueError('existing ledger exceeds byte limit')
        except BaseException:
            self.close()
            raise

    def _save(self, record):
        if self.db:
            try:
                self.db.execute('INSERT OR REPLACE INTO requests VALUES (?, ?)',
                                (record['request_id'], encode(record).decode()))
                self.db.commit()
            except BaseException:
                self.db.rollback()
                raise

    def _gc(self, force=False):
        now = time.time()
        if not force and now-self.last_gc < 1:
            return
        self.last_gc = now
        for ident, record in list(self.records.items()):
            if record['state'] in TERMINAL and now - record['updated_at'] > self.retention:
                del self.records[ident]
                self.total_bytes -= self.sizes.pop(ident)
                if self.db:
                    self.db.execute('DELETE FROM requests WHERE id=?', (ident,))
        if self.db:
            self.db.commit()

    def submit(self, ident, target, payload, kind, *, max_pending=16, metadata=None):
        if (not isinstance(ident, str) or len(ident) != 32 or
                any(c not in '0123456789abcdef' for c in ident)):
            raise ProtocolError('INVALID_REQUEST', 'request_id must be 32 lowercase hex digits')
        identity = fingerprint(dict(target=target, payload=payload, kind=kind, metadata=metadata))
        with self.lock:
            self._gc(force=len(self.records) >= self.max_records)
            old = self.records.get(ident)
            if old:
                if old['fingerprint'] != identity:
                    raise ProtocolError('REQUEST_CONFLICT', 'request_id already belongs to another payload')
                return copy.deepcopy(old), False
            if (len(self.records) >= self.max_records or
                    self.active[target, kind] >= max_pending):
                raise ProtocolError('OVERLOADED', 'request capacity reached')
            record = dict(request_id=ident, target=target, kind=kind, fingerprint=identity,
                          state='PENDING', result=None, message='', cancel_requested=False,
                          cancel_accepted=False, feedback=[], feedback_sequence=0,
                          created_at=time.time(), updated_at=time.time(), metadata=metadata or {})
            size = serialized_size(record)
            if self.total_bytes + size > self.max_bytes:
                raise ProtocolError('OVERLOADED', 'request byte capacity reached')
            self._save(record)
            self.records[ident] = record
            self.sizes[ident] = size
            self.total_bytes += size
            self.active[target, kind] += 1
            return copy.deepcopy(record), True

    def get(self, ident):
        with self.lock:
            if ident not in self.records:
                raise ProtocolError('UNKNOWN_REQUEST', 'request is unknown or retention has expired')
            return copy.deepcopy(self.records[ident])

    def wait(self, ident, timeout_ms=1000):
        if type(timeout_ms) is not int or not 0 <= timeout_ms <= 2000:
            raise ProtocolError('INVALID_TIMEOUT', 'wait timeout must be 0..2000 ms')
        with self.changed:
            self.get(ident)  # Validate the identifier before waiting.
            self.changed.wait_for(lambda: ident not in self.records or self.records[ident]['state'] in TERMINAL, timeout_ms/1000)
            return self.get(ident)

    def resolve(self, ident, **changes):
        with self.lock:
            if self.records[ident]['state'] == 'UNKNOWN':
                changes['reconciled'] = True
            return self.update(ident, _resolve=True, **changes)

    def update(self, ident, _resolve=False, **changes):
        with self.lock:
            record = self.records[ident]
            if record['state'] in TERMINAL and not (_resolve and record['state'] == 'UNKNOWN'):
                return copy.deepcopy(record)
            candidate = dict(record, **changes, updated_at=time.time())
            try:
                size = serialized_size(candidate)
                if self.total_bytes - self.sizes[ident] + size > self.max_bytes:
                    raise ProtocolError('OVERLOADED', 'result exceeds ledger byte capacity')
                self._save(candidate)
            except Exception as error:
                uncertain = dict(record, state='UNKNOWN', result=None, feedback=[],
                                 message='outcome persistence failed: '+str(error)[:256], updated_at=time.time())
                uncertain_size = serialized_size(uncertain)
                self.active[record['target'], record['kind']] -= int(record['state'] not in TERMINAL)
                self.records[ident] = uncertain
                self.total_bytes += uncertain_size-self.sizes[ident]
                self.sizes[ident] = uncertain_size
                self.changed.notify_all()
                raise
            if (record['state'] in TERMINAL) != (candidate['state'] in TERMINAL):
                self.active[record['target'], record['kind']] += 1 if record['state'] in TERMINAL else -1
            self.records[ident] = candidate
            self.total_bytes += size-self.sizes[ident]
            self.sizes[ident] = size
            self.changed.notify_all()
            return copy.deepcopy(candidate)

    def feedback(self, ident, value, limit=64):
        with self.lock:
            record = self.records[ident]
            if record['state'] in TERMINAL:
                return
            sequence = record['feedback_sequence'] + 1
            feedback = (record['feedback'] + [dict(sequence=sequence, data=value)])[-limit:]
            self.update(ident, feedback=feedback, feedback_sequence=sequence)

    def close(self):
        if self.db:
            self.db.close()
            self.db = None
        if self.lock_fd is not None:
            os.close(self.lock_fd)
            self.lock_fd = None
