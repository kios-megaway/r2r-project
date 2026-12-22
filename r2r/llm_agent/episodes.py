#!/usr/bin/env python3
"""Read-only execution reports -> scoped business episodes, never SFT labels.

Inputs are explicit local files or session_report snapshots. No VLM requests,
robot commands, credentials, arbitrary evidence URLs, or state restoration.
"""
from __future__ import annotations
import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import sys

_RUNTIME = Path(__file__).resolve().parents[1] / 'r2r_core' / 'python_runtime'
if str(_RUNTIME) not in sys.path:
    sys.path.insert(0, str(_RUNTIME))
from r2r.observations import (decode, digest, identifier, open_directory, project_episodes,
                              read_source, MAX_SOURCE, MAX_RECORDS)


def _artifact(root, evaluation_id, name, maximum):
    identifier(evaluation_id)
    if name not in {'evaluation.json', 'image.png', 'image.jpg'}:
        raise ValueError('unsupported evidence artifact')
    fd = open_directory(Path(root) / evaluation_id)
    try:
        child = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=fd)
    finally:
        os.close(fd)
    with os.fdopen(child, 'rb') as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size > maximum:
            raise ValueError('invalid evidence file')
        raw = stream.read(maximum + 1)
        if len(raw) > maximum:
            raise ValueError('evidence exceeds limit')
        return raw


def attach_evidence(episodes, evidence_root):
    """Resolve only generated evaluation IDs under an operator-approved root.

    Local artifacts can be changed by their owner: hashes check consistency,
    not hardware authenticity. No raw operation payload or provider trace is exported.
    """
    for ep in episodes:
        states = []
        verified = []
        for check in ep['verification']['checks']:
            check.pop('evidence_ref', None)
            check.pop('model', None)
            evaluation_id = check.get('evaluation_id')
            if not evaluation_id:
                check['evidence'] = 'not_required' if check['verdict'] == 'NOT_EVALUATED' else 'missing'
                states.append(check['evidence'])
                continue
            if evidence_root is None:
                check['evidence'] = 'unknown'; states.append('unknown'); continue
            try:
                raw = _artifact(evidence_root, evaluation_id, 'evaluation.json', 2 * 1024 * 1024)
                report = decode(raw)
                identity = ep['identity']
                if (report.get('schema_version') != 'r2r.milestone.v2'
                        or report.get('evaluation_id') != evaluation_id
                        or report.get('session_id') != identity['session_id']
                        or report.get('logical_step_id') != check['logical_step_id']):
                    raise ValueError('evidence binding mismatch')
                actual_verdict = 'ERROR' if report.get('error_code') else report.get('verdict')
                if actual_verdict != check['verdict']:
                    raise ValueError('verdict mismatch')
                if identity.get('request_id') is not None:
                    operation = report.get('operation', {})
                    if operation.get('request_id') != identity['request_id'] or operation.get('operation_id') != check.get('operation_id'):
                        raise ValueError('verification operation mismatch')
                    action = [o for o in ep['operations'] if o['phase'] == 'action'
                              and o['logical_step_id'] == check['logical_step_id']]
                    if (len(action) != 1 or operation.get('action_operation_id') != action[0]['operation_id']
                            or operation.get('action_instance_id') != action[0]['instance_id']):
                        raise ValueError('action evidence mismatch')
                observation = report.get('observation', {})
                mime = report.get('image', {}).get('mime_type')
                if mime not in {'image/png', 'image/jpeg'}:
                    raise ValueError('image missing')
                image = _artifact(evidence_root, evaluation_id,
                                  'image.png' if mime == 'image/png' else 'image.jpg', 16 * 1024 * 1024)
                if hashlib.sha256(image).hexdigest() != observation.get('image_sha256'):
                    raise ValueError('image digest mismatch')
                check['evidence'] = 'available'
                # Store references/digests and scope, never artifact paths or raw payloads.
                check['evidence_ref'] = dict(evaluation_id=evaluation_id,
                    report_sha256=hashlib.sha256(raw).hexdigest(), image_sha256=observation['image_sha256'],
                    source_id=observation.get('source_id'), stream_epoch=observation.get('stream_epoch'),
                    frame_id=observation.get('frame_id'), captured_at_unix_ms=observation.get('captured_at_unix_ms'))
                model = report.get('model', {})
                check['model'] = {k: model.get(k) for k in ('id', 'profile', 'revision')}
                criteria = report.get('criteria')
                all_pass = (isinstance(criteria, list) and bool(criteria)
                            and all(isinstance(c, dict) and c.get('effective_verdict', c.get('verdict')) == 'PASS' for c in criteria))
                if check['verdict'] == 'PASS' and all_pass and ep['integrity']['event_chain'] == 'complete':
                    verified.append(check['logical_step_id'])
            except (OSError, ValueError, KeyError, TypeError):
                check['evidence'] = 'missing_or_invalid'
            states.append(check['evidence'])
        ep['integrity']['evidence'] = ('missing' if any(s in {'missing', 'missing_or_invalid'} for s in states)
                else 'unknown' if 'unknown' in states else 'available' if 'available' in states else 'not_required')
        ep['verification']['verified_steps'] = sorted(set(verified))
        reasons = set(ep['learning']['reasons'])
        reasons.discard('evidence_not_checked')
        if ep['integrity']['evidence'] in {'unknown', 'missing'}:
            reasons.add('evidence_' + ep['integrity']['evidence'])
        ep['learning']['reasons'] = sorted(reasons)
    return episodes


def finite_episode(report):
    """Legacy TaskEvent has no ordered source sequence; never invent completeness."""
    summary = report['summary']; sid = identifier(summary['session_id'])
    events = report.get('events', [])
    if not isinstance(events, list) or len(events) > MAX_RECORDS:
        raise ValueError('invalid finite events')
    checks = {}
    for event in events:
        if event.get('session_id') != sid:
            raise ValueError('mixed finite sessions')
        data = event.get('result')
        milestone = data.get('milestone') if isinstance(data, dict) else None
        if not isinstance(milestone, dict):
            continue
        eid = identifier(milestone.get('evaluation_id'))
        check = dict(logical_step_id=milestone.get('logical_step_id'), evaluation_id=eid,
                     verdict='ERROR' if milestone.get('error_code') else milestone.get('verdict'), evidence='unknown')
        if check['verdict'] not in {'PASS', 'FAIL', 'UNCERTAIN', 'ERROR'}:
            check['verdict'] = 'ERROR'
        if eid in checks and checks[eid] != check:
            raise ValueError('conflicting finite evaluation')
        checks[eid] = check
    return [dict(schema_version='r2r.episode.v1', episode_id='episode_' + digest(['finite', sid]),
        identity={'session_id': sid, 'coordinator_step_id': None, 'request_id': None}, flow_ref=None,
        context_id=summary.get('context_id') or None, execution={'status': summary['status']},
        verification={'coverage': 'partial' if checks else 'none', 'checks': list(checks.values())}, operations=[],
        deliveries={'duplicate': 0, 'late': 0, 'conflict': 0},
        integrity={'event_chain': 'unknown', 'evidence': 'unknown'},
        learning={'eligibility': 'diagnostic_only', 'reasons': ['legacy_event_sequence_unavailable', 'task_goal_not_verified']})]


def attach_flow_reference(episodes, report):
    """Associate a trusted daemon report, not an arbitrary business payload claim.

    This is attribution, NOT approval or model/source attestation. Raw observation
    files alone do not contain a verified Flow reference and remain unversioned.
    """
    summary = report.get('summary', {})
    ref = summary.get('flow_ref')
    if ref is None:
        return episodes
    if (not isinstance(ref, dict) or set(ref) != {'id', 'revision', 'canonicalization'}
            or ref.get('canonicalization') != 'r2r.typed-json.v1'):
        raise ValueError('invalid daemon Flow reference')
    identifier(ref['id'])
    import re
    if not isinstance(ref['revision'], str) or not re.fullmatch('[0-9a-f]{64}', ref['revision']):
        raise ValueError('invalid daemon Flow revision')
    for ep in episodes:
        if ep['identity']['session_id'] != summary.get('session_id'):
            raise ValueError('Flow reference session mismatch')
        ep['flow_ref'] = dict(ref)
        bindings = summary.get('execution_bindings', {})
        if not isinstance(bindings, dict) or len(bindings) > 256:
            raise ValueError('invalid daemon execution bindings')
        ep['execution']['bindings'] = json.loads(json.dumps(bindings, allow_nan=False))
        ep['flow_attribution'] = 'daemon_report_content_verified'
    return episodes


def from_session_report(report):
    if 'business' not in report:
        return attach_flow_reference(finite_episode(report), report)
    business = report['business']
    if business.get('schema_version') != 'r2r.business-page.v1':
        raise ValueError('unsupported business report')
    if not business.get('from_start') or business.get('next_cursor') is not None:
        raise ValueError('collect all pages from start before projecting episodes')
    issues = list(business.get('issues', []))
    if not business.get('snapshot_complete'):
        issues.append('incomplete_snapshot')
    return attach_flow_reference(project_episodes(business['observations'], issues=issues), report)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--source', type=Path, help='explicit local .observations.jsonl')
    source.add_argument('--session-report', type=Path, help='complete session_report JSON snapshot')
    parser.add_argument('--evidence-root', type=Path, help='operator-approved Milestone artifact directory')
    parser.add_argument('--output', type=Path, required=True, help='new JSONL file; existing files are not overwritten')
    args = parser.parse_args()
    if args.source:
        records, issues = read_source(args.source)
        episodes = project_episodes(records, issues=issues)
    else:
        if args.session_report.stat().st_size > MAX_SOURCE:
            parser.error('session report exceeds size limit')
        report = decode(args.session_report.read_bytes())
        episodes = from_session_report(report)
    attach_evidence(episodes, args.evidence_root)
    # x mode: no silent overwriting of previous reviews/exports.
    with args.output.open('x', encoding='utf-8') as stream:
        for episode in episodes:
            stream.write(json.dumps(episode, ensure_ascii=False, allow_nan=False) + '\n')
    print(f'Exported {len(episodes)} diagnostic episodes; no training labels or actions generated.')


if __name__ == '__main__':
    main()
