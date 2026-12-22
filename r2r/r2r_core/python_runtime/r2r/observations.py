"""Local, opt-in business observations. This module never issues robot commands.

The source log is append-only and separate from both TaskEvent and operation v1.
A source is single-writer/exclusive; restart means reconciliation, not resume.
"""
from __future__ import annotations

import copy
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import time
import uuid

SCHEMA = 'r2r.observation.v1'
MAX_RECORD = 128 * 1024
MAX_SOURCE = 32 * 1024 * 1024
MAX_RECORDS = 20000
TERMINALS = {'COMPLETED', 'FAILED', 'CANCELLED', 'UNKNOWN'}
DISPOSITIONS = {'applied', 'duplicate', 'late', 'conflict'}


def identifier(value):
    if not isinstance(value, str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,128}', value):
        raise ValueError('invalid observation identifier')
    return value


def encoded(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=False, allow_nan=False,
                      separators=(',', ':')).encode('utf-8')


def digest(value):
    return hashlib.sha256(encoded(value)).hexdigest()


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError('duplicate JSON key')
        result[key] = value
    return result


def decode(raw):
    return json.loads(raw, object_pairs_hook=unique_object,
                      parse_constant=lambda _: (_ for _ in ()).throw(ValueError('nonfinite JSON')))


def open_directory(path):
    """Follow no symlinks, including intermediate directories. Caller owns fd."""
    path = Path(path)
    if not path.is_absolute():
        raise ValueError('absolute observation root required')
    fd = os.open('/', os.O_RDONLY | os.O_DIRECTORY)
    try:
        for part in path.parts[1:]:
            if part in {'.', '..'}:
                raise ValueError('invalid directory component')
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=fd)
            os.close(fd)
            fd = child
        return fd
    except BaseException:
        os.close(fd)
        raise


class ObservationWriter:
    def __init__(self, root, session_id, coordinator_step_id, channel, steps):
        self.identity = dict(session_id=identifier(session_id),
                             coordinator_step_id=identifier(coordinator_step_id),
                             channel=identifier(channel), reporter_instance_id=uuid.uuid4().hex)
        self.sequence = 0
        self.size = 0
        self.failed = False
        self.fd = None
        # Parent audit directory is already created by the existing bridge.
        parent = open_directory(Path(root) / session_id)
        try:
            self.fd = os.open(coordinator_step_id + '.observations.jsonl',
                              os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600,
                              dir_fd=parent)
        finally:
            os.close(parent)
        try:
            self.write(dict(scope='source', status='SOURCE_REGISTERED', steps=steps,
                            operation_protocol='r2r.operation.v1'))
        except BaseException:
            self.close()
            raise

    def write(self, event):
        if self.failed or self.fd is None:
            raise RuntimeError('observation source unavailable; explicit recovery required')
        # Readiness heartbeat deliveries remain on the old result channel; the
        # new audit records resource transitions, not an unbounded heartbeat log.
        if event.get('status') == 'PIPELINE_READY':
            return
        envelope = dict(schema_version=SCHEMA, **self.identity, source_seq=self.sequence + 1,
                        source_timestamp_ms=time.time_ns() // 1_000_000,
                        payload=copy.deepcopy(event))
        try:
            validate_envelope(envelope)
            raw = encoded(envelope) + b'\n'
            if len(raw) > MAX_RECORD or self.size + len(raw) > MAX_SOURCE or self.sequence >= MAX_RECORDS:
                raise ValueError('observation quota reached')
            view = memoryview(raw)
            while view:
                written = os.write(self.fd, view)
                if written <= 0:
                    raise OSError('observation short write')
                view = view[written:]
            # This is durable audit intent/result, NOT an atomic hardware transaction.
            os.fsync(self.fd)
            self.sequence += 1
            self.size += len(raw)
        except BaseException:
            self.failed = True
            raise

    def close(self):
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None


def validate_envelope(record):
    fields = {'schema_version', 'session_id', 'coordinator_step_id', 'channel',
              'reporter_instance_id', 'source_seq', 'source_timestamp_ms', 'payload'}
    if not isinstance(record, dict) or set(record) != fields or record['schema_version'] != SCHEMA:
        raise ValueError('invalid observation envelope')
    for key in ('session_id', 'coordinator_step_id', 'channel', 'reporter_instance_id'):
        identifier(record[key])
    for key in ('source_seq', 'source_timestamp_ms'):
        if type(record[key]) is not int or record[key] < 1:
            raise ValueError('invalid observation sequence/time')
    payload = record['payload']
    if not isinstance(payload, dict) or not isinstance(payload.get('status'), str):
        raise ValueError('invalid observation payload')
    if payload.get('scope') == 'source':
        if record['source_seq'] != 1 or payload.get('status') != 'SOURCE_REGISTERED':
            raise ValueError('invalid source registration')
        steps = payload.get('steps')
        if not isinstance(steps, list) or not 1 <= len(steps) <= 64:
            raise ValueError('invalid source steps')
        names = set()
        for step in steps:
            if not isinstance(step, dict) or set(step) - {'step_id', 'milestone'}:
                raise ValueError('invalid source step')
            sid = identifier(step.get('step_id'))
            if sid in names:
                raise ValueError('duplicate source step')
            names.add(sid)
            if 'milestone' in step:
                identifier(step['milestone'])
        return
    if (payload.get('schema_version') != 'r2r.operation.v1'
            or payload.get('session_id') != record['session_id']
            or payload.get('scope') not in {'resource', 'request', 'operation', 'step'}
            or not isinstance(payload.get('event_id'), str)
            or not re.fullmatch('[0-9a-f]{64}', payload['event_id'])):
        raise ValueError('invalid operation observation')
    # Rejected ingress may deliberately carry an invalid caller ID. It is not
    # an accepted request identity and must not take down the observation writer.
    if payload.get('request_id') is not None and payload.get('status') != 'REJECTED':
        identifier(payload['request_id'])
    if payload.get('scope') == 'operation':
        for key in ('operation_id', 'service_id', 'instance_id'):
            identifier(payload.get(key))
        if payload.get('disposition') is not None and payload['disposition'] not in DISPOSITIONS:
            raise ValueError('invalid disposition')


def read_source(path):
    """Explicit local CLI input. Bounded and strict; never executes file contents."""
    path = Path(path).absolute()
    parent = open_directory(path.parent)
    try:
        fd = os.open(path.name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=parent)
    finally:
        os.close(parent)
    records, issues = [], []
    with os.fdopen(fd, 'rb') as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size > MAX_SOURCE:
            raise ValueError('not a bounded regular observation file')
        remaining = info.st_size  # Frozen prefix; appends are a later observation.
        while remaining:
            raw = stream.readline(min(MAX_RECORD + 1, remaining))
            if not raw:
                issues.append('source_truncated'); break
            remaining -= len(raw)
            if len(raw) > MAX_RECORD:
                raise ValueError('observation record too large')
            if not raw.endswith(b'\n'):
                issues.append('partial_record'); break
            if len(records) >= MAX_RECORDS:
                raise ValueError('too many observations')
            try:
                record = decode(raw)
                validate_envelope(record)
            except (ValueError, TypeError):
                issues.append('invalid_record'); continue
            records.append(record)
    return records, issues


def project_episodes(records, *, issues=()):
    """Deterministic read model. No state here may release a downstream action.

    A PASS is scoped to its logical step. A request is never labelled a verified
    whole-task success merely because one of its steps had a Milestone.
    """
    records = list(records)
    if len(records) > MAX_RECORDS:
        raise ValueError('too many observations')
    problems = set(issues)
    source = None
    seen_delivery = {}
    expected = 1
    configured = {}
    episodes = {}
    operations = {}
    for record in records:
        validate_envelope(record)
        identity = tuple(record[k] for k in ('session_id', 'coordinator_step_id', 'channel', 'reporter_instance_id'))
        if source is None:
            source = identity
        if source != identity:
            problems.add('source_identity_conflict'); continue
        seq = record['source_seq']
        if seq in seen_delivery:
            if seen_delivery[seq] != digest(record):
                problems.add('delivery_conflict')
            continue
        if seq != expected:
            problems.add('sequence_gap')
        expected = seq + 1
        seen_delivery[seq] = digest(record)
        event = record['payload']
        status, scope = event['status'], event.get('scope')
        if scope == 'source':
            configured = {s['step_id']: s.get('milestone') for s in event['steps']}
            continue
        if not configured:
            problems.add('missing_registration')
        rid = event.get('request_id')
        if not rid or status == 'REJECTED':
            continue  # Rejected work was not a new accepted business execution.
        key = (record['session_id'], record['coordinator_step_id'], rid)
        if key not in episodes:
            if len(episodes) >= 256:
                raise ValueError('episode quota reached')
            episodes[key] = dict(schema_version='r2r.episode.v1', episode_id='episode_' + digest(list(key)),
                identity=dict(zip(('session_id', 'coordinator_step_id', 'request_id'), key)),
                flow_ref=None, execution={'status': 'UNKNOWN'},
                verification={'coverage': 'none', 'checks': []}, operations=[],
                deliveries={'duplicate': 0, 'late': 0, 'conflict': 0},
                integrity={'event_chain': 'unknown', 'evidence': 'unknown'},
                learning={'eligibility': 'diagnostic_only', 'reasons': []},
                _accepted=False, _terminal=False, _problems=set(), _completed_steps=set())
        ep = episodes[key]
        if scope == 'request':
            if status == 'ACCEPTED':
                ep['_accepted'] = True
                if not ep['_terminal']:
                    ep['execution']['status'] = 'RUNNING'
            elif status in TERMINALS:
                if ep['_terminal'] and ep['execution']['status'] != status:
                    ep['_problems'].add('request_terminal_conflict')
                elif not ep['_terminal']:
                    ep['execution']['status'] = status
                    ep['_terminal'] = True
        if scope == 'operation':
            opid = event['operation_id']
            if status == 'OPERATION_DISPATCHED':
                phase = event.get('phase')
                service = event['service_id']
                logical = event.get('step_id')
                # Old operation v1 dispatch lacked logical step_id: recover only
                # when the configured mapping is unambiguous, never guess.
                if logical is None:
                    candidates = [s for s, v in configured.items()
                                  if (phase == 'action' and s == service) or (phase == 'milestone' and v == service)]
                    logical = candidates[0] if len(candidates) == 1 else None
                valid = logical in configured and ((phase == 'action' and service == logical)
                        or (phase == 'milestone' and configured.get(logical) == service))
                if not valid or opid in operations:
                    ep['_problems'].add('invalid_dispatch'); continue
                op = dict(operation_id=opid, service_id=service, instance_id=event['instance_id'],
                          logical_step_id=logical, phase=phase, status='UNKNOWN', request_id=rid)
                operations[opid] = op
                ep['operations'].append(op)
            elif status.startswith('OPERATION_') and 'disposition' in event:
                disposition = event['disposition']
                if disposition != 'applied':
                    ep['deliveries'][disposition] += 1
                    if disposition == 'conflict':
                        ep['_problems'].add('operation_result_conflict')
                    continue
                op = operations.get(opid)
                if (op is None or any(op[k] != event.get(k) for k in ('request_id', 'service_id', 'instance_id'))
                        or op.get('_result_id') is not None):
                    ep['_problems'].add('unmatched_result'); continue
                op['status'] = status
                op['_result_id'] = event['event_id']
                if op['phase'] == 'milestone':
                    data = event.get('data') if isinstance(event.get('data'), dict) else {}
                    verdict = data.get('verdict')
                    if status != 'OPERATION_COMPLETED' or verdict not in {'PASS', 'FAIL', 'UNCERTAIN'}:
                        verdict = 'ERROR'
                    ep['verification']['checks'].append(dict(logical_step_id=op['logical_step_id'],
                        operation_id=opid, instance_id=op['instance_id'],
                        evaluation_id=data.get('evaluation_id'), verdict=verdict, evidence='unknown'))
        if scope == 'step' and status == 'STEP_COMPLETED':
            ep['_completed_steps'].add(event.get('step_id'))
    output = []
    for ep in episodes.values():
        faults = problems | ep.pop('_problems')
        accepted, terminal = ep.pop('_accepted'), ep.pop('_terminal')
        completed = ep.pop('_completed_steps')
        checks = ep['verification']['checks']
        for sid, evaluator in configured.items():
            if evaluator and not any(c['logical_step_id'] == sid for c in checks):
                checks.append(dict(logical_step_id=sid, evaluation_id=None,
                                   verdict='NOT_EVALUATED', evidence='not_required'))
        if ep['execution']['status'] == 'COMPLETED':
            if completed != set(configured):
                faults.add('missing_step_completion')
            for sid, evaluator in configured.items():
                action = [o for o in ep['operations'] if o['logical_step_id'] == sid and o['phase'] == 'action']
                if len(action) != 1 or action[0]['status'] != 'OPERATION_COMPLETED':
                    faults.add('missing_action_result')
                if evaluator and not any(c['logical_step_id'] == sid and c['verdict'] == 'PASS' for c in checks):
                    faults.add('missing_verification_pass')
        if not accepted:
            faults.add('missing_acceptance')
        ep['integrity']['event_chain'] = 'incomplete' if faults else 'complete' if terminal else 'unknown'
        ep['verification']['coverage'] = 'partial' if checks else 'none'
        ep['integrity']['evidence'] = 'unknown' if any(c['evaluation_id'] for c in checks) else 'not_required'
        reasons = set(faults) | {'task_goal_not_verified'}
        if not terminal:
            reasons.add('request_not_terminal')
        if ep['execution']['status'] != 'COMPLETED':
            reasons.add('execution_not_completed')
        if checks:
            reasons.add('evidence_not_checked')
        else:
            reasons.add('verification_not_configured')
        ep['learning']['reasons'] = sorted(reasons)
        for op in ep['operations']:
            op.pop('_result_id', None)
        output.append(ep)
    return output
