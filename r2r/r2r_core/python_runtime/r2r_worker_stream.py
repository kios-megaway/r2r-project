"""Worker stream adapters backed by the C++ Zenoh bridge.

The Worker owns the Zenoh session and exposes it through r2r_worker_zenoh.
This module installs the Worker implementations on R2RPrimitiveBase at startup,
keeping stream behavior tied to the runtime rather than an unrelated installed
SDK copy. It runs in Worker processes and does not alter the Daemon process.
"""

import os
import sys
import time
import json
import threading

try:
    import r2r_worker_zenoh as _zenoh
except ImportError as e:  # pragma: no cover - only triggers when the C++ module is not registered
    _zenoh = None
    _zenoh_import_error = e

# Old r2r. types (python_sdk/r2r/ types) are not in python_runtime/r2r: add the r2r directory for SDK to
# Up to __path_of the r2r package, leave the old primitive that remains import r2r. types available. Port type checks have been changed to r2r.msg.
def _bridge_sdk_types():
    import r2r as _r2r_pkg
    try:
        import r2r.types  # Directly available
        return
    except Exception:
        pass
    sdk_dir = os.environ.get("R2R_PYTHON_SDK_DIR", "")
    if not sdk_dir:
        here = os.path.dirname(os.path.abspath(__file__))
        # python_runtime -> r2r_core -> r2r -> python_sdk/r2r
        sdk_dir = os.path.abspath(os.path.join(here, "..", "..", "python_sdk", "r2r"))
    if os.path.isdir(sdk_dir) and sdk_dir not in _r2r_pkg.__path__:
        _r2r_pkg.__path__.append(sdk_dir)


try:
    _bridge_sdk_types()
except Exception:  # pragma: no cover
    pass

# Port data type. r2r.msg is published with python_runtime and is always available;
# The failure of the import indicates that the deployment is flawed, downgraded to a pass-over and alarm once, rather than preventing all fluents from coming up.
try:
    from r2r.msg import port as _msgport
except Exception as e:  # pragma: no cover
    _msgport = None
    print("[WorkerStream] r2r.msg 不可用，端口类型检查关闭: %s" % e, file=sys.stderr, flush=True)


class WorkerStreamContext:
    """Stream endpoints for the currently executing step.

    Input and output maps are separate because both directions can use port names
    such as "0". Transport maps follow the same separation, allowing streams to
    select Zenoh or shared memory independently in each direction."""

    def __init__(self):
        self.session_id = ""
        self.step_id = ""
        self.debug_mirrors = {}
        self.output_topics = {}      # Port Name -> topic
        self.input_topics = {}       # Port Name -> topic
        self.output_transports = {}  # Port Name -> "zenoh" | "shm"
        self.input_transports = {}   # Port Name -> "zenoh" | "shm"

    def reset(self):
        self.session_id = ""
        self.step_id = ""
        self.debug_mirrors = {}
        self.output_topics = {}
        self.input_topics = {}
        self.output_transports = {}
        self.input_transports = {}


_context = WorkerStreamContext()
_replica_processing = None


def set_replica_processing(processing):
    global _replica_processing
    _replica_processing = processing


def get_worker_context():
    return _context


def is_worker_mode():
    """The Worker model is based on the availability of the C++ bridge module"""
    return _zenoh is not None


def init_zenoh(config_json=None):
    """
    Opens a Zenoh session for Worker (Choose etc.)

    Configures the environment variable from R2R_ZENOH_CONFIG, injected by Daemon during fork.
    """
    if _zenoh is None:
        print("[WorkerStream] r2r_worker_zenoh 模块不可用: %s" % _zenoh_import_error,
              file=sys.stderr, flush=True)
        return False

    if _zenoh.is_open():
        return True

    if config_json is None:
        config_json = os.environ.get("R2R_ZENOH_CONFIG", "{}")

    # Explicit local daemon routes can race transport readiness on a cold
    # restart. Retry opening the transport, never task/operation execution.
    retry_seconds = float(os.environ.get('R2R_ZENOH_OPEN_RETRY_SECONDS', '0'))
    deadline = time.monotonic() + max(0, min(retry_seconds, 15))
    while True:
        try:
            _zenoh.open(config_json)
            print("[WorkerStream] Zenoh 会话已建立 (PID=%d)" % os.getpid(), flush=True)
            return True
        except Exception as e:
            if time.monotonic() >= deadline:
                print("[WorkerStream] Zenoh 会话建立失败: %s" % e, file=sys.stderr, flush=True)
                return False
            time.sleep(0.2)


def apply_stream_context(session_id, step_id, output_topics, input_topics,
                         output_transports=None, input_transports=None,
                         output_ready_ids=None, input_ready_ids=None,
                         defer_endpoints=False):
    """Declare this step's stream endpoints before primitive execution.

    Input and output maps remain separate because their port names can overlap.
    Zenoh subscribers are created before execution; scheduler-managed consumers
    acknowledge readiness through frame probes. Independent Pub/Sub endpoints
    without consumer identities do not participate in that readiness handshake.
    SHM ring buffers retain frames for readers that attach later.

    Optional transport maps default to Zenoh for existing callers.
    """
    _context.session_id = session_id or ""
    _context.step_id = step_id or ""
    _context.output_topics = dict(output_topics or {})
    _context.input_topics = dict(input_topics or {})
    _context.output_transports = dict(output_transports or {})
    _context.input_transports = dict(input_transports or {})
    output_ready_ids = output_ready_ids or {}
    input_ready_ids = input_ready_ids or {}

    # A scheduled Stream service owns stable business ports through its
    # elected aggregator. ReplicaStream declares those endpoints as membership
    # changes; declaring them here would create duplicate consumers/publishers.
    if defer_endpoints:
        return True

    if not _context.output_topics and not _context.input_topics:
        return True

    # SHM streams use their ring buffers without opening a Zenoh session.
    # As long as there's one runaway Zenoh, you have to talk first.
    all_transports = list(_context.output_transports.values()) + \
                     list(_context.input_transports.values())
    needs_zenoh = (len(all_transports) < len(_context.output_topics) + len(_context.input_topics)
                   or any(t != "shm" for t in all_transports))

    if needs_zenoh and not init_zenoh():
        return False

    ok = True
    for port, topic in _context.output_topics.items():
        if not topic:
            print("[WorkerStream] 输出流 %r 缺少 topic" % port, file=sys.stderr, flush=True)
            ok = False
            continue
        transport = _context.output_transports.get(port, "zenoh")
        try:
            _zenoh.declare_publisher(port, topic, transport, output_ready_ids.get(port, []))
        except Exception as e:
            print("[WorkerStream] 声明 publisher 失败 (%s -> %s, %s): %s"
                  % (port, topic, transport, e), file=sys.stderr, flush=True)
            ok = False

    for port, topic in _context.input_topics.items():
        if not topic:
            print("[WorkerStream] 输入流 %r 缺少 topic" % port, file=sys.stderr, flush=True)
            ok = False
            continue
        transport = _context.input_transports.get(port, "zenoh")
        try:
            _zenoh.declare_subscriber(port, topic, transport, 0, 0, "",
                                      input_ready_ids.get(port, ""))
        except Exception as e:
            print("[WorkerStream] 声明 subscriber 失败 (%s -> %s, %s): %s"
                  % (port, topic, transport, e), file=sys.stderr, flush=True)
            ok = False

    return ok


def _blob_serve(data):
    # Pure SHM step does not open Zenoh sessions; sidelines to queryable open as required
    if not _zenoh.is_open() and not init_zenoh():
        raise RuntimeError("Zenoh 会话不可用")
    return _zenoh.serve_blob(data)


def _blob_fetch(key, timeout_ms):
    if not _zenoh.is_open() and not init_zenoh():
        raise RuntimeError("Zenoh 会话不可用")
    return _zenoh.fetch_blob(key, int(timeout_ms))


if _msgport is not None and _zenoh is not None and hasattr(_zenoh, "serve_blob"):
    _msgport.set_blob_backend(_blob_serve, _blob_fetch)


def transport_of(port_name):
    """Return the active stream transport, "shm" or "zenoh".

    A configured SHM endpoint can fall back to Zenoh if attachment fails, for example
    when /dev/shm is full. This query reports the active handle rather than intent."""
    if _zenoh is None:
        return "zenoh"
    return _zenoh.transport_of(str(port_name))


class StreamFrameTooLarge(ValueError):
    """Single frame exceeding SHM ring capacity (same node stream)"""


def _max_message_size(stream_id):
    f = getattr(_zenoh, "max_message_size", None)  # The old r2r_worker_zenoh does not have this function: no limit
    return f(stream_id) if f is not None else 0


class WorkerOutputStream:
    """Output handle backed by the C++ Worker stream bridge.

    An optional PortType controls R2RM encoding of message objects and dictionaries.
    Raw bytes and text keep their legacy representation and are validated against
    the declared type. A mismatch raises PortTypeError to identify producer errors."""

    def __init__(self, stream_id, port_type=None):
        self.stream_id = stream_id
        self._pt = port_type
        self._closed = False
        self._seq = 0

    @property
    def type_name(self):
        return self._pt.name if self._pt is not None else ""

    def write(self, data):
        if self._closed:
            return False
        if self._pt is not None and _msgport is not None:
            payload = _msgport.encode_for_port(self._pt, data, self.stream_id, seq=self._seq)
            self._seq += 1
        elif isinstance(data, str):
            payload = data.encode("utf-8")
        elif isinstance(data, (bytes, bytearray, memoryview)):
            payload = bytes(data)
        else:
            raise TypeError("write() 需要 bytes/str，收到 %s" % type(data).__name__)
        # The upper limit of the SHM flow frame is determined by the ring capacity and the frame beyond is never written in. Errors must be reported and not returned to False:
        # Otherwise, when the same task is moved to the same node (SHM), it is normal when it is lost silently and when it crosses the node (Zenoh) and it moves with the movement.
        limit = _max_message_size(self.stream_id)
        if limit and len(payload) > limit:
            raise StreamFrameTooLarge(
                "输出流 %r 单帧 %d 字节超过同节点 SHM 环上限 %d 字节；"
                "请调大工程 extensions.shm_capacity_mb，或改用 rpc 端口 / 压缩数据"
                % (self.stream_id, len(payload), limit))
        return _zenoh.publish(self.stream_id, payload)

    def close(self):
        # The life cycle of publisher is centrally managed by C++ side-by-side session, only marked positions
        self._closed = True

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()
        return False


class DebugWorkerOutputStream(WorkerOutputStream):
    """Debug-only mirror; the regular writer has no per-frame tracing branch."""
    def write(self, data):
        if self._closed:
            return False
        if self._pt is not None and _msgport is not None:
            payload = _msgport.encode_for_port(self._pt, data, self.stream_id, seq=self._seq)
            self._seq += 1
        elif isinstance(data, str):
            payload = data.encode('utf-8')
        elif isinstance(data, (bytes, bytearray, memoryview)):
            payload = bytes(data)
        else:
            raise TypeError('write() requires bytes/str or a declared message')
        limit = _max_message_size(self.stream_id)
        if limit and len(payload) > limit:
            raise StreamFrameTooLarge('debug output frame exceeds SHM capacity')
        result = _zenoh.publish(self.stream_id, payload)
        try:
            _zenoh.publish_debug(_context.debug_mirrors[self.stream_id], payload)
        except Exception:
            pass
        return result


class WorkerInputStream:
    """Input handle with decoded, raw, and typed read methods.

    read() decodes R2RM frames and preserves legacy raw bytes. In strict mode,
    mismatched frames are dropped and counted; warn mode reports and delivers them.
    read_raw() preserves all wire bytes, including frame headers. read_msg() also
    converts legacy JSON or text into the declared port message type."""

    def __init__(self, stream_id, port_type=None):
        self.stream_id = stream_id
        self._pt = port_type
        self._closed = False
        self.rejected = 0  # Number of abandoned entries under strict due to non-conformity of type

    @property
    def type_name(self):
        return self._pt.name if self._pt is not None else ""

    def read_raw(self, timeout_ms=1000):
        if self._closed:
            return None
        return _zenoh.read(self.stream_id, timeout_ms)

    def _next_checked(self, timeout_ms):
        """Take the next data checked by type and return to (header, raw); timed out (None, None)"""
        while True:
            raw = self.read_raw(timeout_ms)
            if raw is None or self._pt is None or _msgport is None:
                return None, raw
            hdr, ok, err = _msgport.check_incoming(self._pt, raw)
            if ok:
                return hdr, raw
            mode = _msgport.check_mode()
            print("[WorkerStream] 输入流 %r 类型不符: %s%s" % (
                self.stream_id, err, "，已丢弃" if mode == "strict" else ""),
                file=sys.stderr, flush=True)
            if mode != "strict":
                return hdr, raw
            self.rejected += 1
            timeout_ms = 0  # I've been waiting once. I'll follow up on what's arrived.

    def read(self, timeout_ms=1000):
        """Returns message objects (R2RM frame) or bytes (old format), returns None over time"""
        hdr, raw = self._next_checked(timeout_ms)
        if raw is None:
            return None
        if hdr is None:
            return raw
        return _msgport.decode_frame(hdr, raw)

    def read_msg(self, timeout_ms=1000):
        """Always return messages of port declared type, return None over time"""
        hdr, raw = self._next_checked(timeout_ms)
        if raw is None:
            return None
        if hdr is not None:
            return _msgport.decode_frame(hdr, raw)
        if self._pt is None or _msgport is None:
            raise RuntimeError("端口 %r 无类型声明，无法解成消息" % self.stream_id)
        return _msgport.to_message(self._pt, raw)

    def pending(self):
        return _zenoh.pending_count(self.stream_id)

    def close(self):
        self._closed = True

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()
        return False


def get_output_stream(port_name, port_type=None):
    port_name = str(port_name)
    if _replica_processing is not None and port_name == _replica_processing.output_port:
        from r2r.stream_processing import OutputPort
        return OutputPort(_replica_processing, port_name, getattr(port_type, "name", ""))
    if port_name not in _context.output_topics:
        print("[WorkerStream] 输出流 %r 不在当前步骤的上下文中 (可用: %s)"
              % (port_name, sorted(_context.output_topics)), file=sys.stderr, flush=True)
        return None
    if port_name in _context.debug_mirrors:
        return DebugWorkerOutputStream(port_name, port_type)
    return WorkerOutputStream(port_name, port_type)


def _declared_port(primitive, port_name, is_output):
    """Resolve a local input/output declaration to PortType, or None.

    The primitive's __r2r_spec__ is authoritative. Missing declarations or unavailable
    message support select passthrough handling."""
    if _msgport is None:
        return None
    try:
        spec = getattr(primitive.__class__, "__r2r_spec__", None)
        if not spec:
            return None
        for port in spec.get("outputs" if is_output else "inputs", []):
            if isinstance(port, dict) and str(port.get("name", "")) == str(port_name):
                t = port.get("type", "") or ""
                return _msgport.PortType(t, port.get("encoding", "cdr")) if t else None
    except Exception as e:  # noqa: BLE001
        print("[WorkerStream] 解析端口 %r 类型失败: %s" % (port_name, e), file=sys.stderr, flush=True)
    return None


def _declared_output_type(primitive, port_name):
    """Compatible with old calls: returns the type of output port statement (after standardization), no ""."""
    pt = _declared_port(primitive, port_name, True)
    return pt.name if pt is not None else ""


def get_input_stream(port_name, port_type=None):
    port_name = str(port_name)
    if _replica_processing is not None and port_name == _replica_processing.input_port:
        from r2r.stream_processing import InputPort
        return InputPort(_replica_processing, port_name, getattr(port_type, "name", ""))
    if port_name not in _context.input_topics:
        print("[WorkerStream] 输入流 %r 不在当前步骤的上下文中 (可用: %s)"
              % (port_name, sorted(_context.input_topics)), file=sys.stderr, flush=True)
        return None
    return WorkerInputStream(port_name, port_type)


def input_queue_stats():
    """Backlog, discard and frame waiting times (ms) for each Zenoh input stream."""
    return _zenoh.input_queue_stats() if _zenoh is not None else {}


def get_stats():
    if _zenoh is None:
        return {}
    return _zenoh.get_stats()


# -----------------------------------------------------------------------------
# Topic publication and subscription.
#
# Fundamental difference with signals / streams: no pre-declaration of connection in tasks.yaml 's DAG.
# The primitive is published under any topic name at the time of its operation and can be received by any number of undeclared subscribers -
# This is the original pub/sub syntax (publishing person does not know the subscriber, the subscriber comes and goes at any time).
#
# Subscription callbacks run on a background thread.
# --------------------------------------------
# At the bottom of the C++ bridge, the pick-up is a Poll model: Zenoh returns only to C++ deque (without touching GIL).
# Python lateral _zenoh.read() blocked (read already gil_scoped_release).
# Python needs acquire GIL, run one-way with execute()
# The Worker model is competitive and has no precedent for a full-code repository. So here's the mature poll skeleton: each
# subscribe sets up a back-stage thread cycle of read(), picks up messages and then calls callback in the line.
#
# Use constraints: callback runs the background line -- do not block it, access the primitive sharing status.
# Self-locking. This is the inherent nature of the callback-type pub/sub.
#
# Namespace r2r/pubsub/<topic> with r2r/signal/, r2r/task/stream/, r2r/nodes/,
# r2r/rpc/, for example, does not conflict with prefixes. Trans-nodal broadcasts are the natural capacity of the Zenoh peer model, not necessary
# Additional configuration. Semantics are fire-and-forget: Messages published before subscription is created are not reserved, late
# The subscriber will miss the previous message (unlike the signals compiler Wire table).
# -----------------------------------------------------------------------------

_PUBSUB_PREFIX = "r2r/pubsub/"


def _pubsub_topic_key(topic):
    """Spell user topic as complete Zenoh key extr."""
    return _PUBSUB_PREFIX + str(topic)


# Cache only known schemas; a later Python-only registration can become eligible.
_native_topic_codecs = {}
_topic_port_types = {}

def _topic_port_type(declared):
    if not declared or _msgport is None:
        return None
    registry = _msgport.default_registry()
    key = (registry, declared)
    pt = _topic_port_types.get(key)
    if pt is None:
        pt = _msgport.PortType(declared)
        if pt.known:
            if len(_topic_port_types) >= 64:
                _topic_port_types.clear()
            _topic_port_types[key] = pt
    return pt


def _native_topic_codec(pt):
    if pt is None or not pt.structured or pt.encoding != "cdr":
        return None
    factory = getattr(_zenoh, "_TopicCodec", None)
    if factory is None:
        return None
    registry = _msgport.default_registry()
    key = (registry, pt.name, factory)
    if key not in _native_topic_codecs:
        cls = _msgport.message_class(pt.name)
        try:
            codec = factory(pt.name, registry.type_hash(pt.name))
        except RuntimeError:
            codec = None
        if len(_native_topic_codecs) >= 64:
            _native_topic_codecs.clear()
        _native_topic_codecs[key] = (codec, cls)
    return _native_topic_codecs[key]


def _topic_fields(data, cls):
    if type(data) is dict and len(data) == len(cls._fields):
        # The native codec checks field names and scalar values. Missing fields
        # take the reference path so Python message defaults are applied.
        return data
    msg = cls.from_dict(data) if isinstance(data, dict) else data
    return {name: getattr(msg, name) for name in msg._fields}


def _pubsub_encode(data, port_type=None):
    """Encode a topic payload.

    Message objects use R2RM/CDR framing. An explicit type applies port encoding and
    validation. Otherwise dictionaries and lists use JSON, bytes pass through,
    and strings use UTF-8."""
    native = _native_topic_codec(port_type)
    if native and native[0] is not None and isinstance(data, (dict, native[1])):
        try:
            return native[0].encode(_topic_fields(data, native[1]))
        except (RuntimeError, OverflowError, TypeError, ValueError):
            # Encoding has no side effects; the reference path owns validation errors.
            pass
    if _msgport is not None and (port_type is not None or isinstance(data, _msgport.Message)):
        return _msgport.encode_for_port(port_type or _msgport.PortType(""), data, "topic")
    if isinstance(data, (bytes, bytearray)):
        return bytes(data)
    if isinstance(data, str):
        return data.encode("utf-8")
    # dict/list/ Other JSON sequencable objects, consistent with the coded path of emit_signal
    return json.dumps(data).encode("utf-8")


def _pubsub_decode(payload):
    """Receives load decoding (old interfaces, returns data only): R2RM frame message object; otherwise JSON→ dict/list, failed as bytes."""
    return _pubsub_decode_checked(payload)[0]


def _pubsub_decode_checked(payload, port_type=None):
    """With _pubsub_decode, return (data, err). Subscriptions state type and err is not empty when frame type does not match."""
    if payload is None:
        return None, ""
    native = _native_topic_codec(port_type)
    if native and native[0] is not None:
        try:
            fields = native[0].decode(memoryview(payload))
            if fields is not None:
                msg = object.__new__(native[1])
                for name, value in fields.items():
                    setattr(msg, name, value)
                return msg, ""
        except (RuntimeError, ValueError):
            # Preserve off/warn/@humble and malformed-frame behavior in the reference decoder.
            pass
    if _msgport is not None:
        try:
            hdr, ok, err = _msgport.check_incoming(port_type or _msgport.PortType(""), payload)
        except Exception as e:  # noqa: BLE001
            return payload, str(e)
        if hdr is not None:
            if not ok:
                return None, err
            return _msgport.decode_frame(hdr, payload), ""
    raw = bytes(payload)
    try:
        return json.loads(raw.decode("utf-8")), ""
    except Exception:
        return raw, ""


def advertise(topic, congestion_control="drop"):
    """Choose transmit backpressure before the first publish on this topic."""
    if congestion_control not in ("drop", "block"):
        raise ValueError("congestion_control must be drop or block")
    if _zenoh is None:
        raise RuntimeError("r2r_worker_zenoh is unavailable")
    return _zenoh.advertise_topic("__pubsub_pub__:" + str(topic), _pubsub_topic_key(topic), congestion_control)


def publish(topic, data, type=None):  # noqa: A002 - parameters consistent with ROS habits
    """Publish a topic message independently of task DAG bindings.

    Message objects use R2RM/CDR framing. With an explicit type, dictionaries are
    encoded as that message type and raw bytes/text are validated. Other values
    keep the legacy JSON/bytes representation. Return whether publication succeeds."""
    if _zenoh is None:
        print("[WorkerStream] r2r_worker_zenoh 不可用，无法 publish", file=sys.stderr, flush=True)
        return False
    sid = "__pubsub_pub__:" + str(topic)
    key = _pubsub_topic_key(topic)
    lazy_sender = getattr(_zenoh, "publish_topic", None)
    if lazy_sender is None:
        try:
            _zenoh.declare_publisher(sid, key)
        except Exception as e:
            print("[WorkerStream] publish 声明 publisher 失败 (%s): %s" % (topic, e),
                  file=sys.stderr, flush=True)
            return False
    pt = _topic_port_type(type)
    native = _native_topic_codec(pt)
    send_frame = getattr(_zenoh, "publish_topic_frame", None)
    if native and native[0] is not None and send_frame is not None and isinstance(data, (dict, native[1])):
        prepared = None
        try:
            prepared = native[0].prepare(_topic_fields(data, native[1]))
        except (RuntimeError, OverflowError, TypeError, ValueError):
            pass
        if prepared is not None:
            # Sending is outside the fallback block: an uncertain send is never retried.
            if lazy_sender is not None:
                return lazy_sender(sid, key, prepared)
            return send_frame(sid, prepared)
    encoded = _pubsub_encode(data, pt)
    if lazy_sender is not None:
        return lazy_sender(sid, key, encoded)
    return _zenoh.publish(sid, encoded)


class _PubSubSubscription:
    """One C++ topic subscriber and its background polling thread.

    SubscriptionRegistry owns the lifecycle. Explicit unsubscribe or step cleanup
    stops the thread and closes the subscriber; stop() waits for shutdown."""

    _POLL_TIMEOUT_MS = 200  # One-time blocking caps for the extraction cycle; the smaller the stop, the more timely the larger the space is.

    def __init__(self, topic, callback, type=None, **queue_options):  # noqa: A002
        self._queue_options = queue_options
        self.topic = str(topic)
        self._pt = _topic_port_type(type)
        self.rejected = 0
        self.sid = "__pubsub_sub__:" + self.topic
        self.key = _pubsub_topic_key(topic)
        self._callback = callback
        self._read = getattr(_zenoh, "read_view", _zenoh.read)
        self._stop = threading.Event()
        self._thread = threading.Thread(
            target=self._run, name="pubsub-" + self.topic, daemon=True)

    def start(self):
        _zenoh.declare_subscriber(self.sid, self.key, **self._queue_options)
        self._thread.start()

    def _run(self):
        while not self._stop.is_set():
            try:
                payload = self._read(self.sid, self._POLL_TIMEOUT_MS)
            except Exception as e:
                # Reading failure (session closing, etc.) exits the thread, does not turn the screen
                print("[WorkerStream] pubsub 读取失败 (%s): %s" % (self.topic, e),
                      file=sys.stderr, flush=True)
                return
            if payload is None:
                continue  # Overtime, no data. Go back to the top of the cycle and check the stop.
            data, err = _pubsub_decode_checked(payload, self._pt)
            if err:
                mode = _msgport.check_mode() if _msgport is not None else "off"
                print("[WorkerStream] topic %r 类型不符: %s%s" % (
                    self.topic, err, "，已丢弃" if mode == "strict" else ""), file=sys.stderr, flush=True)
                if mode == "strict":
                    self.rejected += 1
                    continue
                data = bytes(payload)
            try:
                self._callback(data)
            except Exception as e:
                # The user callback will never bring down a number of threads.
                print("[WorkerStream] pubsub callback 异常 (%s): %s" % (self.topic, e),
                      file=sys.stderr, flush=True)

    def stop(self, join_timeout=2.0):
        self._stop.set()
        if self._thread.is_alive():
            self._thread.join(timeout=join_timeout)
        # C++ subscriber: Zenoh returns continue to accumulate to deque
        try:
            _zenoh.undeclare(self.sid)
        except Exception:
            pass


class SubscriptionRegistry:
    """Manage all topic subscriptions owned by one primitive instance.

    execute_wrapper() calls stop_all() at step completion so reused Workers retain
    neither background threads nor subscriptions from a previous execution."""

    def __init__(self):
        self._subs = {}  # topic -> _PubSubSubscription
        self._lock = threading.Lock()

    def subscribe(self, topic, callback, type=None, **queue_options):  # noqa: A002
        topic = str(topic)
        if not callable(callback):
            raise TypeError("subscribe() 的 callback 必须可调用")
        with self._lock:
            old = self._subs.pop(topic, None)
        if old is not None:
            old.stop()  # Repeat Subscriptions with topic: replace old ones and avoid two threads receiving the same stream
        sub = _PubSubSubscription(topic, callback, type, **queue_options)
        sub.start()
        with self._lock:
            self._subs[topic] = sub
        return True

    def unsubscribe(self, topic):
        topic = str(topic)
        with self._lock:
            sub = self._subs.pop(topic, None)
        if sub is None:
            return False
        sub.stop()
        return True

    def stop_all(self):
        with self._lock:
            subs = list(self._subs.values())
            self._subs.clear()
        for sub in subs:
            sub.stop()


# -----------------------------------------------------------------------------
# Blob Visit
#
# The data arrives at Worker (C++ side worker_pipe_codec) by original byte through the conduit, which is only a thin envelope.
# Do not do base64: That will allow 100 MB's blob to rise to 133 MB and decode it twice.
#
# Why do you press the label instead of the name?
# ----------------------
# name for blob is filled by the sender, can repeat or be empty, and the primary key is unreliable.
# It's the only stable way to find a place. You can use get_blobs() for your own screening.
# -----------------------------------------------------------------------------


def blob_count():
    """Number of blob entries received during this step"""
    if _zenoh is None:
        return 0
    return _zenoh.blob_count()


def _blob_index_by_port(port):
    """Press source_port to find subscripts for blob and not find returns to None.

    Multiple blob port returns the first at the same time.
    """
    if _zenoh is None:
        return None
    for i in range(_zenoh.blob_count()):
        m = _zenoh.blob_meta(i)
        if m is not None and m.get("port") == port:
            return i
    return None


def _resolve_blob_index(index=None, port=None):
    """Lists (index|port) as a subscript. port gives priority; no 0 (old behaviour) is defaulted."""
    if port is not None and port != "":
        return _blob_index_by_port(port)
    return 0 if index is None else int(index)


def _primitive_blob_index(primitive, index=None, port=None):
    if port:
        indices = getattr(primitive, "_blob_input_indices", {})
        if port in indices:
            return int(indices[port])
        if port in getattr(primitive, "_blob_routes", {}):
            # A mapped but missing input is not the first blob with the same
            # source port on some other upstream step.
            return None
        return _resolve_blob_index(index, port)
    return _resolve_blob_index(index)


def _primitive_blob_read(primitive, reader, index=None, port=None):
    resolved = _primitive_blob_index(primitive, index, port)
    return None if resolved is None else reader(index=resolved)


def get_blob_meta(index=None, port=None):
    """Return input blob metadata without copying its payload.

    The result contains name, mime_type, shape, timestamp_us, size, and port.
    Use port= for declared input routing, or index= (default 0) for legacy indexing.
    Missing ports and out-of-range indices return None."""
    if _zenoh is None:
        return None
    idx = _resolve_blob_index(index, port)
    if idx is None:
        return None
    return _zenoh.blob_meta(int(idx))


def get_blob_data(index=None, port=None):
    """Access to blob data (bytes); returned to None could not be found by port= or lower markup."""
    if _zenoh is None:
        return None
    idx = _resolve_blob_index(index, port)
    if idx is None:
        return None
    return _zenoh.blob_data(int(idx))


def get_blob(index=None, port=None):
    """Return blob metadata and payload bytes under the data key.

    Use get_blob(port="model") for declared input routing. get_blob(0) and
    get_blob() retain legacy indexing. Missing inputs return None. For large blobs,
    get_blob_data() avoids constructing a combined metadata dictionary."""
    idx = _resolve_blob_index(index, port)
    if idx is None:
        return None
    meta = get_blob_meta(index=idx)
    if meta is None:
        return None
    meta = dict(meta)
    meta["data"] = get_blob_data(index=idx)
    return meta


def get_blob_msg(index=None, port=None, port_type=None):
    """Decode an input blob as a message; return None when no input exists.

    R2RM frames decode using their frame type, checked against the declared port.
    Legacy JSON, text, and byte payloads decode according to the port type."""
    data = get_blob_data(index=index, port=port)
    if data is None:
        return None
    if _msgport is None:
        raise RuntimeError("r2r.msg 不可用")
    pt = port_type or _msgport.PortType("")
    hdr, ok, err = _msgport.check_incoming(pt, data)
    if not ok:
        raise _msgport.PortTypeError("blob 端口 %r 类型不符: %s" % (port, err))
    if hdr is not None:
        return _msgport.decode_frame(hdr, data)
    return _msgport.to_message(pt, data)


def get_blobs():
    """Take all references to blob (list, each with get_blob())"""
    return [get_blob(i) for i in range(blob_count())]


BLOB_MIME_R2RM = "application/x-r2rm"


def add_return_blob(data, name="", mime_type="", shape=None, timestamp_us=0, port="", port_type=None):
    """Attach an output blob to the step result returned to Daemon.

    data accepts bytes, bytearray, or UTF-8 text. An optional port names a declared
    output; omitted ports retain legacy index-based handling. Return success.
    The C++ runtime clears returned blobs after the result, isolating reused steps."""
    if _zenoh is None:
        print("[WorkerStream] r2r_worker_zenoh 不可用，无法返回 blob",
              file=sys.stderr, flush=True)
        return False

    native = _native_topic_codec(port_type)
    if native and native[0] is not None and isinstance(data, (dict, native[1])):
        try:
            return native[0].encode(_topic_fields(data, native[1]))
        except (RuntimeError, OverflowError, TypeError, ValueError):
            # Encoding has no side effects; the reference path owns validation errors.
            pass
    if _msgport is not None and (port_type is not None or isinstance(data, _msgport.Message)):
        # Port data type: Message object /dict → R2RM frame,
        # bytes/str → Verifyes as it is by port type (old format). Same set of rules as flow write().
        framed = isinstance(data, (_msgport.Message, dict))
        data = _msgport.encode_for_port(port_type or _msgport.PortType(""), data, port or name,
                                        allow_blobref=False)
        if framed and not mime_type:
            mime_type = BLOB_MIME_R2RM
    if isinstance(data, str):
        data = data.encode("utf-8")
    elif not isinstance(data, (bytes, bytearray)):
        raise TypeError("add_return_blob() 需要消息对象/dict/bytes/str，收到 %s"
                        % type(data).__name__)

    return _zenoh.add_return_blob(bytes(data), str(name), str(mime_type),
                                  [int(x) for x in (shape or [])], int(timestamp_us),
                                  str(port))


def return_blob_count():
    """Number of blob returns from output of this step"""
    if _zenoh is None:
        return 0
    return _zenoh.return_blob_count()


# -----------------------------------------------------------------------------
# Time after correction
#
# Why shouldn't the primitive be used directly in time.time()?
# ------------------------------
# ntp_sync / ntp_sync_online only adjusts the time deviation within the R2R process.
# ** doesn't touch the system clock **. So time.time() gets the uncorrected machine clock -- between nodes.
# It may be a few seconds away. To allow the time stamp to be compared within the cluster, this interface must be used.
#
# Offset is readily visible through shared memory (not a snapshot of dispatch), so the native language is being used while running
# ntp_sync corrects the next time you take the value.
# -----------------------------------------------------------------------------


def time_us():
    """Return corrected Unix time in microseconds.

    When synchronization is unavailable, use the system clock. time_available()
    distinguishes this fallback from a synchronized clock with zero offset."""
    if _zenoh is None or not hasattr(_zenoh, "time_us"):
        return int(time.time() * 1_000_000)
    return _zenoh.time_us()


def time_s():
    """Current time after correction (seconds, float) to replace time.time() directly"""
    return time_us() / 1_000_000.0


def time_offset_us():
    """Current time offset (microseconds). 0 indicates that it has not been corrected or that it happens to be neutral."""
    if _zenoh is None or not hasattr(_zenoh, "time_offset_us"):
        return 0
    return _zenoh.time_offset_us()


def time_available():
    """Return whether the shared clock-offset mechanism is available."""
    if _zenoh is None or not hasattr(_zenoh, "time_available"):
        return False
    return _zenoh.time_available()


def cleanup():
    """Close Zenoh session before Worker exits"""
    if _zenoh is not None and _zenoh.is_open():
        try:
            _zenoh.close()
        except Exception as e:
            print("[WorkerStream] 关闭 Zenoh 会话出错: %s" % e, file=sys.stderr, flush=True)


def install():
    """
    Put the worker mode of Stream into the r2r.base.R2RPrimitiveBase.

    The missing r2r package is not a failure: the pure calculator is not dependent on Stream API.
    """
    try:
        from r2r.base import R2RPrimitiveBase
    except Exception as e:
        print("[WorkerStream] 未能导入 r2r.base，跳过 Stream API 注入: %s" % e, flush=True)
        return False

    # The type of port statement in the primitive spec is taken when the flow handle is injected: the output end is coded / by type,
    # Enter the end check for the frame type (the plan verification ensures that both ends are stated in a consistent manner, which prevents error between the running period and the end).
    def _make_output_stream(self, port_name):
        return get_output_stream(port_name, _declared_port(self, port_name, True))

    def _make_input_stream(self, port_name):
        return get_input_stream(port_name, _declared_port(self, port_name, False))

    R2RPrimitiveBase.get_output_stream = _make_output_stream
    R2RPrimitiveBase.get_input_stream = _make_input_stream
    print("[WorkerStream] Stream API 已注入 R2RPrimitiveBase", flush=True)

    # Blob API also has to cover base class realization.
    #
    # Base class get_blob()/get_blobs() goes self._cpp_context, while _cpp_context only
    # Single process path injection, multi-process Worker never injected -- so they keep returning in Worker
    # None / [], you can't get any blob in the primitive, and you can't miss it. It's fixed.
    # R2r.is_cancelled has always been False is the same root cause.
    #
    # Support for two locations: port (get_blob(port="weights"), recommended, blob by port route)
    # or press the index (get_blob(0)/get_blob(), background).
    # self._cpp_context, Worker is None, so it's covered.
    #
    # The scheduler binds (upstream step, output port) to an exact input index.
    # Never discard upstream identity and match only a shared output port name.
    R2RPrimitiveBase.get_blob = (
        lambda self, index=None, port=None:
        _primitive_blob_read(self, get_blob, index, port))
    R2RPrimitiveBase.get_blobs = lambda self: get_blobs()
    R2RPrimitiveBase.blob_count = lambda self: blob_count()
    R2RPrimitiveBase.get_blob_meta = (
        lambda self, index=None, port=None:
        _primitive_blob_read(self, get_blob_meta, index, port))
    R2RPrimitiveBase.get_blob_data = (
        lambda self, index=None, port=None:
        _primitive_blob_read(self, get_blob_data, index, port))
    R2RPrimitiveBase.add_return_blob = (
        lambda self, data, name="", mime_type="", shape=None, timestamp_us=0, port="":
        add_return_blob(data, name, mime_type, shape, timestamp_us, port,
                        _declared_port(self, port, True) if port else None))

    def _get_blob_msg(self, index=None, port=None):
        resolved = _primitive_blob_index(self, index, port)
        if resolved is None:
            return None
        return get_blob_msg(index=resolved, port_type=_declared_port(self, port, False) if port else None)

    R2RPrimitiveBase.get_blob_msg = _get_blob_msg
    print("[WorkerStream] Blob API 已注入 R2RPrimitiveBase", flush=True)

    # The calibration time is also injected into the base category: self.time_s() in its primitive gets a cluster time stamp.
    # No need to know the existence of r2r_worker_stream. Use time.time() takes uncorrected
    # System clocks, possibly seconds between nodes.
    R2RPrimitiveBase.time_us = lambda self: time_us()
    R2RPrimitiveBase.time_s = lambda self: time_s()
    R2RPrimitiveBase.time_offset_us = lambda self: time_offset_us()
    R2RPrimitiveBase.time_available = lambda self: time_available()
    print("[WorkerStream] 校正时间 API 已注入 R2RPrimitiveBase", flush=True)

    # Free topic to launch / subscription in.
    #
    # publish is non-state, directly switching to a modular level function. subscribe/unsubscribe needs every primitive instance
    # A SubscriptionRegistry to hold background threads and C++ subscriptions and therefore hangs with inert getter
    # Example (created on first call). At the end of the step, click by execute_wrapper
    # _cleanup_pubsub() Unifiedly stop all subscriptions to this instance - Worker reused and leaked if not known
    # Next step.
    def _pubsub_registry(self):
        reg = getattr(self, "_pubsub_registry_obj", None)
        if reg is None:
            reg = SubscriptionRegistry()
            self._pubsub_registry_obj = reg
        return reg

    R2RPrimitiveBase.advertise = lambda self, topic, congestion_control="drop": advertise(topic, congestion_control)
    R2RPrimitiveBase.publish = lambda self, topic, data, type=None: publish(topic, data, type)
    R2RPrimitiveBase.subscribe = (
        lambda self, topic, callback, type=None, **queue_options: _pubsub_registry(self).subscribe(topic, callback, type, **queue_options))
    R2RPrimitiveBase.unsubscribe = (
        lambda self, topic: _pubsub_registry(self).unsubscribe(topic))

    def _cleanup_pubsub(self):
        reg = getattr(self, "_pubsub_registry_obj", None)
        if reg is not None:
            reg.stop_all()

    R2RPrimitiveBase._cleanup_pubsub = _cleanup_pubsub
    print("[WorkerStream] 发布/订阅 API 已注入 R2RPrimitiveBase", flush=True)

    # Injecting signal router API
    # Signal router exposed through _zenoh module calling self. emmit_signal() will be routed here
    if _zenoh is not None:
        # Create a simple signal router wrapper
        class WorkerSignalRouter:
            def __init__(self, session_id, step_id):
                self.session_id = session_id
                self.step_id = step_id

                # Worker has been subscribed to r2r/signal/** at start-up, sharing a queue at the process level.
                # Do not repeat session wildcard at each execution.
                # A subscriber and repeat delivery of the same signal) and do not make an unsafeguarded 500ms sleep.

            def emit_signal(self, session_id, step_id, signal_name, data):
                """Send a signal."""
                try:
                    return _zenoh.emit_signal(session_id, step_id, signal_name, data)
                except Exception as e:
                    print(f"[WorkerSignal] emit_signal failed: {e}", file=sys.stderr, flush=True)
                    return False

            def wait_signal(self, signal_name, timeout_ms):
                """Wait for the signal."""
                try:
                    return _zenoh.wait_signal(signal_name, timeout_ms)
                except Exception as e:
                    print(f"[WorkerSignal] wait_signal failed: {e}", file=sys.stderr, flush=True)
                    return None

        # Plugging a signal router into the exemplary method of the primitive base class
        # Install signal routing when the primitive instance is created.
        def inject_signal_router(self):
            """Example of signal router to primitive (call before implementation of each step)"""
            if hasattr(self, '_session_id') and hasattr(self, '_step_id'):
                # Sets the current signal session (for sharing memory signal queues)
                try:
                    _zenoh.set_signal_session(self._session_id)
                except Exception as e:
                    print(f"[WorkerSignal] Failed to set signal session: {e}", file=sys.stderr, flush=True)

                _context.debug_mirrors = {}
                if self.params.get('__debug_trace', False):
                    from r2r.trace import invocation_trace
                    from functools import wraps
                    for name in ('serve', 'handle'):
                        original = getattr(self, name, None)
                        if not callable(original):
                            continue
                        @wraps(original)
                        def traced(payload, context, _method=original):
                            with invocation_trace(context):
                                return _method(payload, context)
                        setattr(self, name, traced)
                    for port, topic in _context.output_topics.items():
                        if _context.output_transports.get(port) != 'shm':
                            continue
                        mirror_id = '__debug_mirror_' + port
                        try:
                            _zenoh.declare_debug_mirror(mirror_id, topic + '/__r2r_debug')
                            _context.debug_mirrors[port] = mirror_id
                        except Exception:
                            pass

                self._signal_router = WorkerSignalRouter(self._session_id, self._step_id)
                self._signal_waiter = self._signal_router

                # probe command: Use every log of logger Zenoh
                # Send it in real time. Capture session/step id, logger without knowing them.
                # Permanent tasks (execute does not return) can also use real-time flow logs - without semi-double pipe.
                if hasattr(self, 'logger') and self.logger is not None:
                    _sid = self._session_id
                    _stp = self._step_id
                    def _log_emitter(level, primitive, message):
                        try:
                            _zenoh.emit_log(_sid, _stp, level, primitive, message)
                        except Exception:
                            pass  # Log channel failure does not in any way affect the origin logic
                    if self.params.get('__debug_trace', False):
                        from r2r.trace import current_trace
                        def _debug_log_emitter(level, primitive, message):
                            metadata = dict(current_trace())
                            metadata['attempt'] = self.params.get('__debug_attempt', 1)
                            metadata.setdefault('invocation_id', _sid + '/' + _stp)
                            try:
                                _zenoh.emit_log(_sid, _stp, level, primitive, message, json.dumps(metadata))
                            except Exception:
                                pass
                        self.logger._remote_emitter = _debug_log_emitter
                    else:
                        self.logger._remote_emitter = _log_emitter
            else:
                # session/step id cannot build routers -- this is an anomaly, keep the alarm.
                print("[WorkerSignal] 缺 session_id/step_id，信号路由器未创建",
                      file=sys.stderr, flush=True)

        R2RPrimitiveBase._inject_signal_router = inject_signal_router

    # Injecting collaborative cancellation of queries.
    # r2r.core.is_cancelled relies on ctx.cpp_ctx while _cpp_context only uses a single process path
    # Injection, multi-processed Worker has never been injected, so it has been in False in Worker - the primitive
    # `while not r2r.is_cancelled():` will never quit, and permanent tasks will take hold of Worker permanently.
    # Change here to query the cancellation mark in the shared memory.
    if _zenoh is not None:
        try:
            import r2r as _r2r_pkg
            import r2r.core as _r2r_core
            _r2r_core.is_cancelled = _zenoh.is_cancelled
            _r2r_pkg.is_cancelled = _zenoh.is_cancelled
            print("[WorkerStream] 取消查询已注入 r2r.is_cancelled", flush=True)
        except Exception as e:
            print("[WorkerStream] 注入取消查询失败: %s" % e, file=sys.stderr, flush=True)

    return True


def is_cancelled():
    """Collaborative cancellation of queries (for direct internal and original call at running time)"""
    if _zenoh is None:
        return False
    return _zenoh.is_cancelled()


__all__ = [
    "WorkerStreamContext",
    "WorkerOutputStream",
    "WorkerInputStream",
    "get_worker_context",
    "is_worker_mode",
    "init_zenoh",
    "apply_stream_context",
    "transport_of",
    "get_output_stream",
    "get_input_stream",
    "get_stats",
    "input_queue_stats",
    "publish",
    "SubscriptionRegistry",
    "blob_count",
    "get_blob",
    "get_blobs",
    "get_blob_meta",
    "get_blob_data",
    "add_return_blob",
    "return_blob_count",
    "time_us",
    "time_s",
    "time_offset_us",
    "time_available",
    "cleanup",
    "install",
]
