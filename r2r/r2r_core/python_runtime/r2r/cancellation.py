"""Correlated stop evidence for an interrupted Task activation."""
import json
import re


def validate_device_grants(grants, activation_id):
    if not isinstance(grants, list) or not 1 <= len(grants) <= 32:
        raise ValueError('expected 1..32 device grants')
    devices = set()
    authority = None
    for grant in grants:
        if (not isinstance(grant, dict) or set(grant) != {
                'device', 'activation_id', 'authority_id', 'generation', 'fence'}
                or not isinstance(grant['device'], str)
                or not re.fullmatch(r'[A-Za-z][A-Za-z0-9_.:/-]{0,127}', grant['device'])
                or grant['device'] in devices or grant['activation_id'] != activation_id
                or not isinstance(grant['authority_id'], str)
                or not re.fullmatch(r'[a-f0-9]{32}', grant['authority_id'])
                or type(grant['generation']) is not int or grant['generation'] < 1
                or type(grant['fence']) is not int or grant['fence'] < 1):
            raise ValueError('invalid device grant')
        identity = (grant['authority_id'], grant['generation'], grant['fence'])
        if authority is not None and authority != identity:
            raise ValueError('device grants must belong to one authority and acquisition')
        authority = identity
        devices.add(grant['device'])
    return json.loads(json.dumps(grants, allow_nan=False))


def stop_receipt(activation, *, evidence=None, grants=None):
    """Build a receipt AFTER the device/controller has confirmed it stopped.

    This function formats evidence; it does not stop hardware or infer a stop
    from cancellation, a timeout, a closed connection, or a killed Worker.
    """
    if not isinstance(activation, dict):
        raise ValueError('a scheduler activation is required for a stop receipt')
    session = activation.get('session_id')
    ident = activation.get('activation_id')
    if (not isinstance(session, str) or not session or not isinstance(ident, str)
            or '/' in session or not ident.startswith(session + '/')
            or not ident[len(session) + 1:] or '/' in ident[len(session) + 1:]):
        raise ValueError('invalid stop receipt activation')
    if evidence is not None and not isinstance(evidence, dict):
        raise ValueError('stop evidence must be an object')
    receipt = dict(schema_version='r2r.stop.v1', activation_id=ident, stopped=True)
    if grants is not None:
        receipt['grants'] = validate_device_grants(grants, ident)
    if evidence is not None:
        receipt['evidence'] = json.loads(json.dumps(evidence, allow_nan=False))
    return receipt
