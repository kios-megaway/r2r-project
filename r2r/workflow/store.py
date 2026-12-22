"""Single-coordinator SQLite journal. Restart never replays physical calls."""
import fcntl
import json
import os
from pathlib import Path
import sqlite3
import time
import uuid

from .contracts import canonical, identifier


class RunStore:
    def __init__(self, path, *, read_only=False):
        self.path = Path(path).resolve()
        self.db = None
        self._lock = None
        if read_only:
            self.db = sqlite3.connect(self.path.as_uri() + '?mode=ro', uri=True)
            self.db.row_factory = sqlite3.Row
            try:
                self._check_version()
            except BaseException:
                self.close()
                raise
            return
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self._lock = open(str(self.path) + '.lock', 'a+b')
        try:
            fcntl.flock(self._lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.db = sqlite3.connect(str(self.path))
            os.chmod(self.path, 0o600)
            self.db.row_factory = sqlite3.Row
            self.db.execute('PRAGMA journal_mode=WAL')
            self.db.execute('PRAGMA synchronous=FULL')
            self.db.executescript('''
                CREATE TABLE IF NOT EXISTS metadata (version INTEGER NOT NULL);
                INSERT INTO metadata SELECT 1 WHERE NOT EXISTS (SELECT 1 FROM metadata);
                CREATE TABLE IF NOT EXISTS runs (
                    id TEXT PRIMARY KEY, request_key TEXT NOT NULL UNIQUE,
                    revision TEXT NOT NULL, definition TEXT NOT NULL, inputs TEXT NOT NULL,
                    state TEXT NOT NULL, output TEXT, error TEXT, created REAL NOT NULL);
                CREATE TABLE IF NOT EXISTS workflow_calls (
                    invocation_id TEXT PRIMARY KEY, run_id TEXT NOT NULL, node TEXT NOT NULL,
                    request TEXT NOT NULL, state TEXT NOT NULL, output TEXT);
                CREATE TABLE IF NOT EXISTS signals (
                    seq INTEGER PRIMARY KEY AUTOINCREMENT, event_id TEXT NOT NULL UNIQUE,
                    name TEXT NOT NULL, correlation TEXT NOT NULL, payload TEXT NOT NULL,
                    expires REAL NOT NULL);
                CREATE INDEX IF NOT EXISTS signals_match ON signals(name,correlation,seq);
                CREATE TABLE IF NOT EXISTS events (
                    seq INTEGER PRIMARY KEY AUTOINCREMENT, run_id TEXT NOT NULL,
                    kind TEXT NOT NULL, node TEXT, payload TEXT NOT NULL, time REAL NOT NULL);
            ''')
            self._check_version()
            with self.db:
                rows = self.db.execute("SELECT id FROM runs WHERE state IN ('PENDING','RUNNING')").fetchall()
                for row in rows:
                    self._terminal(row['id'], 'NEEDS_ATTENTION', None,
                                   {'code': 'COORDINATOR_RESTARTED'})
        except BaseException:
            self.close()
            raise

    def _check_version(self):
        rows = self.db.execute('SELECT version FROM metadata').fetchall()
        if len(rows) != 1 or rows[0][0] != 1:
            raise ValueError('unsupported workflow store version')

    def create(self, compiled, inputs, request_key, *, max_active=None, admission=None):
        identifier(request_key, 'request_key')
        encoded = canonical(inputs)
        with self.db:
            row = self.db.execute('SELECT * FROM runs WHERE request_key=?', (request_key,)).fetchone()
            if row:
                if row['revision'] != compiled.revision or row['inputs'] != encoded:
                    raise ValueError('request_key already exists with different revision or inputs')
                return row['id'], False
            if max_active is not None:
                count = self.db.execute("SELECT count(*) FROM runs WHERE state IN "
                                        "('PENDING','RUNNING','NEEDS_ATTENTION')").fetchone()[0]
                if count >= max_active:
                    from .events import AdmissionBusy
                    raise AdmissionBusy('workflow admission capacity exceeded')
            run_id = 'run_' + uuid.uuid4().hex
            self.db.execute('INSERT INTO runs VALUES (?,?,?,?,?,?,?,?,?)',
                            (run_id, request_key, compiled.revision, compiled.payload, encoded,
                             'PENDING', None, None, time.time()))
            self._event(run_id, 'RUN_CREATED', None, {'revision': compiled.revision})
            if admission is not None:
                self._event(run_id, 'EVENT_ADMITTED', None, admission)
            return run_id, True

    def _event(self, run_id, kind, node, payload):
        self.db.execute('INSERT INTO events(run_id,kind,node,payload,time) VALUES (?,?,?,?,?)',
                        (run_id, kind, node, canonical(payload), time.time()))

    def event(self, run_id, kind, node=None, payload=None):
        with self.db:
            self._event(run_id, kind, node, {} if payload is None else payload)

    def running(self, run_id):
        with self.db:
            changed = self.db.execute("UPDATE runs SET state='RUNNING' WHERE id=? AND state='PENDING'",
                                      (run_id,)).rowcount
            if changed != 1:
                raise ValueError('run is not pending')
            self._event(run_id, 'RUN_STARTED', None, {})

    def _terminal(self, run_id, state, output, error):
        changed = self.db.execute('UPDATE runs SET state=?, output=?, error=? WHERE id=? '
                                 "AND state IN ('PENDING','RUNNING')",
                                 (state, canonical(output), canonical(error), run_id)).rowcount
        if changed != 1:
            raise ValueError('run is already terminal or missing')
        self._event(run_id, 'RUN_' + state, None, {'output': output, 'error': error})

    def terminal(self, run_id, state, output=None, error=None):
        if state not in {'COMPLETED', 'FAILED', 'CANCELLED', 'NEEDS_ATTENTION'}:
            raise ValueError('invalid terminal state')
        with self.db:
            self._terminal(run_id, state, output, error)

    def get(self, run_id):
        row = self.db.execute('SELECT * FROM runs WHERE id=?', (run_id,)).fetchone()
        if row is None:
            raise KeyError(run_id)
        result = dict(row)
        result['schema_version'] = 'r2r.workflow.run.v1'
        for key in ('inputs', 'output', 'error', 'definition'):
            result[key] = json.loads(result[key]) if result[key] is not None else None
        return result

    def list(self, limit=50):
        if type(limit) is not int or not 1 <= limit <= 200:
            raise ValueError('limit must be 1..200')
        return [dict(row) for row in self.db.execute(
            'SELECT id, request_key, revision, state, created FROM runs ORDER BY created DESC LIMIT ?', (limit,))]

    def events(self, run_id, after=0, limit=200):
        self.get(run_id)
        if type(after) is not int or after < 0 or type(limit) is not int or not 1 <= limit <= 1000:
            raise ValueError('invalid event cursor or limit')
        result = []
        for row in self.db.execute('SELECT * FROM events WHERE run_id=? AND seq>? ORDER BY seq LIMIT ?',
                                   (run_id, after, limit)):
            event = dict(row)
            event['schema_version'] = 'r2r.workflow.event.v1'
            event['payload'] = json.loads(event['payload'])
            result.append(event)
        return result

    def begin_call(self, context, adapter, config, inputs, capability=None):
        request = canonical({'context': context.to_dict(), 'adapter': adapter,
                             'config': config, 'inputs': inputs})
        with self.db:
            if self.db.execute('SELECT 1 FROM workflow_calls WHERE invocation_id=?',
                               (context.invocation_id,)).fetchone():
                raise ValueError('workflow call must never be automatically replayed')
            self.db.execute('INSERT INTO workflow_calls VALUES(?,?,?,?,?,?)',
                            (context.invocation_id, context.run_id, context.node_path, request, 'ISSUED', None))
            self._event(context.run_id, 'CALL_ISSUED', context.node_path,
                        {'invocation_id': context.invocation_id, 'input': inputs, 'adapter': adapter,
                         'capability': capability})

    def finish_call(self, invocation_id, state, output=None):
        with self.db:
            self.db.execute('UPDATE workflow_calls SET state=?,output=? WHERE invocation_id=?',
                            (state, canonical(output), invocation_id))

    def calls(self, run_id):
        self.get(run_id)
        result = []
        for row in self.db.execute('SELECT * FROM workflow_calls WHERE run_id=? ORDER BY rowid', (run_id,)):
            call = dict(row)
            call['request'] = json.loads(call['request'])
            call['output'] = json.loads(call['output']) if call['output'] else None
            result.append(call)
        return result

    def resolve_run(self, run_id, state, code):
        if state not in ('CANCELLED', 'FAILED'):
            raise ValueError('reconciliation can only close, never resume a workflow')
        with self.db:
            changed = self.db.execute("UPDATE runs SET state=?,error=? WHERE id=? AND state='NEEDS_ATTENTION'",
                                      (state, canonical({'code': code}), run_id)).rowcount
            if changed:
                self._event(run_id, 'RUN_' + state, None, {'error': {'code': code}, 'reconciled': True})
        return self.get(run_id)

    def close(self):
        if self.db is not None:
            self.db.close()
            self.db = None
        if self._lock is not None and not self._lock.closed:
            self._lock.close()

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()
