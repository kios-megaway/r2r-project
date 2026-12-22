"""Port-aware encoding for Worker streams and topic pub/sub.

Message objects use R2RM framing and must match the declared port type. Structured
dictionaries are converted to messages; Json ports keep the legacy raw JSON
representation. Raw bytes/text remain unframed and are checked against the port:
Bytes passes through, Json requires JSON, String requires UTF-8, and structured
types require a matching frame or a valid legacy JSON representation.

Incoming frames check type names and available hashes before decoding. Legacy
unframed input remains bytes. R2R_TYPE_CHECK selects strict, warn, or off;
strict raises or drops invalid data while warn reports the mismatch."""

import hashlib
import json
import os
import sys

from . import frame
from .codec import Message, MsgValueError, decode_cdr, decode_json, encode_cdr, encode_json, message_class
from .registry import TypeNotFound, default_registry, normalize_type_name

BYTES_TYPE = "r2r_msgs/msg/Bytes"
JSON_TYPE = "r2r_msgs/msg/Json"
STRING_TYPE = "std_msgs/msg/String"


def check_mode():
    m = os.environ.get("R2R_TYPE_CHECK", "strict").strip().lower()
    if m in ("off", "none", "false"):
        return "off"
    if m in ("warn", "warning"):
        return "warn"
    return "strict"


class PortTypeError(ValueError):
    """Payload type differs from the port declaration."""


class BlobFetchError(ValueError):
    """An out-of-band blob could not be fetched or failed validation."""


# ---------------------------------------------------------------------------
# Out-of-band storage for large @r2r.blob byte fields.
# ---------------------------------------------------------------------------
# The back end is injected by the operating environment (Worker is the serve_blob/fetch_blob of r2r_worker_zenoh).
# When not injected (single-detection, offline script) write a normal interconnection and the reading end encounters a reference frame to report errors.
_blob_serve = None
_blob_fetch = None


def set_blob_backend(serve, fetch):
    """Set serve(bytes) -> key and fetch(key, timeout_ms) -> bytes; None disables the backend."""
    global _blob_serve, _blob_fetch
    _blob_serve, _blob_fetch = serve, fetch


def blob_threshold():
    """Return the @r2r.blob threshold from R2R_BLOB_THRESHOLD_KB (default 1024; 0 disables)."""
    try:
        kb = int(os.environ.get("R2R_BLOB_THRESHOLD_KB", "1024"))
    except ValueError:
        kb = 1024
    return kb * 1024 if kb > 0 else 0


def _blob_fetch_timeout_ms():
    try:
        return int(os.environ.get("R2R_BLOB_FETCH_TIMEOUT_MS", "10000"))
    except ValueError:
        return 10000


def _iter_blob_fields(msg, prefix=""):
    """Yield (owner, field, path) for annotated variable-length byte arrays."""
    for f in msg._msgdef.fields:
        ft = f.type
        path = prefix + f.name
        if ft.is_primitive:
            if (f.annotations.get("blob") and ft.array in ("unbounded", "bounded")
                    and ft.base in ("uint8", "byte", "char")):
                yield msg, f, path
            continue
        v = getattr(msg, f.name)
        if ft.array is None:
            if isinstance(v, Message):
                for x in _iter_blob_fields(v, path + "."):
                    yield x
        elif isinstance(v, (list, tuple)):
            for i, el in enumerate(v):
                if isinstance(el, Message):
                    for x in _iter_blob_fields(el, "%s[%d]." % (path, i)):
                        yield x


def _detach_blobs(msg):
    """Temporarily clear oversized blob fields and return (detached, restore).

    The caller must invoke restore(). Detached entries contain (path, data).
    This stage checks field bounds; encoding later validates the remaining fields."""
    limit = blob_threshold()
    if not limit or _blob_serve is None:
        return [], lambda: None
    saved, detached = [], []

    def restore():
        for owner, name, v in saved:
            setattr(owner, name, v)
    try:
        for owner, f, path in _iter_blob_fields(msg):
            v = getattr(owner, f.name)
            if not isinstance(v, (bytes, bytearray, memoryview)) or len(v) <= limit:
                continue
            if f.type.array == "bounded" and len(v) > f.type.size:
                raise MsgValueError("%s: 序列上界 %d，收到 %d" % (path, f.type.size, len(v)))
            saved.append((owner, f.name, v))
            detached.append((path, bytes(v)))
            setattr(owner, f.name, b"")
    except Exception:
        restore()
        raise
    return detached, restore


def _resolve_path(msg, path):
    """"a.b[2].data" → (owner, "data")"""
    parts = path.split(".")
    obj = msg
    for part in parts[:-1]:
        if part.endswith("]"):
            name, idx = part[:-1].split("[")
            obj = getattr(obj, name)[int(idx)]
        else:
            obj = getattr(obj, part)
    return obj, parts[-1]


def _fill_blobs(msg, refs):
    if _blob_fetch is None:
        raise BlobFetchError("帧引用了 %d 个 @r2r.blob 字段，但当前环境没有 blob 旁路（只能在 Worker 内读取）" % len(refs))
    timeout = _blob_fetch_timeout_ms()
    for r in refs:
        try:
            data = _blob_fetch(r.key, timeout)
        except Exception as e:  # noqa: BLE001
            raise BlobFetchError("@r2r.blob 字段 %s 拉取失败: %s" % (r.path, e))
        if len(data) != r.size or hashlib.sha256(data).digest() != r.sha256:
            raise BlobFetchError("@r2r.blob 字段 %s 校验失败（期望 %d 字节，收到 %d）" % (r.path, r.size, len(data)))
        owner, name = _resolve_path(msg, r.path)
        setattr(owner, name, data)
    return msg


class PortType(object):
    """Normalized message type, encoding, and local hash for one port."""

    __slots__ = ("declared", "name", "encoding", "humble", "known", "_hash")

    def __init__(self, declared, encoding="cdr"):
        self.declared = declared or ""
        full, _alias, humble = normalize_type_name(self.declared)
        self.name = full
        self.humble = humble
        self.encoding = (encoding or "cdr").lower()
        if self.encoding not in ("cdr", "json"):
            self.encoding = "cdr"
        self.known = bool(full) and full in default_registry()
        self._hash = None

    @property
    def structured(self):
        return self.known and self.name not in (BYTES_TYPE, JSON_TYPE)

    def type_hash(self):
        if self._hash is None:
            self._hash = default_registry().type_hash_bytes(self.name) if self.known else frame.ZERO_HASH
        return self._hash

    def __repr__(self):
        return "PortType(%s, %s)" % (self.name or "<undeclared>", self.encoding)


def _warn(msg):
    print("[r2r.msg] WARNING: %s" % msg, file=sys.stderr, flush=True)


def _fail(msg, mode):
    if mode == "strict":
        raise PortTypeError(msg)
    if mode == "warn":
        _warn(msg)


def _build_msg_frame(name, msg, encoding, h, seq, allow_blobref):
    """Validate and encode a frame before publishing detached blob data.

    Invalid messages leave no orphaned producer cache entries. A failed blob
    publication falls back to an entirely inline frame."""
    enc = encode_json if encoding == "json" else encode_cdr
    code = frame.ENC_JSON if encoding == "json" else frame.ENC_CDR
    detached, restore = _detach_blobs(msg) if allow_blobref else ([], lambda: None)
    try:
        body = enc(name, msg)
    finally:
        restore()
    if not detached:
        return frame.build(name, body, code, h, seq)
    refs = []
    for path, data in detached:
        try:
            key = _blob_serve(data)
        except Exception as e:  # noqa: BLE001 - sidewalks are not available to inline, not write failed.
            _warn("@r2r.blob 字段 %s（%d 字节）旁路不可用，改为内联: %s" % (path, len(data), e))
            return frame.build(name, enc(name, msg), code, h, seq)
        refs.append(frame.BlobRefEntry(path, len(data), hashlib.sha256(data).digest(), key))
    return frame.build(name, body, code, h, seq, blobrefs=refs)


def encode_for_port(pt, data, port_label="", seq=None, allow_blobref=True):
    """Encode a value as bytes; allow_blobref=False keeps @r2r.blob fields inline."""
    mode = check_mode()
    where = "端口 %r（%s）" % (port_label, pt.name or "未声明类型")

    if isinstance(data, Message):
        if pt.known and data._type != pt.name:
            _fail("%s 收到 %s 消息" % (where, data._type), mode)
        name = data._type if (not pt.known or data._type != pt.name) else pt.name
        h = default_registry().type_hash_bytes(name)
        return _build_msg_frame(name, data, pt.encoding, h, seq, allow_blobref)

    if isinstance(data, (dict, list)) and not isinstance(data, Message):
        if pt.structured and isinstance(data, dict):
            try:
                msg = message_class(pt.name).from_dict(data)
                return _build_msg_frame(pt.name, msg, pt.encoding, pt.type_hash(), seq, allow_blobref)
            except (MsgValueError, TypeNotFound) as e:
                _fail("%s 数据不符合 %s: %s" % (where, pt.name, e), mode)
        # Json port / Unknown type / off: old format JSON text
        return json.dumps(data, ensure_ascii=False).encode("utf-8")

    if isinstance(data, str):
        raw = data.encode("utf-8")
    elif isinstance(data, (bytes, bytearray, memoryview)):
        raw = bytes(data)
    else:
        raise TypeError("write() 需要消息对象 / dict / bytes / str，收到 %s" % type(data).__name__)

    if mode != "off" and pt.known:
        _check_raw(pt, raw, where, mode)
    return raw


def _check_raw(pt, raw, where, mode):
    if pt.name == BYTES_TYPE:
        return
    hdr = None
    try:
        hdr = frame.parse(raw)
    except frame.FrameError as e:
        _fail("%s 收到损坏的 R2RM 帧: %s" % (where, e), mode)
        return
    if hdr is not None:
        if not _same_type(pt, hdr):
            _fail("%s 收到 %s 类型的帧" % (where, hdr.type_name), mode)
        return
    if pt.name == JSON_TYPE:
        try:
            json.loads(raw.decode("utf-8"))
        except Exception as e:  # noqa: BLE001
            _fail("%s 声明 %s，但写入的不是合法 JSON: %s" % (where, JSON_TYPE, e), mode)
        return
    if pt.name == STRING_TYPE:
        try:
            raw.decode("utf-8")
        except UnicodeDecodeError as e:
            _fail("%s 声明 %s，但写入的不是 UTF-8 文本: %s" % (where, STRING_TYPE, e), mode)
        return
    # Old script of structured type: JSON text, which must be capable of interpretation by this type
    try:
        decode_json(pt.name, raw)
    except Exception as e:  # noqa: BLE001
        _fail("%s 声明 %s，写入的数据不符合: %s（结构化端口请 write(消息对象) 或 write(dict)）"
              % (where, pt.name, e), mode)


def _same_type(pt, hdr):
    if not pt.known:
        return True
    if normalize_type_name(hdr.type_name)[0] != pt.name:
        return False
    # Both have Hashbi (Humble Source / @Humble port does not provide Hash)
    if pt.humble or not hdr.has_hash:
        return True
    return hdr.type_hash == pt.type_hash()


def check_incoming(pt, raw):
    """Check frame metadata without fully decoding; return (header_or_none, ok, error)."""
    try:
        hdr = frame.parse(raw)
    except frame.FrameError as e:
        return None, False, "损坏的 R2RM 帧: %s" % e
    if hdr is None:
        return None, True, ""
    if check_mode() == "off" or _same_type(pt, hdr):
        return hdr, True, ""
    if normalize_type_name(hdr.type_name)[0] != pt.name:
        return hdr, False, "收到 %s，端口声明 %s" % (hdr.type_name, pt.name)
    return hdr, False, "%s 结构哈希不一致（两端 .msg 定义不同）" % pt.name


def decode_frame(hdr, raw, copy=True, fetch_blobs=True):
    """Decode a frame to a message, or bytes for RAW encoding.

    Referenced blobs are fetched, validated, and restored into their fields.
    fetch_blobs=False leaves those fields empty; references remain in hdr.blobrefs."""
    body = frame.payload(raw, hdr)
    if hdr.encoding == frame.ENC_RAW:
        return bytes(body)
    name = normalize_type_name(hdr.type_name)[0]
    if hdr.encoding == frame.ENC_JSON:
        msg = decode_json(name, body)
    elif hdr.encoding == frame.ENC_CDR:
        msg = decode_cdr(name, body, copy=copy)
    else:
        raise MsgValueError("未知的 R2RM 编码 %d" % hdr.encoding)
    if hdr.blobrefs and fetch_blobs:
        _fill_blobs(msg, hdr.blobrefs)
    return msg


def to_message(pt, raw):
    """Convert framed or legacy input to the declared message type for read_msg()."""
    hdr = frame.parse(raw)
    if hdr is not None:
        return decode_frame(hdr, raw)
    if not pt.known:
        raise PortTypeError("端口未声明已知类型，无法把旧格式数据解成消息")
    if pt.name == BYTES_TYPE:
        return message_class(BYTES_TYPE)(data=bytes(raw))
    if pt.name == JSON_TYPE:
        return message_class(JSON_TYPE)(json=bytes(raw).decode("utf-8"))
    if pt.name == STRING_TYPE:
        try:
            return decode_json(STRING_TYPE, raw)
        except Exception:  # Noqa: BLE001 - Old Written Text
            return message_class(STRING_TYPE)(data=bytes(raw).decode("utf-8"))
    return decode_json(pt.name, raw)
