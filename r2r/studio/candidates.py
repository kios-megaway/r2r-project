"""Local, explicit Flow candidates. No automatic execution, retry or promotion."""
from __future__ import annotations
import copy
import difflib
from contextlib import contextmanager
import json
import sqlite3
import threading
import uuid
import yaml
from datetime import datetime, timezone
from pathlib import Path

from flow_assets import (clean_plan, digest, identifier, make_lock, no_secrets,
                         prepare_plan, require, strict_json, strict_yaml, verify_lock)


def now():
    return datetime.now(timezone.utc).isoformat()


def uid(prefix):
    return prefix + '_' + uuid.uuid4().hex


def text(value):
    return json.dumps(value, ensure_ascii=False, indent=2, allow_nan=False)


def summary(attempts):
    if not attempts:
        return {'status': 'UNTESTED', 'count': 0}
    states = {a['status'] for a in attempts}
    status = next((s for s in ('FAILED', 'UNKNOWN', 'RUNNING') if s in states), 'PASSED')
    return {'status': status, 'count': len(attempts),
            'passed': sum(a['status'] == 'PASSED' for a in attempts),
            'failed': sum(a['status'] == 'FAILED' for a in attempts)}


def diff(before, after):
    before_text = json.dumps(before, ensure_ascii=False, indent=2, sort_keys=True, allow_nan=False)
    after_text = json.dumps(after, ensure_ascii=False, indent=2, sort_keys=True, allow_nan=False)
    return '\n'.join(difflib.unified_diff(before_text.splitlines(), after_text.splitlines(),
                                        fromfile='baseline', tofile='candidate', lineterm=''))


def evidence_index(ep):
    # Never persist goal payloads, base64 images or arbitrary event bodies.
    return {key: copy.deepcopy(ep.get(key)) for key in ('episode_id', 'identity', 'flow_ref', 'integrity')} | {
        'status': ep.get('execution', {}).get('status', 'UNKNOWN'),
        'checks': [{k: copy.deepcopy(c[k]) for k in
                    ('logical_step_id', 'evaluation_id', 'operation_id', 'verdict', 'evidence', 'evidence_ref') if k in c}
                   for c in ep.get('verification', {}).get('checks', [])]}


class Store:
    def __init__(self, path):
        self.path = Path(path)
        self.path.parent.mkdir(parents=True, exist_ok=True)
        with self.connect() as db:
            db.executescript('''
              CREATE TABLE IF NOT EXISTS candidates(id TEXT PRIMARY KEY, data TEXT NOT NULL);
              CREATE TABLE IF NOT EXISTS versions(id TEXT PRIMARY KEY, candidate TEXT NOT NULL, data TEXT NOT NULL);
              CREATE TABLE IF NOT EXISTS attempts(id TEXT PRIMARY KEY, candidate TEXT NOT NULL, data TEXT NOT NULL);
            ''')
        self.path.chmod(0o600)

    @contextmanager
    def connect(self):
        db = sqlite3.connect(self.path, timeout=5)
        try:
            with db:
                yield db
        finally:
            db.close()

    def insert(self, table, data):
        with self.connect() as db:
            if table == 'candidates':
                db.execute('INSERT INTO candidates VALUES (?,?)', (data['id'], text(data)))
            else:
                db.execute(f'INSERT INTO {table} VALUES (?,?,?)', (data['id'], data['candidate_id'], text(data)))

    def create_candidate(self, candidate, version):
        with self.connect() as db:
            db.execute('INSERT INTO candidates VALUES (?,?)', (candidate['id'], text(candidate)))
            db.execute('INSERT INTO versions VALUES (?,?,?)', (version['id'], candidate['id'], text(version)))

    def get(self, table, key):
        identifier(key)
        with self.connect() as db:
            row = db.execute(f'SELECT data FROM {table} WHERE id=?', (key,)).fetchone()
        require(row is not None, f'{table} record not found')
        return json.loads(row[0])

    def all(self, table, candidate=None):
        with self.connect() as db:
            rows = db.execute(f'SELECT data FROM {table}' + (' WHERE candidate=?' if candidate else '') + ' ORDER BY rowid',
                              (candidate,) if candidate else ()).fetchall()
        return [json.loads(row[0]) for row in rows]

    def update_attempt(self, data):
        with self.connect() as db:
            db.execute('UPDATE attempts SET data=? WHERE id=?', (text(data), data['id']))


class Candidates:
    FIELDS = {
        'candidate_list': set(), 'candidate_get': {'candidate_id'}, 'candidate_export': {'candidate_id'},
        'candidate_create': {'plan_text', 'session_id', 'request_ids'},
        'candidate_save': {'candidate_id', 'parent_version', 'plan_text'},
        'candidate_check': {'candidate_id', 'version_id', 'environment_id'},
        'candidate_run': {'candidate_id', 'version_id', 'environment_id', 'confirmed'},
        'candidate_submit': {'attempt_id', 'payload', 'confirmed'},
        'candidate_refresh': {'attempt_id'},
    }

    def __init__(self, path, source, environments):
        self.store = Store(path)
        self.source = source
        self.environments = environments  # Explicit server-owned Bridge instances.
        self.mutex = threading.Lock()

    def detail(self, cid):
        candidate = self.store.get('candidates', cid)
        versions = self.store.all('versions', cid)
        attempts = self.store.all('attempts', cid)
        verification = {v['id']: {kind: summary([a for a in attempts if a['version_id'] == v['id'] and a['kind'] == kind])
                                  for kind in ('static', 'runtime')} for v in versions}
        return {'candidate': candidate, 'versions': versions, 'attempts': attempts, 'verification': verification,
                'scope': 'Configured Flow execution and evidence only; not approval, deployment or physical safety acceptance'}

    def version(self, cid, vid):
        version = self.store.get('versions', vid)
        require(version['candidate_id'] == cid, 'version belongs to another candidate')
        verify_lock(version['lock'])
        return version

    def add_version(self, cid, parent, lock, base, persist=True):
        record = {'id': uid('version'), 'candidate_id': cid, 'parent_version': parent,
                  'created_at': now(), 'lock': lock, 'plan_text': yaml.safe_dump(lock['plan'], allow_unicode=True, sort_keys=False),
                  'diff_base': diff(base['plan'], lock['plan'])}
        previous = self.store.get('versions', parent)['lock'] if parent else base
        record['diff_parent'] = diff(previous['plan'], lock['plan'])
        if persist:
            self.store.insert('versions', record)
        return record

    def environment(self, eid):
        require(eid in self.environments, 'select a configured test environment')
        return self.environments[eid]['bridge']

    async def dispatch(self, command, params):
        require(command in self.FIELDS and isinstance(params, dict) and set(params) == self.FIELDS[command],
                'unsupported candidate command or fields')
        require(self.mutex.acquire(blocking=False), 'candidate operation busy; refresh later')
        try:
            return await self._dispatch(command, params)
        finally:
            self.mutex.release()

    async def _dispatch(self, command, p):
        if command == 'candidate_list':
            return {'candidates': self.store.all('candidates'), 'environments': [
                {'id': key, 'label': value['label'], 'kind': value['kind']}
                for key, value in self.environments.items()]}
        if command == 'candidate_export':
            report = {'schema': 'r2r.candidate-report.v1', 'exported_at': now(), **self.detail(p['candidate_id'])}
            return {'filename': p['candidate_id'] + '-report.json', 'content': text(report)}
        if command == 'candidate_get':
            return self.detail(p['candidate_id'])
        if command == 'candidate_create':
            identifier(p['session_id'])
            ids = p['request_ids']
            require(isinstance(ids, list) and 1 <= len(ids) <= 20 and all(isinstance(i, str) for i in ids)
                    and len(set(ids)) == len(ids), 'select 1..20 distinct requests')
            for rid in ids:
                identifier(rid)
            require(isinstance(p['plan_text'], str), 'original locked JSON plan required')
            plan = strict_json(p['plan_text'].encode())
            require(isinstance(plan, dict), 'original plan must be an object')
            lock = plan.get('metadata', {}).get('flow_lock')
            require(lock is not None, '原运行缺少版本快照：请导入对应的 locked JSON plan，不会用当前画布冒充原版')
            ref = verify_lock(lock)
            require(plan.get('metadata', {}).get('flow_ref') == ref and digest(clean_plan(plan)) == digest(lock['plan']),
                    'original plan does not match its content lock')
            require('operations' in plan, 'candidate v1 requires an operations task')
            report = await self.source.dispatch('report', {'session_id': p['session_id']})
            require(report['summary'].get('session_id') == p['session_id'] and report['summary'].get('flow_ref') == ref,
                    'selected run does not match original Flow revision')
            origins = []
            for rid in ids:
                matches = [ep for ep in report['episodes'] if ep.get('identity', {}).get('request_id') == rid
                           and ep['identity'].get('session_id') == p['session_id'] and ep.get('flow_ref') == ref]
                require(len(matches) == 1, 'request missing, ambiguous or revision mismatch')
                origins.append(evidence_index(matches[0]))
            no_secrets(lock)
            cid = uid('candidate')
            candidate = {'id': cid, 'created_at': now(), 'base_lock': lock, 'origins': origins,
                         'source_flow_ref': ref, 'name': lock['flow_id'] + ' 改进候选'}
            version = self.add_version(cid, None, lock, lock, persist=False)
            self.store.create_candidate(candidate, version)
            return self.detail(cid)
        if command == 'candidate_save':
            candidate = self.store.get('candidates', p['candidate_id'])
            parent = self.version(candidate['id'], p['parent_version'])
            latest = self.store.all('versions', candidate['id'])[-1]
            require(parent['id'] == latest['id'], 'candidate changed; reload before saving')
            require(isinstance(p['plan_text'], str), 'plan_text must be YAML or JSON text')
            try:
                plan = strict_yaml(p['plan_text'].encode())
            except yaml.YAMLError as exc:
                raise ValueError('候选 YAML 语法错误，请检查缩进和字段') from exc
            require(isinstance(plan, dict), 'candidate task must be an object')
            require('operations' in plan, 'candidate v1 requires operations')
            require(not any(k in plan.get('metadata', {}) for k in ('flow_lock', 'flow_ref', 'context_id')),
                    'edit task configuration only, not Flow identity')
            # Keep captured interfaces stable: adding a new primitive requires a separately captured base.
            catalog = list(candidate['base_lock']['capabilities'].values())
            lock = make_lock(plan, candidate['base_lock']['flow_id'], catalog)
            require(lock['revision'] != parent['lock']['revision'], '配置未改变，无需生成新版本')
            self.add_version(candidate['id'], parent['id'], lock, candidate['base_lock'])
            return self.detail(candidate['id'])
        if command in ('candidate_check', 'candidate_run'):
            version = self.version(p['candidate_id'], p['version_id'])
            target = self.environment(p['environment_id'])
            if command == 'candidate_run':
                require(p['confirmed'] is True, 'explicit test confirmation required')
                checks = [a for a in self.store.all('attempts', p['candidate_id']) if a['version_id'] == version['id']
                          and a['environment_id'] == p['environment_id'] and a['kind'] == 'static']
                require(checks and checks[-1]['status'] == 'PASSED', 'run static checks in this environment first')
                pending = [a for a in self.store.all('attempts') if a['environment_id'] == p['environment_id']
                           and a['kind'] == 'runtime' and a['status'] not in ('PASSED', 'FAILED')]
                require(not pending, 'test environment has an unfinished/unknown attempt; query it, do not resend')
            validation = await target.dispatch('validate', {'plan': prepare_plan(version['lock'])})
            attempt = {'id': uid('test'), 'candidate_id': p['candidate_id'], 'version_id': version['id'],
                       'revision': version['lock']['revision'], 'environment_id': p['environment_id'],
                       'environment': {k: self.environments[p['environment_id']][k] for k in ('label', 'kind', 'identity')},
                       'created_at': now(), 'kind': 'static' if command == 'candidate_check' else 'runtime',
                       'validation': validation, 'status': 'PASSED' if validation.get('valid') is True else 'FAILED'}
            if command == 'candidate_check' or attempt['status'] == 'FAILED':
                self.store.insert('attempts', attempt)
                return self.detail(p['candidate_id'])
            attempt.update(status='UNKNOWN', phase='START_UNKNOWN', context_id=uid('test_start'),
                           request_id=uid('test_goal'), session_id=None, submitted=False)
            self.store.insert('attempts', attempt)  # BEFORE any side effect.
            try:
                response = await target.dispatch('start', {'plan': prepare_plan(version['lock']), 'context_id': attempt['context_id']})
                if response.get('started') is False:
                    attempt.update(status='FAILED', phase='VALIDATION_FAILED', validation=response.get('validation'))
                else:
                    identifier(response.get('session_id'))
                    attempt.update(session_id=response['session_id'], phase='WAIT_READY', status='RUNNING')
            except Exception:
                attempt['message'] = '启动结果未知；仅查询原 context，不重新启动'
            self.store.update_attempt(attempt)
            return self.detail(p['candidate_id'])
        attempt = self.store.get('attempts', p['attempt_id'])
        require(attempt['kind'] == 'runtime', 'not a runtime test')
        target = self.environment(attempt['environment_id'])
        require(attempt['environment']['identity'] == self.environments[attempt['environment_id']]['identity'],
                'test environment configuration changed; restore original environment before querying')
        if command == 'candidate_submit':
            require(p['confirmed'] is True and not attempt['submitted'] and attempt['session_id']
                    and attempt['status'] not in ('PASSED', 'FAILED'), 'test already submitted or not ready')
            require(isinstance(p['payload'], dict) and len(text(p['payload']).encode()) <= 32768, 'test payload must be an object <=32 KiB')
            no_secrets(p['payload'])
            state = await target.dispatch('status', {'session_id': attempt['session_id']})
            require(state.get('session_id') == attempt['session_id'] and state.get('ready') is True and not state.get('busy'), 'test resources not READY')
            attempt.update(submitted=True, status='UNKNOWN', phase='SUBMIT_UNKNOWN', payload_digest=digest(p['payload']))
            self.store.update_attempt(attempt)
            try:
                response = await target.dispatch('submit', {'session_id': attempt['session_id'], 'request_id': attempt['request_id'], 'payload': p['payload']})
                require(response.get('session_id', attempt['session_id']) == attempt['session_id'] and
                        response.get('request_id', attempt['request_id']) == attempt['request_id'], 'response identity mismatch')
                if response.get('accepted') is True:
                    attempt.update(status='RUNNING', phase='EXECUTING')
                elif response.get('accepted') is False:
                    attempt.update(status='FAILED', phase='REJECTED')
            except Exception:
                attempt['message'] = '提交结果未知；仅查询原 request，不重发'
        elif attempt['status'] not in ('PASSED', 'FAILED'):
            try:
                await self.refresh(attempt, target)
            except Exception:
                attempt.update(status='FAILED' if attempt['status'] == 'FAILED' else 'UNKNOWN',
                               message='查询未完成；保持原身份，不自动重试执行')
        self.store.update_attempt(attempt)
        return self.detail(attempt['candidate_id'])

    async def refresh(self, attempt, target):
        if not attempt['session_id']:
            sessions = await target.dispatch('sessions', {})
            matches = [s for s in sessions.get('sessions', []) if s.get('context_id') == attempt['context_id']]
            require(len(matches) == 1, 'start identity unresolved')
            identifier(matches[0]['session_id'])
            attempt['session_id'] = matches[0]['session_id']
        sid = attempt['session_id']
        if not attempt['submitted']:
            state = await target.dispatch('status', {'session_id': sid})
            require(state.get('session_id') == sid, 'state identity mismatch')
            attempt.update(status='RUNNING', phase='READY' if state.get('ready') is True and not state.get('busy') else 'WAIT_READY')
            return
        result = await target.dispatch('result', {'session_id': sid, 'request_id': attempt['request_id']})
        require(result.get('session_id') == sid and result.get('request_id') == attempt['request_id'] and result.get('scope') == 'request', 'result identity mismatch')
        status = result.get('status')
        attempt.update(status='RUNNING' if status == 'RUNNING' else 'UNKNOWN', phase=status or 'UNKNOWN')
        if status not in ('COMPLETED', 'FAILED', 'CANCELLED'):
            return
        if status != 'COMPLETED':
            attempt['status'] = 'FAILED'
        report = await target.dispatch('report', {'session_id': sid})
        version = self.version(attempt['candidate_id'], attempt['version_id'])
        ref = verify_lock(version['lock'])
        require(report['summary'].get('session_id') == sid and report['summary'].get('flow_ref') == ref, 'test revision mismatch')
        matches = [ep for ep in report['episodes'] if ep.get('identity', {}).get('session_id') == sid
                   and ep['identity'].get('request_id') == attempt['request_id'] and ep.get('flow_ref') == ref]
        require(len(matches) == 1, 'test episode missing or ambiguous')
        ep = matches[0]
        attempt['evidence'] = evidence_index(ep)
        require(ep.get('execution', {}).get('status') == status, 'test result/report conflict')
        if status != 'COMPLETED':
            return
        require(ep.get('integrity', {}).get('event_chain') == 'complete', 'test event chain incomplete')
        expected = {s['step_id'] for s in version['lock']['plan']['operations']['steps']
                    if isinstance(s, dict) and s.get('milestone')}
        checks = ep.get('verification', {}).get('checks', [])
        covered = {c.get('logical_step_id') for c in checks if c.get('verdict') == 'PASS' and c.get('evidence') == 'available'}
        if any(c.get('verdict') == 'FAIL' for c in checks):
            attempt.update(status='FAILED', phase='VERIFICATION_FAILED')
        elif not expected <= covered or any(c.get('verdict') != 'PASS' for c in checks):
            attempt.update(status='UNKNOWN', phase='EVIDENCE_INCOMPLETE')
        else:
            attempt.update(status='PASSED', phase='COMPLETED', completed_at=now())
