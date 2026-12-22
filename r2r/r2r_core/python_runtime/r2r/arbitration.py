"""Decisions for graph-bound conversational arbitration. Runtime owns the ledger."""
from .operations import clone, identifier


def _fields(value, allowed):
    if not isinstance(value, dict) or set(value) - set(allowed):
        raise ValueError('invalid arbitration fields')


def _id(value):
    identifier(value)
    if len(value) > 80:
        raise ValueError('arbitration identifier exceeds 80 characters')


def _evidence(value):
    if (not isinstance(value, list) or len(value) > 64 or
            any(not isinstance(v, str) or not v or len(v.encode()) > 256 for v in value) or
            len(set(value)) != len(value)):
        raise ValueError('invalid evidence_ids')
    for item in value:
        _id(item)


def validate_draft(value):
    value = clone(value)
    import json
    def bounded(node, depth=0):
        if depth >= 64:
            raise ValueError('arbitration draft exceeds nesting limit')
        if type(node) is int and not -(2**63) <= node < 2**64:
            raise ValueError('arbitration integer outside 64-bit JSON range')
        if isinstance(node, str):
            node.encode('utf-8')
        if isinstance(node, dict):
            for key, item in node.items():
                key.encode('utf-8')
                bounded(item, depth + 1)
        elif isinstance(node, list):
            for item in node:
                bounded(item, depth + 1)
    bounded(value)
    if len(json.dumps(value, ensure_ascii=True, allow_nan=False, separators=(',', ':')).encode()) > 60000:
        raise ValueError('arbitration draft exceeds 60000 bytes')
    _fields(value, ('decision', 'draft', 'interaction'))
    d = value.get('decision')
    if not isinstance(d, dict):
        raise ValueError('decision required')
    if d.get('kind') == 'observe':
        _fields(d, ('kind', 'observation'))
        _id(d.get('observation'))
        if set(value) != {'decision'}:
            raise ValueError('observation cannot include draft or interaction')
    elif d.get('kind') == 'wait':
        _fields(d, ('kind', 'reason'))
        if d.get('reason') not in ('clarification', 'dependency', 'stop_confirmation', 'no_change'):
            raise ValueError('invalid wait reason')
    else:
        from .invocation import validate_arbitration_decision
        validate_arbitration_decision(d)
    if 'reason' in d and len(d['reason'].encode()) > 2048:
        raise ValueError('reason too long')
    if 'draft' in value:
        if d != {'kind': 'wait', 'reason': 'clarification'}:
            raise ValueError('draft requires clarification wait')
        draft = value['draft']
        _fields(draft, ('intent', 'partial_slots', 'evidence_ids'))
        _id(draft.get('intent'))
        if not isinstance(draft.get('partial_slots'), dict):
            raise ValueError('partial_slots required')
        _evidence(draft.get('evidence_ids'))
    if 'interaction' in value:
        if d['kind'] == 'unhandled':
            raise ValueError('unhandled cannot emit interaction')
        output = value['interaction']
        if not isinstance(output, dict):
            raise ValueError('interaction must be object')
        if output.get('kind') == 'answer':
            _fields(output, ('kind', 'text', 'evidence_ids'))
            if d != {'kind':'wait','reason':'no_change'}:
                raise ValueError('answer requires non-executing wait')
            text=output.get('text')
            if not isinstance(text,str) or not text or len(text)>2048 or len(text.encode())>4096:
                raise ValueError('invalid answer text')
        elif output.get('kind') == 'question':
            _fields(output, ('kind', 'text', 'slot_targets', 'evidence_ids'))
            if d != {'kind': 'wait', 'reason': 'clarification'}:
                raise ValueError('question requires clarification wait')
            text, targets = output.get('text'), output.get('slot_targets')
            if not isinstance(text, str) or not text or len(text) > 2048 or len(text.encode()) > 4096:
                raise ValueError('invalid question text')
            if not isinstance(targets, list) or len(targets) > 64:
                raise ValueError('slot_targets required')
            for target in targets:
                _id(target)
        elif output.get('kind') == 'inform':
            _fields(output, ('kind', 'template', 'evidence_ids'))
            if output.get('template') not in ('accepted', 'waiting', 'started', 'completed', 'stopped', 'unavailable', 'clarification_expired'):
                raise ValueError('invalid inform template')
        else:
            raise ValueError('invalid interaction kind')
        _evidence(output.get('evidence_ids'))
    if d == {'kind': 'wait', 'reason': 'clarification'} and value.get('interaction', {}).get('kind') != 'question':
        raise ValueError('clarification requires question')
    return value


def response(draft, frozen_context):
    value = validate_draft(draft)
    if frozen_context.get('schema_version') != 'r2r.arbitration.context.v2' or not isinstance(frozen_context.get('base'), dict):
        raise ValueError('v2 requires frozen context')
    value.update(schema_version='r2r.arbitration.response.v2', base=clone(frozen_context['base']))
    return value


def intent(name, slots=None):
    return dict(decision=dict(kind='intent', intent=name, slots={} if slots is None else clone(slots)))


def wait(reason='no_change'):
    return dict(decision=dict(kind='wait', reason=reason))


def clarify(name, partial_slots, question, slot_targets, evidence_ids):
    value = wait('clarification')
    value['draft'] = dict(intent=name, partial_slots=clone(partial_slots), evidence_ids=clone(evidence_ids))
    value['interaction'] = dict(kind='question', text=question, slot_targets=clone(slot_targets), evidence_ids=clone(evidence_ids))
    return value


def contract_digest(value):
    """SHA-256 of sorted ASCII JSON with finite binary64 floats at 17 significant digits."""
    import hashlib
    import json
    import math
    def canonical(node):
        if type(node) is float:
            if not math.isfinite(node):
                raise ValueError('nonfinite contract number')
            return format(node, '.16e')
        if isinstance(node, dict):
            if any(not isinstance(key, str) for key in node):
                raise ValueError('contract keys must be strings')
            return '{' + ','.join(canonical(key) + ':' + canonical(node[key]) for key in sorted(node)) + '}'
        if isinstance(node, list):
            return '[' + ','.join(canonical(child) for child in node) + ']'
        if type(node) is int and not -(2**63) <= node < 2**64:
            raise ValueError('contract integer outside 64-bit JSON range')
        if isinstance(node, str):
            node.encode('utf-8')
        return json.dumps(node, ensure_ascii=True, allow_nan=False, separators=(',', ':'))
    if isinstance(value, dict) and value.get('schema_version') == 'r2r.arbitration.contract.v1':
        if value.get('complete') is False:
            raise ValueError('full contract required for digest verification')
        value = {key: item for key, item in value.items() if key not in ('contract_sha256', 'total', 'next_after', 'complete')}
    return hashlib.sha256(canonical(value).encode('ascii')).hexdigest()
