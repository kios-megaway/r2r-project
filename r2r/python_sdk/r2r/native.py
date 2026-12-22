"""C ABI business handlers hosted by the shared scheduled-replica runtime.

Unscheduled plugins use Native Worker directly. This adapter owns no scheduler:
frame identity, topology, recovery and state fencing belong to ResidentService.
"""
import ctypes as C
import json
import hashlib
import platform
import sys
import threading
import time
import weakref
from dataclasses import asdict
from pathlib import Path
from types import ModuleType

from .base import R2RPrimitiveBase
from .primitive_result import PrimitiveResult


class Buffer(C.Structure):
    _fields_ = [('data', C.c_void_p), ('size', C.c_size_t)]


Release = C.CFUNCTYPE(None, Buffer)
HostCall = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_char_p, C.c_char_p,
                      C.c_void_p, C.c_size_t, C.POINTER(Buffer))
Create = C.CFUNCTYPE(C.c_void_p, C.POINTER(Buffer))
Init = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_char_p, C.POINTER(Buffer))
Execute = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_void_p, C.c_char_p, C.POINTER(Buffer))
Hook = C.CFUNCTYPE(C.c_int, C.c_void_p, C.POINTER(Buffer))
Destroy = C.CFUNCTYPE(None, C.c_void_p)
State = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_char_p, C.c_char_p, C.POINTER(Buffer))


class Host(C.Structure):
    _fields_ = [('abi_version', C.c_uint32), ('struct_size', C.c_size_t),
                ('context', C.c_void_p), ('call', HostCall), ('release', Release),
                ('capabilities', C.c_uint64), ('call_value', C.c_void_p)]


class Plugin(C.Structure):
    _fields_ = [('abi_version', C.c_uint32), ('struct_size', C.c_size_t),
                ('primitive_id', C.c_char_p), ('create', Create), ('init', Init),
                ('execute', Execute), ('cleanup', Hook), ('destroy', Destroy),
                ('release', Release), ('capabilities', C.c_uint64), ('invoke', Execute),
                ('configure', Init), ('setup', Hook), ('teardown', Hook), ('state', State), ('stream', Execute)]


def _json(value):
    return json.dumps(value, allow_nan=False, separators=(',', ':')).encode()


def _plain(value, packed_bytes=False):
    if value is None or type(value) in (bool, int, float, str):
        return value
    if hasattr(value, '_fields'):
        return {name: _plain(getattr(value, name), packed_bytes) for name in value._fields}
    if hasattr(value, 'to_dict'):
        return _plain(value.to_dict(), packed_bytes)
    if isinstance(value, dict):
        return {name: _plain(item, packed_bytes) for name, item in value.items()}
    if packed_bytes and isinstance(value, (bytes, bytearray)):
        return bytes(value)
    if packed_bytes and isinstance(value, memoryview) and value.ndim == 1 and value.format == 'B':
        return bytes(value)
    if isinstance(value, (bytes, bytearray, memoryview)):
        return list(value)
    if isinstance(value, (list, tuple)):
        return [_plain(item, packed_bytes) for item in value]
    return value


class NativePrimitive(R2RPrimitiveBase):
    def __init__(self):
        super().__init__()
        self._instance = None
        self._buffers = {}
        self._buffer_lock = threading.Lock()
        self._local = threading.local()
        self._topics = {}
        self._host_call = HostCall(self._dispatch)
        self._host_release = Release(self._release_host_buffer)
        # The base JSON ABI is supported by every SDK v1 plugin.
        self._host = self._stream_host(Host(1, C.sizeof(Host), None, self._host_call,
                                          self._host_release, 0, None))

    def _release_host_buffer(self, value):
        with self._buffer_lock:
            self._buffers.pop(value.data, None)

    def _buffer(self, value, out):
        value = bytes(value)
        storage = C.create_string_buffer(value)
        address = C.addressof(storage)
        with self._buffer_lock:
            self._buffers[address] = storage
        out[0] = Buffer(address, len(value))

    def _call(self, method, *args):
        result = Buffer()
        self._local.error = None
        status = method(*args, C.byref(result))
        try:
            value = C.string_at(result.data, result.size) if result.size else b''
        finally:
            self._plugin.release(result)
        if status < 0:
            error = self._local.error
            self._local.error = None
            if error is not None:
                raise error
            raise RuntimeError(value.decode('utf-8', errors='replace') or 'native plugin failed')
        self._local.error = None
        return value

    def init(self, params):
        if self._instance is not None:
            raise RuntimeError('native instance must be released before reinitialization')
        error = Buffer()
        self._instance = self._plugin.create(C.byref(error))
        try:
            message = C.string_at(error.data, error.size) if error.size else b''
        finally:
            self._plugin.release(error)
        if not self._instance:
            raise RuntimeError(message.decode() or 'native create failed')
        self._call(self._plugin.init, self._instance, _json(params))

    def configure(self, config):
        if self._plugin.struct_size >= Plugin.state.offset and self._plugin.configure:
            self._call(self._plugin.configure, self._instance, _json(config))

    def setup(self):
        if self._plugin.struct_size >= Plugin.state.offset and self._plugin.setup:
            self._call(self._plugin.setup, self._instance)

    def teardown(self):
        if self._instance is None:
            return
        if self._plugin.struct_size >= Plugin.state.offset and self._plugin.teardown:
            self._call(self._plugin.teardown, self._instance)

    def cleanup(self):
        if self._instance is None:
            return
        instance, self._instance = self._instance, None
        try:
            self._call(self._plugin.cleanup, instance)
        finally:
            self._plugin.destroy(instance)

    def _context(self, context=None):
        value = dict(params=self.params, session_id=getattr(self, '_session_id', ''),
                     step_id=getattr(self, '_step_id', ''))
        if context is not None:
            for name in ('session_id', 'request_id', 'operation_id', 'service_id',
                         'instance_id', 'activation', 'device_grants', 'invocation', 'replica_context'):
                if hasattr(context, name):
                    value[name] = getattr(context, name)
        return value

    def _execute(self):
        value = self._call(self._plugin.execute, self._instance, C.byref(self._host),
                           _json(self._context()))
        return json.loads(value)

    def _serve(self, request, context):
        return self._invoke_native('serve', request, context)

    def _invoke_native(self, interface, payload, context):
        value = self._context(context)
        value.update(interface=interface, payload=payload)
        host = self._invocation_host(context)
        result = json.loads(self._call(self._plugin.invoke, self._instance,
                                      C.byref(host), _json(value)))
        outcome = PrimitiveResult()
        outcome._content = result
        return outcome

    def _arbitrate(self, event, frozen):
        return self._arbitrate_with_context(event, frozen, None)

    def _arbitrate_with_context(self, event, frozen, context):
        result = self._invoke_native('arbitrate', dict(event=event, context=frozen), context).to_dict()
        decision = result['data']
        if frozen.get('schema_version') == 'r2r.arbitration.context.v2':
            if (decision.get('schema_version') != 'r2r.arbitration.response.v2'
                    or decision.get('base') != frozen.get('base')):
                raise ValueError('native arbitration response identity mismatch')
            decision = {key: value for key, value in decision.items() if key not in ('schema_version', 'base')}
        return decision

    def _stream(self, operation, context, **fields):
        value = self._context(context)
        for name in ('input_id', 'partition_key', 'sequence', 'generation'):
            value[name] = getattr(context, name)
        value['replica_context'] = dict(affinity_key=context.partition_key)
        value.update(interface=operation, **{name: _plain(item) for name, item in fields.items()})
        host = self._invocation_host(context)
        outputs = json.loads(self._call(self._plugin.stream, self._instance,
                                       C.byref(host), _json(value)))
        if not isinstance(outputs, dict):
            raise ValueError('Stream handler must return an output-port mapping')
        declarations = {port['name']: port.get('type', '') for port in self.__r2r_spec__.get('outputs', [])}
        return {port: self._output_message(declarations.get(port, ''), message)
                for port, message in outputs.items()}

    @staticmethod
    def _output_message(type_name, value):
        if type_name:
            from .msg.port import PortType
            from .msg import message_class
            declared = PortType(type_name)
            typed = declared.structured or (isinstance(value, dict) and
                ((declared.name == 'r2r_msgs/msg/Json' and 'json' in value) or
                 (declared.name == 'r2r_msgs/msg/Bytes' and 'data' in value)))
            if typed:
                cls = message_class(declared.name)
                return cls.from_dict(NativePrimitive._message_fields(cls, value))
        return _plain(value)

    @staticmethod
    def _message_fields(cls, value):
        if not isinstance(value, dict):
            return value
        from .msg import message_class
        result = dict(value)
        for field in cls._msgdef.fields:
            if field.name not in result:
                continue
            item, kind = result[field.name], field.type
            if kind.array is not None and isinstance(item, bytes) and kind.base not in ('uint8', 'byte', 'char'):
                result[field.name] = list(item)
            elif not kind.is_primitive:
                child = message_class(kind.base, cls._registry)
                if kind.array is None:
                    result[field.name] = NativePrimitive._message_fields(child, item)
                elif isinstance(item, list):
                    result[field.name] = [NativePrimitive._message_fields(child, part) for part in item]
        return result

    def _state(self, operation, context, **fields):
        value = dict(asdict(context), **fields)
        return json.loads(self._call(self._plugin.state, self._instance,
                                    operation.encode(), _json(value)))

    def _invocation_host(self, context):
        # Keep cancellation attached to this call, including its C++ child threads.
        callback = HostCall(lambda *args: self._dispatch(*args, request_context=context))
        return self._stream_host(Host(1, C.sizeof(Host), None, callback, self._host_release, 0, None), context)

    def _stream_host(self, host, context=None):
        try:
            import r2r_worker_zenoh as bridge
        except ImportError:
            return host
        factory = getattr(bridge, '_NativeStreamHost', None)
        if factory is None:
            return host
        owner = weakref.ref(self)
        native = factory(C.addressof(host),
            lambda operation, args, value: owner()._dispatch_value(operation, args, value, context),
            lambda error, address: owner()._value_error(error, address))
        view = Host.from_address(native.address)
        # Both the native struct and the legacy ctypes callbacks outlive the call.
        view._native_stream = native
        view._legacy_host = host
        return view

    def _value_error(self, error, address):
        self._local.error = error
        self._buffer(str(error).encode(), C.cast(address, C.POINTER(Buffer)))

    def _dispatch_value(self, operation, args, value, request_context=None):
        previous = getattr(self._local, 'context', None)
        self._local.context = request_context
        try:
            if operation == 'read_json':
                return self._read_stream(args, packed_bytes=args.get("stream_bytes", False))
            if operation == 'write_json':
                self._write_stream(args, value)
                return True
            if operation == 'cancelled':
                import r2r_worker_stream as ws
                return ws.is_cancelled() or (request_context is not None and request_context.cancelled())
            raise ValueError('unsupported native value operation: ' + operation)
        finally:
            self._local.context = previous

    def _read_stream(self, args, packed_bytes=False):
        port = self.get_input_stream(args['port'])
        if port is None:
            raise ValueError('undeclared input port: ' + args['port'])
        value = port.read(args.get('timeout_ms', 1000))
        if isinstance(value, (bytes, bytearray, memoryview)):
            type_name = getattr(port, 'type_name', '')
            if type_name == 'r2r_msgs/msg/Bytes':
                value = dict(data=bytes(value))
            elif type_name == 'std_msgs/msg/String':
                value = dict(data=bytes(value).decode())
            else:
                value = json.loads(bytes(value))
        return _plain(value, packed_bytes)

    def _write_stream(self, args, value):
        port = self.get_output_stream(args['port'])
        if port is None:
            raise ValueError('undeclared output port: ' + args['port'])
        if not port.write(self._output_message(port.type_name, value)):
            raise RuntimeError('stream write failed')

    def _dispatch(self, opaque, operation, args, data, size, out, request_context=None):
        previous = getattr(self._local, 'context', None)
        self._local.context = request_context
        try:
            value = self._operation(operation.decode(), json.loads(args or b'{}'),
                                    C.string_at(data, size) if size else b'')
            if value is None:
                return 0
            self._buffer(value, out)
            return 1
        except BaseException as error:
            # Preserve StreamStopped/restart/cancellation across the noexcept C ABI.
            self._local.error = error
            try:
                self._buffer(str(error).encode(), out)
            except BaseException:
                pass
            return -1
        finally:
            self._local.context = previous

    def _operation(self, operation, args, raw):
        import r2r_worker_stream as ws
        if operation == 'cancelled':
            context = getattr(self._local, 'context', None)
            cancelled = ws.is_cancelled() or (context is not None and context.cancelled())
            return b'1' if cancelled else b'0'
        if operation == 'read_json':
            value = self._read_stream(args)
            return None if value is None else _json(value)
        if operation == 'write_json':
            self._write_stream(args, json.loads(raw))
            return b''
        if operation == 'read':
            port = self.get_input_stream(args['port'])
            if port is None:
                raise ValueError('undeclared input port: ' + args['port'])
            value = port.read_raw(args.get('timeout_ms', 1000))
            if value is None:
                return None
            return bytes(value)
        if operation == 'write':
            port = self.get_output_stream(args['port'])
            if port is None:
                raise ValueError('undeclared output port: ' + args['port'])
            if not port.write(raw):
                raise RuntimeError('stream write failed')
            return b''
        if operation in ('stream_skip', 'stream_complete'):
            processing = ws._replica_processing
            if processing is None:
                raise ValueError('frame completion requires scheduled Stream processing')
            accepted = (processing.skip(args.get('reason', '')) if operation == 'stream_skip'
                        else processing.complete())
            if not accepted:
                raise RuntimeError('stream completion queue is full')
            return b''
        if operation == 'ros_interface_hash':
            from .ros_contracts import interface_hash
            return interface_hash(args['type']).encode()
        if operation.startswith('ros_rpc_'):
            transport = ws._zenoh
            key = args['key']
            if operation == 'ros_rpc_query':
                return bytes(transport.query_rpc(key, raw, args.get('timeout_ms', 3000),
                                                 args.get('secret_file', '')))
            if operation == 'ros_rpc_declare':
                transport.declare_rpc(key, args.get('secret_file', ''), args.get('max_pending', 64))
                return b''
            if operation == 'ros_rpc_receive':
                message = transport.receive_rpc(key, args.get('timeout_ms', 100))
                if message is None:
                    return None
                return _json(dict(id=message[0], request=json.loads(message[1])))
            if operation == 'ros_rpc_reply':
                if not transport.reply_rpc(key, args['id'], raw):
                    return None
                return b''
            if operation == 'ros_rpc_undeclare':
                transport.undeclare_rpc(key)
                return b''
        if operation == 'report_status':
            self.report_status(healthy=args['healthy'], details=args['details'])
            return b''
        if operation == 'memory':
            from .memory import MemoryClient
            from .management import DaemonError
            action = args.pop('action')
            try:
                return _json(dict(data=MemoryClient().request(action, **args)))
            except DaemonError as error:
                return _json(dict(error=dict(code=error.code, message=str(error))))
        if operation == 'input_blob':
            return ws.get_blob_data(index=args.get('index'), port=args.get('port'))
        if operation == 'output_blob':
            ws.add_return_blob(raw, port=args['port'], mime_type=args['mime'])
            return b''
        if operation == 'emit':
            self.emit_signal(args['signal'], args.get('data', {}))
            return b''
        if operation == 'wait_signal':
            value = self.wait_signal(args['signal'], args.get('timeout_ms', 1000))
            return None if value is None else _json(_plain(value))
        if operation == 'topic_advertise':
            ws.advertise(args['topic'], args.get('congestion_control', 'drop'))
            return b''
        if operation in ('topic_publish', 'topic_publish_raw'):
            value = json.loads(raw) if operation == 'topic_publish' else raw
            if not ws.publish(args['topic'], value, type=args.get('type') or None):
                raise RuntimeError('topic publish failed')
            return b''
        if operation == 'topic_subscribe':
            topic = args['topic']
            key = 'native:' + topic
            ws._zenoh.declare_subscriber(key, ws._pubsub_topic_key(topic),
                queue_max_messages=args.get('queue_max_messages', 256),
                queue_max_bytes=args.get('queue_max_bytes', 64 << 20),
                overflow_policy=args.get('overflow_policy', 'drop_oldest'))
            self._topics[topic] = (key, ws._topic_port_type(args.get('type') or None))
            return b''
        if operation in ('topic_receive', 'topic_receive_raw'):
            key, port_type = self._topics[args['topic']]
            timeout = args.get('timeout_ms', 1000)
            deadline = time.monotonic() + max(0, timeout) / 1000
            while True:
                if self._operation('cancelled', {}, b'') == b'1':
                    return None
                remaining = max(0, int((deadline-time.monotonic())*1000))
                raw = ws._zenoh.read(key, 50 if timeout < 0 else min(50, remaining))
                if raw is not None:
                    break
                if timeout >= 0 and time.monotonic() >= deadline:
                    return None
            if operation == 'topic_receive_raw':
                return bytes(raw)
            value, error = ws._pubsub_decode_checked(raw, port_type)
            if error:
                raise ValueError(error)
            return _json(_plain(value))
        if operation == 'topic_unsubscribe':
            entry = self._topics.pop(args['topic'], None)
            if entry:
                ws._zenoh.undeclare(entry[0])
            return b''
        if operation == 'topic_stats':
            return _json(ws.get_stats())
        raise ValueError('unsupported native host operation: ' + operation)


def load_native_module(reference, root):
    """Load an exact native release; plugin code is loaded only inside a Worker."""
    import yaml
    from .primitive_reference import split_reference
    from .spec_validation import require_valid_spec
    root = Path(root).resolve()
    identity, version = split_reference(reference)
    metadata = json.loads((root / 'native-build.json').read_text())
    spec = yaml.safe_load((root / 'r2r_package.yaml').read_text())
    require_valid_spec(spec, reference)
    if (spec['id'] != identity or (version and spec['version'] != version)
            or spec['lang'] != 'cpp' or metadata.get('sdk_abi') != 1
            or metadata.get('id') != identity or metadata.get('system') != platform.system()
            or metadata.get('architecture') != platform.machine()):
        raise ValueError('incompatible native primitive package')
    name = '_r2r_native_' + hashlib.sha256((identity+'@'+spec['version']).encode()).hexdigest()
    existing = sys.modules.get(name)
    if existing is not None:
        if existing.__file__ != str(root / 'r2r_package.yaml'):
            raise ValueError('native primitive release loaded from conflicting paths')
        return existing
    library = C.CDLL(str(root / 'lib/primitive.so'))
    entry = library.r2r_get_plugin_v1
    entry.restype = C.POINTER(Plugin)
    pointer = entry()
    if not pointer:
        raise ValueError('missing native plugin descriptor')
    plugin = pointer.contents
    if (plugin.abi_version != 1 or plugin.struct_size < Plugin.capabilities.offset
            or not plugin.primitive_id or plugin.primitive_id.decode() != identity):
        raise ValueError('incompatible native plugin ABI or identity')
    if not all((plugin.create, plugin.init, plugin.execute, plugin.cleanup, plugin.destroy, plugin.release)):
        raise ValueError('incomplete native plugin entry')
    caps = plugin.capabilities if plugin.struct_size >= Plugin.state.offset else 4
    if caps & 3 and not all((plugin.invoke, plugin.configure, plugin.setup, plugin.teardown)):
        raise ValueError('incomplete native handler ABI')
    for field, bit in (('supports_service', 1), ('supports_arbitration', 2)):
        if field in spec and spec[field] != bool(caps & bit):
            raise ValueError(field + ' does not match native implementation')
        spec[field] = bool(caps & bit)
    attributes = dict(__module__=name, __r2r_spec__=spec, _plugin=plugin, _library=library)
    if caps & 4:
        attributes['execute'] = NativePrimitive._execute
    if caps & 1:
        attributes['serve'] = NativePrimitive._serve
        spec.setdefault('operation_protocol', 'r2r.operation.v1')
    if caps & 2:
        attributes['arbitrate'] = NativePrimitive._arbitrate
        spec.setdefault('arbitration_protocol', 'r2r.arbitration.v1')
        if spec['arbitration_protocol'] == 'r2r.arbitration.v2' and not caps & 8:
            raise ValueError('native plugin lacks arbitration v2 SDK capability')
    policy = spec.get('scheduling', {})
    if caps & (64 | 128):
        if plugin.struct_size < C.sizeof(Plugin) or not plugin.stream:
            raise ValueError('incomplete native Stream ABI')
        if caps & 64:
            attributes['process_stream'] = lambda self, port, message, context: self._stream(
                'process_stream', context, port=port, message=message)
        if caps & 128:
            attributes['aggregate_stream_results'] = lambda self, results, context: self._stream(
                'aggregate_stream_results', context, results=results)
    if policy.get('stateful_handoff'):
        if plugin.struct_size < Plugin.stream.offset or not caps & 16 or not plugin.state:
            raise ValueError('stateful replicas require export_state() and import_state()')
        attributes['export_state'] = lambda self, context: self._state('export', context)
        attributes['import_state'] = lambda self, state, context: self._state('import', context, state=state)
        if policy.get('state_model') == 'mergeable':
            if not caps & 32:
                raise ValueError('mergeable replicas require export_delta() and merge_state()')
            attributes['export_delta'] = lambda self, context: self._state('delta', context)
            attributes['merge_state'] = lambda self, delta, context: self._state('merge', context, delta=delta)
    primitive_type = type('NativeHandler', (NativePrimitive,), attributes)
    from .invocation import declare_service
    declare_service(spec, primitive_type)
    module = ModuleType(name)
    module.__file__ = str(root / 'r2r_package.yaml')
    module.UserPrimitive = primitive_type
    sys.modules[name] = module
    return module
