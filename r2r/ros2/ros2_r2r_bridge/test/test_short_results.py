import time

import pytest

from r2r.ros import RosProvider, RosRequest
from r2r.ros_protocol import ProtocolError, result_wait_ms


@pytest.mark.parametrize('value', [-1, 11, True, None, '1', 1.0])
def test_short_wait_rejects_invalid_values(value):
    with pytest.raises(ProtocolError, match='0..10'):
        result_wait_ms(dict(result_wait_ms=value))


def test_confirmed_initial_result_needs_no_second_rpc():
    class Client:
        def call(self, *args, **kwargs):
            raise AssertionError('terminal result issued another RPC')

    initial = dict(state='SUCCEEDED', result=dict(values=[42]))
    request = RosRequest(Client(), 'a'*32, initial)
    assert request.result() == dict(values=[42])
    result = request.wait()
    result['result']['values'].append(0)
    assert initial['result']['values'] == [42]


def test_unknown_initial_result_is_reconciled_not_cached():
    class Client:
        def call(self, operation, **kwargs):
            assert operation == 'wait'
            return dict(state='SUCCEEDED', result=42, reconciled=True)

    assert RosRequest(Client(), 'b'*32, dict(state='UNKNOWN')).result() == 42


def test_short_wait_validated_before_admitting_work():
    provider = RosProvider(transport=object())
    provider.service('add', 'example_interfaces/srv/AddTwoInts', lambda value, ctx: value)
    try:
        request = dict(operation='submit', epoch=provider.ledger.epoch, kind='service',
                       target='add', request_id='c'*32, payload=dict(a=1, b=2),
                       interface_hash=provider.handlers['service', 'add']['interface_hash'],
                       result_wait_ms=11)
        with pytest.raises(ProtocolError):
            provider._dispatch(request)
        assert not provider.ledger.records and provider.inbox.empty()
    finally:
        provider.close()


def test_short_reply_finishes_without_second_request_and_releases_slot():
    class Transport:
        def __init__(self):
            self.replies = []

        def reply_rpc(self, *args):
            self.replies.append(args)

    transport = Transport()
    provider = RosProvider(transport=transport)
    ident = 'd'*32
    provider.ledger.submit(ident, 'add', {}, 'service')
    provider._waiters.append((time.monotonic()+1, 'rpc', 1, ident, 'json'))
    try:
        provider._flush_waiters()
        assert not transport.replies and len(provider._waiters) == 1
        provider.ledger.update(ident, state='SUCCEEDED', result=42)
        provider._flush_waiters()
        import json
        assert json.loads(transport.replies[0][2])['data']['result'] == 42
        assert not provider._waiters
    finally:
        provider.close()
