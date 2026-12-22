import copy
import json
import time

import pytest

from r2r.ros import RosInvocation, RosProvider
from r2r.ros_protocol import ProtocolError


class Transport:
    def __init__(self):
        self.replies = []

    def reply_rpc(self, key, ident, data):
        self.replies.append((key, ident, json.loads(data)))
        return True


def test_ros_handler_result_supports_large_service_payload_and_isolates_mutation():
    provider = RosProvider(transport=Transport())
    try:
        ident = 'a'*32
        record, _ = provider.ledger.submit(ident, 'echo', {}, 'service')
        invocation = RosInvocation(provider, record)
        source = dict(data='水'*100000, values=[1])
        result = invocation.result(source)
        source['values'].append(2)
        assert result.data['values'] == [1]
        provider.inbox.put((record, {}, lambda request, ctx: ctx.result(result.data)))
        assert provider.process_one(.01)
        assert provider.ledger.get(ident)['result'] == result.data
    finally:
        provider.close()


def test_plain_handler_dictionary_is_business_data_even_with_success_field():
    provider = RosProvider(transport=Transport())
    try:
        ident = 'b'*32
        record, _ = provider.ledger.submit(ident, 'echo', {}, 'service')
        business = dict(success=False, data='x'*1048576)
        provider.inbox.put((record, {}, lambda request, ctx: business))
        assert provider.process_one(.01)
        state = provider.ledger.get(ident)
        assert state['state'] == 'SUCCEEDED' and state['result'] == business
    finally:
        provider.close()


def test_completion_flushes_waiter_and_timeout_preserves_active_request():
    transport = Transport()
    provider = RosProvider(transport=transport)
    try:
        ident = 'c'*32
        record, _ = provider.ledger.submit(ident, 'echo', {}, 'service')
        provider._waiters.append((time.monotonic()+1, 'rpc', 1, ident, 'json'))
        provider._flush_waiters()
        assert len(provider._waiters) == 1 and not transport.replies
        provider.inbox.put((record, {}, lambda request, ctx: ctx.result(dict(answer=42))))
        provider.process_one(.01)
        assert not provider._waiters
        assert transport.replies[0][2]['data']['result'] == dict(answer=42)
        second, _ = provider.ledger.submit('d'*32, 'echo', {}, 'service')
        provider._waiters.append((time.monotonic()-1, 'rpc', 2, second['request_id'], 'json'))
        provider._flush_waiters()
        assert transport.replies[-1][2]['data']['state'] == 'PENDING'
        assert provider.ledger.get(second['request_id'])['state'] == 'PENDING'
    finally:
        provider.close()


def test_close_replies_to_remaining_waiters_without_changing_outcome():
    transport = Transport()
    provider = RosProvider(transport=transport)
    record, _ = provider.ledger.submit('e'*32, 'echo', {}, 'service')
    provider._waiters.append((time.monotonic()+60, 'rpc', 1, record['request_id'], 'json'))
    provider.close()
    assert not provider._waiters
    assert transport.replies[0][2]['data']['state'] == 'PENDING'


def test_result_still_enforces_rpc_capacity_and_success_type():
    provider = RosProvider(transport=Transport())
    try:
        record, _ = provider.ledger.submit('f'*32, 'echo', {}, 'service')
        invocation = RosInvocation(provider, record)
        with pytest.raises((ProtocolError, RuntimeError, ValueError)):
            invocation.result(dict(data='x'*(4*1024*1024)))
        with pytest.raises(ValueError):
            invocation.result({}, success=1)
    finally:
        provider.close()


def test_native_conversion_falls_back_before_io_but_transport_failure_is_not_replayed():
    from r2r.ros import RosBridgeClient, RosError
    class ClientTransport:
        def __init__(self, error):
            self.error, self.queries = error, []
        def query_rpc_value(self, *args):
            raise self.error
        def query_rpc(self, key, raw, *args):
            self.queries.append(json.loads(raw))
            return json.dumps(dict(protocol='r2r.ros.v1', ok=True, data=dict(number=2**100))).encode()
    transport = ClientTransport(OverflowError('native integer range'))
    client = RosBridgeClient(transport=transport)
    client.rpc_key, client.epoch = 'bound', 'epoch'
    assert client.call('status', number=2**100) == dict(number=2**100)
    assert len(transport.queries) == 1
    transport = ClientTransport(RuntimeError('connection lost; outcome unknown'))
    client = RosBridgeClient(transport=transport)
    client.rpc_key, client.epoch = 'bound', 'epoch'
    with pytest.raises(RosError):
        client.call('submit')
    assert not transport.queries


def test_native_reply_preserves_legacy_json_values_outside_packed_domain():
    class ReplyTransport(Transport):
        def reply_rpc_value(self, *args):
            raise OverflowError('native integer range')
    transport = ReplyTransport()
    provider = RosProvider(transport=transport)
    try:
        provider._reply('rpc', 1, dict(number=2**100), 'msgpack')
        assert transport.replies[0][2] == dict(number=2**100)
    finally:
        provider.close()
