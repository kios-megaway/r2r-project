"""HTTP client for a configured interaction endpoint; no runtime session IDs required."""
import json
import urllib.parse
import urllib.request
import uuid


class InteractionClient:
    def __init__(self, endpoint, *, token=None, timeout=10):
        parsed = urllib.parse.urlsplit(endpoint)
        if parsed.scheme not in ('http', 'https') or not parsed.hostname or parsed.query or parsed.fragment or parsed.username:
            raise ValueError('HTTP(S) interaction endpoint required')
        self.endpoint = endpoint.rstrip('/')
        self.token = token
        self.timeout = timeout
        class NoRedirect(urllib.request.HTTPRedirectHandler):
            def redirect_request(self, *args, **kwargs):
                raise ValueError('interaction redirects are disabled')
        self.opener = urllib.request.build_opener(urllib.request.ProxyHandler({}), NoRedirect())

    def _request(self, suffix, body=None):
        headers = {'Accept': 'application/json'}
        if self.token: headers['Authorization'] = 'Bearer '+self.token
        raw = None if body is None else json.dumps(body, allow_nan=False).encode()
        if raw is not None: headers['Content-Type'] = 'application/json'
        return urllib.request.Request(self.endpoint+suffix, raw, headers)

    def _call(self, suffix='', body=None):
        with self.opener.open(self._request(suffix, body), timeout=self.timeout) as reply:
            return json.load(reply)

    def send(self, text, *, message_id=None):
        return self._call('/messages', {'text': text, 'message_id': message_id or uuid.uuid4().hex})

    def ports(self):
        return self._call('/ports')

    def write(self, port, data, *, type=None, message_id=None, timestamp_ms=None):
        from .msg.codec import Message, to_jsonable
        if isinstance(data, Message):
            type = type or data._type
            data = to_jsonable(data)
        if type is None:
            type = self.ports()['inputs'][port]['type']
        body = dict(port=port, type=type, data=data, message_id=message_id or uuid.uuid4().hex)
        if timestamp_ms is not None: body['timestamp_ms'] = timestamp_ms
        return self._call('/inputs', body)

    def read(self, port, *, after=0):
        return self._call('/outputs?' + urllib.parse.urlencode(dict(port=port, after=after)))

    def status(self):
        """Return the gateway's cached snapshot without waiting for model execution."""
        return self._call()

    def poll(self, *, after=0):
        return self._call('/events?after='+str(after))

    def cancel(self):
        return self._call('/cancel', {})

    def receipt(self, output_id, status):
        return self._call('/receipts', {'output_id': output_id, 'status': status})

    def events(self, *, after=0):
        """Blocking SSE iterator, independent of non-blocking send/status/poll calls."""
        request = self._request('/events?after='+str(after)+'&stream=1')
        request.add_header('Accept', 'text/event-stream')
        with self.opener.open(request, timeout=self.timeout) as reply:
            data = []
            for raw in reply:
                line = raw.decode('utf-8').rstrip('\r\n')
                if line.startswith('data:'): data.append(line[5:].lstrip())
                elif not line and data:
                    yield json.loads('\n'.join(data));data=[]
