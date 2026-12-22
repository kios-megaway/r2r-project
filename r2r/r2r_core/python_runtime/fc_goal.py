"""Single-session immutable goals. Shared by WS input, action consumers and milestone.

No model calls, hardware access or dependencies at import time.
"""
import hashlib
import json
import re
import time

FIELDS = ('request_id', 'instruction', 'target', 'navigation_target', 'arm', 'pack_target', 'placement')
MAX_MESSAGE = 65536
MAX_BATCH_ITEMS = 16


class GoalError(ValueError):
    pass


def strict_json(raw):
    def pairs(items):
        result = {}
        for key, value in items:
            if key in result:
                raise GoalError('duplicate_field')
            result[key] = value
        return result
    def invalid(_):
        raise GoalError('nonfinite_json')
    if not isinstance(raw, (str, bytes, bytearray)) or len(raw) > MAX_MESSAGE:
        raise GoalError('invalid_message')
    try:
        return json.loads(raw, object_pairs_hook=pairs, parse_constant=invalid)
    except (ValueError, UnicodeError) as exc:
        raise GoalError('invalid_message') from exc


def canonical(value):
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(',', ':'), allow_nan=False)


def digest(value):
    return hashlib.sha256(canonical(value).encode()).hexdigest()


def validate_fields(message):
    if not isinstance(message, dict):
        raise GoalError('invalid_message')
    if any(field not in message for field in FIELDS):
        raise GoalError('needs_fields')
    result = {}
    for key in FIELDS:
        value = message[key]
        limit = 2000 if key == 'instruction' else 256
        if not isinstance(value, str) or not value.strip() or len(value) > limit:
            raise GoalError('invalid_field')
        if any(ord(c) < 32 for c in value):
            raise GoalError('invalid_field')
        result[key] = value
    if not re.fullmatch(r'[A-Za-z0-9_-]{1,128}', result['request_id']):
        raise GoalError('invalid_request_id')
    if result['arm'] not in ('left', 'right', 'both'):
        raise GoalError('invalid_arm')
    return result


class GoalInbox:
    def __init__(self, session_id, targets, kind="single"):
        if not session_id or not isinstance(targets, dict) or not targets:
            raise GoalError('invalid_configuration')
        if kind not in ('single','batch'):
            raise GoalError('invalid_goal_kind')
        self.kind = kind
        self.session_id = session_id
        self.targets = targets
        self.snapshot = None
        self.fingerprint = None

    def submit(self, message):
        if self.kind == 'batch':
            return self.submit_batch(message)
        if not isinstance(message, dict) or set(message) - set(FIELDS) - {'type', 'session_id'}:
            raise GoalError('invalid_message')
        if message.get('type') != 'submit_goal':
            raise GoalError('invalid_message')
        # Bind the client to the authenticated greeting, rejecting stale requests
        # after an endpoint is reused by another task session.
        if message.get('session_id') != self.session_id:
            raise GoalError('wrong_session')
        fields = validate_fields(message)
        fingerprint = digest(fields)
        if self.snapshot is not None:
            if fields['request_id'] != self.snapshot['request_id']:
                raise GoalError('busy')
            if fingerprint != self.fingerprint:
                raise GoalError('conflict')
            return self.receipt()
        expected = self.targets.get(fields['target'])
        if not isinstance(expected, dict) or any(fields[k] != expected.get(k)
                for k in ('navigation_target', 'arm', 'pack_target', 'placement')):
            raise GoalError('unsupported_target')
        goal = dict(fields, schema_version='fc.goal.v1', session_id=self.session_id,
                    revision=1, accepted_at_unix_ms=time.time_ns() // 1_000_000)
        goal['goal_sha256'] = digest(goal)
        self.snapshot = goal
        self.fingerprint = fingerprint
        return self.receipt()

    def submit_batch(self, message):
        if not isinstance(message,dict) or set(message) != {'type','session_id','request_id','items'} or message.get('type') != 'submit_batch':
            raise GoalError('invalid_batch_message')
        if message['session_id'] != self.session_id:
            raise GoalError('wrong_session')
        request_id=message['request_id']
        if not isinstance(request_id,str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,64}',request_id):
            raise GoalError('invalid_request_id')
        items=message['items']
        if not isinstance(items,list) or not items:
            raise GoalError('empty_batch')
        normalized=[]
        for item in items:
            if not isinstance(item,dict) or set(item)-set(FIELDS)-{'quantity'} or 'request_id' in item:
                raise GoalError('invalid_item')
            quantity=item.get('quantity',1)
            if type(quantity) is not int or not 1<=quantity<=MAX_BATCH_ITEMS or len(normalized)+quantity>MAX_BATCH_ITEMS:
                raise GoalError('batch_limit')
            fields=validate_fields(dict(item,request_id='item'))
            expected=self.targets.get(fields['target'])
            if not isinstance(expected,dict) or any(fields[k]!=expected.get(k) for k in ('navigation_target','arm','pack_target','placement')):
                raise GoalError('unsupported_target')
            fields.pop('request_id')
            for _ in range(quantity):normalized.append(dict(fields))
        fingerprint=digest({'request_id':request_id,'items':normalized})
        if self.snapshot is not None:
            if request_id!=self.snapshot['request_id']:raise GoalError('busy')
            if fingerprint!=self.fingerprint:raise GoalError('conflict')
            return self.receipt()
        snapshot={'schema_version':'fc.goal_batch.v1','session_id':self.session_id,'request_id':request_id,
                  'revision':1,'accepted_at_unix_ms':time.time_ns()//1_000_000,'items':normalized}
        snapshot['goal_sha256']=digest(snapshot)
        if len(canonical(snapshot).encode())>MAX_MESSAGE:raise GoalError('batch_message_limit')
        self.snapshot=snapshot;self.fingerprint=fingerprint
        return self.receipt()

    def receipt(self):
        return {'type': 'goal_accepted', 'session_id': self.session_id,
                'request_id': self.snapshot['request_id'], 'revision': 1,
                'goal_sha256': self.snapshot['goal_sha256']}


def validate_snapshot(raw, session_id):
    goal = strict_json(raw)
    validate_fields(goal)
    expected = set(FIELDS) | {'schema_version','session_id','revision','accepted_at_unix_ms','goal_sha256'}
    if goal.get('schema_version') == 'fc.item_goal.v1':
        expected |= {'batch_id','group_id','item_index'}
        if type(goal.get('item_index')) is not int or not 0 <= goal['item_index'] < MAX_BATCH_ITEMS:
            raise GoalError('invalid_item_index')
        for field in ('batch_id','group_id'):
            if not isinstance(goal.get(field),str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,64}',goal[field]):
                raise GoalError('invalid_item_identity')
    if set(goal) != expected or goal['schema_version'] not in ('fc.goal.v1','fc.item_goal.v1'):
        raise GoalError('invalid_goal_schema')
    if not session_id or goal['session_id'] != session_id:
        raise GoalError('wrong_session')
    if type(goal['revision']) is not int or goal['revision'] != 1:
        raise GoalError('invalid_revision')
    if type(goal['accepted_at_unix_ms']) is not int or goal['accepted_at_unix_ms'] <= 0:
        raise GoalError('invalid_acceptance_time')
    unsigned = {k:v for k,v in goal.items() if k != 'goal_sha256'}
    if goal['goal_sha256'] != digest(unsigned):
        raise GoalError('goal_hash_mismatch')
    return goal


def read_goal(primitive, timeout_ms=5000, cancelled=None):
    if type(timeout_ms) is not int or not 1 <= timeout_ms <= 300000:
        raise GoalError('invalid_goal_timeout')
    if cancelled is None:
        import r2r
        cancelled = r2r.is_cancelled
    bound=getattr(primitive,'params',{}).get('__foreach_goal')
    if bound is not None:
        if cancelled():raise InterruptedError('cancelled')
        goal=validate_snapshot(canonical(bound),getattr(primitive,'_session_id',''))
        if goal['schema_version']!='fc.item_goal.v1':raise GoalError('invalid_runtime_item')
        previous=getattr(primitive,'_fc_goal_hash',None)
        if previous is not None and previous!=goal['goal_sha256']:raise GoalError('goal_changed')
        primitive._fc_goal_hash=goal['goal_sha256']
        return goal
    stream = primitive.get_input_stream('goal')
    if stream is None:
        raise GoalError('missing_goal_stream')
    deadline = time.monotonic() + timeout_ms / 1000
    while time.monotonic() < deadline:
        if cancelled():
            raise InterruptedError('cancelled')
        raw = stream.read(timeout_ms=min(100, max(1,int((deadline-time.monotonic())*1000))))
        if raw is not None:
            goal = validate_snapshot(raw, getattr(primitive, '_session_id', ''))
            previous = getattr(primitive, '_fc_goal_hash', None)
            if previous is not None and previous != goal['goal_sha256']:
                raise GoalError('goal_changed')
            primitive._fc_goal_hash = goal['goal_sha256']
            return goal
    raise TimeoutError('goal_timeout')
