"""Dynamic message classes with CDR and JSON encoding.

CDR uses XCDR1/PLAIN_CDR. Alignment starts at the payload after the four-byte
encapsulation header. Writing uses little endian; reading also accepts big
endian. Strings include a trailing NUL in their length; wide strings contain a
character count followed by UTF-16LE data. Sequences carry a uint32 count and
fixed arrays carry no count. Byte arrays support optional memoryview decoding.
JSON represents byte arrays and sequences as base64 strings.

This module uses the standard library and supports Python 3.8."""

import base64
import json
import math
import os
import struct

from .idl import EMPTY_MEMBER
from .registry import default_registry

CDR_LE_HEADER = b"\x00\x01\x00\x00"
CDR_BE_HEADER = b"\x00\x00\x00\x00"

_FMT = {
    "bool": ("?", 1), "byte": ("B", 1), "char": ("B", 1),
    "int8": ("b", 1), "uint8": ("B", 1),
    "int16": ("h", 2), "uint16": ("H", 2),
    "int32": ("i", 4), "uint32": ("I", 4),
    "int64": ("q", 8), "uint64": ("Q", 8),
    "float32": ("f", 4), "float64": ("d", 8),
}
_BYTES_LIKE = ("uint8", "byte", "char")
_INT_RANGES = {
    "byte": (0, 255), "char": (0, 255), "int8": (-128, 127), "uint8": (0, 255),
    "int16": (-2 ** 15, 2 ** 15 - 1), "uint16": (0, 2 ** 16 - 1),
    "int32": (-2 ** 31, 2 ** 31 - 1), "uint32": (0, 2 ** 32 - 1),
    "int64": (-2 ** 63, 2 ** 63 - 1), "uint64": (0, 2 ** 64 - 1),
}
_F32_MAX = 3.4028234663852886e38


class MsgValueError(ValueError):
    """A message value violates its declared field type, bounds, or array size."""


# ---------------------------------------------------------------------------
# Dynamic Message Class
# ---------------------------------------------------------------------------

class Message(object):
    """Base for dynamic message classes; fields are attributes and _type is the full name."""

    __slots__ = ()
    _type = ""
    _fields = ()
    _msgdef = None
    _registry = None

    def __init__(self, **kwargs):
        unknown = set(kwargs) - set(self._fields)
        if unknown:
            raise MsgValueError("%s 没有字段 %s" % (self._type, ", ".join(sorted(unknown))))
        for f in self._msgdef.fields:
            if f.name in kwargs:
                v = kwargs[f.name]
                if isinstance(v, dict) and not f.type.is_primitive and f.type.array is None:
                    v = message_class(f.type.base, self._registry).from_dict(v)
                setattr(self, f.name, v)
            else:
                setattr(self, f.name, _default_value(f, self._registry))

    def __eq__(self, o):
        return type(o) is type(self) and all(_eq(getattr(self, n), getattr(o, n)) for n in self._fields)

    def __ne__(self, o):
        return not self == o

    def __repr__(self):
        return "%s(%s)" % (self._type, ", ".join("%s=%r" % (n, _short(getattr(self, n))) for n in self._fields))

    def to_dict(self):
        return to_jsonable(self)

    @classmethod
    def from_dict(cls, data):
        return from_jsonable(cls._type, data, cls._registry)


def _eq(a, b):
    if isinstance(a, float) and isinstance(b, float) and math.isnan(a) and math.isnan(b):
        return True
    if isinstance(a, (bytes, bytearray, memoryview)) or isinstance(b, (bytes, bytearray, memoryview)):
        try:
            return bytes(a) == bytes(b)
        except TypeError:
            return False
    if isinstance(a, (list, tuple)) and isinstance(b, (list, tuple)):
        return len(a) == len(b) and all(_eq(x, y) for x, y in zip(a, b))
    return a == b


def _short(v):
    if isinstance(v, (bytes, bytearray, memoryview)) and len(v) > 16:
        return "<%d bytes>" % len(v)
    if isinstance(v, list) and len(v) > 8:
        return v[:8] + ["...(%d)" % len(v)]
    return v


def _scalar_default(base):
    if base == "bool":
        return False
    if base in ("float32", "float64"):
        return 0.0
    if base in ("string", "wstring"):
        return ""
    return 0


def _default_value(f, reg):
    ft = f.type
    if f.default is not None:
        v = f.default
        if ft.array is not None and ft.base in _BYTES_LIKE:
            return bytes(v)
        return list(v) if isinstance(v, list) else v
    if ft.array is None:
        if ft.is_primitive:
            return _scalar_default(ft.base)
        return message_class(ft.base, reg)()
    if ft.array == "fixed":
        if ft.base in _BYTES_LIKE:
            return bytes(ft.size)
        if ft.is_primitive:
            return [_scalar_default(ft.base)] * ft.size
        cls = message_class(ft.base, reg)
        return [cls() for _ in range(ft.size)]
    return b"" if ft.base in _BYTES_LIKE else []


_class_cache = {}


def message_class(name, registry=None):
    """Return the cached class for a type within a registry, creating it on first use."""
    reg = registry or default_registry()
    d = reg.get(name)
    key = (id(reg), d.full_name)
    cls = _class_cache.get(key)
    if cls is None:
        ns = {
            "__slots__": tuple(f.name for f in d.fields),
            "_type": d.full_name,
            "_fields": tuple(f.name for f in d.fields),
            "_msgdef": d,
            "_registry": reg,
            "__doc__": d.comment or d.full_name,
        }
        for c in d.constants:
            ns[c.name] = c.value
        cls = type(str(d.name), (Message,), ns)
        cls.__module__ = "r2r.msg.%s" % d.pkg
        _class_cache[key] = cls
    return cls


def _coerce(name, value, registry):
    """Normalize a message object or dictionary into a message instance."""
    cls = message_class(name, registry)
    if isinstance(value, cls):
        return value
    if isinstance(value, Message):
        raise MsgValueError("期望 %s，收到 %s" % (cls._type, value._type))
    if isinstance(value, dict):
        return cls.from_dict(value)
    raise MsgValueError("期望 %s 消息或 dict，收到 %s" % (cls._type, type(value).__name__))


# ---------------------------------------------------------------------------
# Validation (writing end)
# ---------------------------------------------------------------------------

def _check_scalar(base, v, path):
    if base == "bool":
        if not isinstance(v, bool):
            raise MsgValueError("%s: 期望 bool，收到 %s" % (path, type(v).__name__))
        return v
    if base in _INT_RANGES:
        if isinstance(v, bool) or not isinstance(v, int):
            raise MsgValueError("%s: 期望整数（%s），收到 %s" % (path, base, type(v).__name__))
        lo, hi = _INT_RANGES[base]
        if not lo <= v <= hi:
            raise MsgValueError("%s: %d 超出 %s 范围 [%d, %d]" % (path, v, base, lo, hi))
        return v
    if base in ("float32", "float64"):
        if isinstance(v, bool) or not isinstance(v, (int, float)):
            raise MsgValueError("%s: 期望浮点数，收到 %s" % (path, type(v).__name__))
        v = float(v)
        if base == "float32" and not math.isinf(v) and not math.isnan(v) and abs(v) > _F32_MAX:
            raise MsgValueError("%s: %g 超出 float32 范围" % (path, v))
        return v
    if base in ("string", "wstring"):
        if not isinstance(v, str):
            raise MsgValueError("%s: 期望字符串，收到 %s" % (path, type(v).__name__))
        return v
    raise MsgValueError("%s: 未知基本类型 %s" % (path, base))


def _check_len(ft, n, path):
    if ft.array == "fixed" and n != ft.size:
        raise MsgValueError("%s: 定长数组需 %d 个元素，收到 %d" % (path, ft.size, n))
    if ft.array == "bounded" and n > ft.size:
        raise MsgValueError("%s: 序列上界 %d，收到 %d" % (path, ft.size, n))


def _check_annotations(f, v, path):
    a = f.annotations
    if not a:
        return
    vals = v if isinstance(v, (list, tuple)) else [v]
    rng = a.get("range")
    if isinstance(rng, list) and len(rng) == 2 and f.type.base not in _BYTES_LIKE:
        lo, hi = rng
        for x in vals:
            if isinstance(x, (int, float)) and not isinstance(x, bool):
                if (lo is not None and x < lo) or (hi is not None and x > hi):
                    raise MsgValueError("%s: %r 超出 @r2r.range [%s, %s]" % (path, x, lo, hi))
    enum = a.get("enum")
    if isinstance(enum, list):
        for x in vals:
            if x not in enum:
                raise MsgValueError("%s: %r 不在 @r2r.enum %s 中" % (path, x, enum))
    shape = a.get("shape")
    if isinstance(shape, str) and isinstance(v, (list, tuple, bytes, bytearray, memoryview)):
        _check_shape(shape, v, path)


def robot_joints():
    """Read R2R_ROBOT_JOINTS, exported from manifest robot.joints; return None if absent."""
    raw = os.environ.get("R2R_ROBOT_JOINTS", "")
    if not raw:
        return None
    try:
        j = json.loads(raw)
    except ValueError:
        return None
    return [str(x) for x in j] if isinstance(j, list) else None


def _check_shape(shape, v, path):
    """Validate @r2r.shape constraints for robot.joints.

    String arrays must match local joint names in order. Numeric arrays must be
    empty or match the joint count. Nodes with no joint declaration skip this check."""
    if shape != "robot.joints":
        return
    joints = robot_joints()
    if joints is None:
        return
    n = len(v)
    if n == 0:
        return
    if isinstance(v, (list, tuple)) and all(isinstance(x, str) for x in v):
        if list(v) != joints:
            raise MsgValueError("%s: 关节名 %s 与本机 robot.joints %s 不一致" % (path, list(v), joints))
        return
    if n != len(joints):
        raise MsgValueError("%s: 长度 %d 与本机关节数 %d 不一致（@r2r.shape robot.joints）" % (path, n, len(joints)))


# ---------------------------------------------------------------------------
# CDR encoding
# ---------------------------------------------------------------------------

class _Writer(object):
    __slots__ = ("buf",)

    def __init__(self):
        self.buf = bytearray()

    def align(self, n):
        pad = (-len(self.buf)) % n
        if pad:
            self.buf.extend(b"\x00" * pad)

    def scalar(self, base, v):
        fmt, size = _FMT[base]
        self.align(size)
        self.buf.extend(struct.pack("<" + fmt, v))

    def string(self, s, wide=False, bound=None, path=""):
        if wide:
            data = s.encode("utf-16-le")
            n = len(data) // 2
            if bound is not None and n > bound:
                raise MsgValueError("%s: wstring 上界 %d，收到 %d" % (path, bound, n))
            self.align(4)
            self.buf.extend(struct.pack("<I", n))
            self.buf.extend(data)
        else:
            data = s.encode("utf-8")
            if bound is not None and len(data) > bound:
                raise MsgValueError("%s: string 上界 %d，收到 %d 字节" % (path, bound, len(data)))
            self.align(4)
            self.buf.extend(struct.pack("<I", len(data) + 1))
            self.buf.extend(data)
            self.buf.append(0)


def _write_value(w, ft, v, reg, path):
    """Write one scalar or nested element."""
    if ft.is_primitive:
        v = _check_scalar(ft.base, v, path)
        if ft.is_string:
            w.string(v, ft.base == "wstring", ft.string_bound, path)
        else:
            w.scalar(ft.base, v)
    else:
        _write_msg(w, _coerce(ft.base, v, reg), reg, path)


def _write_field(w, f, v, reg, path):
    ft = f.type
    if ft.array is None:
        _write_value(w, ft, v, reg, path)
        _check_annotations(f, v, path)
        return
    el = ft.element()
    if ft.base in _BYTES_LIKE:
        if isinstance(v, str):
            raise MsgValueError("%s: uint8 数组需要 bytes/bytearray/list，收到 str" % path)
        try:
            data = bytes(v) if not isinstance(v, (bytes, bytearray, memoryview)) else v
        except (TypeError, ValueError):
            raise MsgValueError("%s: 无法转成字节（%s）" % (path, type(v).__name__))
        n = len(data)
        _check_len(ft, n, path)
        if ft.array != "fixed":
            w.align(4)
            w.buf.extend(struct.pack("<I", n))
        w.buf.extend(data)
        return
    if not isinstance(v, (list, tuple)):
        raise MsgValueError("%s: 期望数组，收到 %s" % (path, type(v).__name__))
    _check_len(ft, len(v), path)
    _check_annotations(f, v, path)
    if ft.array != "fixed":
        w.align(4)
        w.buf.extend(struct.pack("<I", len(v)))
    if ft.is_primitive and not ft.is_string:
        fmt, size = _FMT[ft.base]
        checked = [_check_scalar(ft.base, x, "%s[%d]" % (path, i)) for i, x in enumerate(v)]
        if checked:
            w.align(size)
            w.buf.extend(struct.pack("<%d%s" % (len(checked), fmt), *checked))
        return
    for i, x in enumerate(v):
        _write_value(w, el, x, reg, "%s[%d]" % (path, i))


def _write_msg(w, msg, reg, path):
    d = msg._msgdef
    if not d.fields:
        w.scalar("uint8", 0)  # EMPTY_MEMBER Position
        return
    for f in d.fields:
        _write_field(w, f, getattr(msg, f.name), reg, "%s.%s" % (path, f.name) if path else f.name)


def encode_cdr(type_name, value, registry=None):
    """Encode a message or dictionary as encapsulated CDR; raise MsgValueError for invalid data."""
    reg = registry or default_registry()
    msg = _coerce(type_name, value, reg)
    fields = msg._msgdef.fields
    if len(fields) == 1 and fields[0].type.base == "string" and fields[0].type.array is None:
        field = fields[0]
        data = _check_scalar("string", getattr(msg, field.name), field.name).encode("utf-8")
        if field.type.string_bound is not None and len(data) > field.type.string_bound:
            raise MsgValueError("%s: string 超过声明上界" % field.name)
        return b"".join((CDR_LE_HEADER, struct.pack("<I", len(data) + 1), data, b"\x00"))
    w = _Writer()
    _write_msg(w, msg, reg, "")
    return CDR_LE_HEADER + bytes(w.buf)


# ---------------------------------------------------------------------------
# CDR decode
# ---------------------------------------------------------------------------

class _Reader(object):
    __slots__ = ("mv", "pos", "end", "e", "copy")

    def __init__(self, mv, little, copy):
        self.mv = mv
        self.pos = 0
        self.end = len(mv)
        self.e = "<" if little else ">"
        self.copy = copy

    def align(self, n):
        self.pos += (-self.pos) % n

    def need(self, n):
        if self.pos + n > self.end:
            raise MsgValueError("CDR 数据被截断（位置 %d 需要 %d 字节，总长 %d）" % (self.pos, n, self.end))

    def scalar(self, base):
        fmt, size = _FMT[base]
        self.align(size)
        self.need(size)
        v = struct.unpack_from(self.e + fmt, self.mv, self.pos)[0]
        self.pos += size
        return v

    def u32(self):
        return self.scalar("uint32")

    def raw(self, n):
        self.need(n)
        b = self.mv[self.pos:self.pos + n]
        self.pos += n
        return bytes(b) if self.copy else b

    def string(self, wide):
        n = self.u32()
        if wide:
            self.need(n * 2)
            s = str(self.mv[self.pos:self.pos + n * 2], "utf-16-le" if self.e == "<" else "utf-16-be")
            self.pos += n * 2
            return s
        if n == 0:
            return ""
        self.need(n)
        s = str(self.mv[self.pos:self.pos + n - 1], "utf-8")
        self.pos += n
        return s


def _read_value(r, ft, reg):
    if ft.is_primitive:
        if ft.is_string:
            return r.string(ft.base == "wstring")
        return r.scalar(ft.base)
    return _read_msg(r, message_class(ft.base, reg), reg)


def _read_field(r, ft, reg):
    if ft.array is None:
        return _read_value(r, ft, reg)
    if ft.array == "fixed":
        n = ft.size
    else:
        n = r.u32()
        if ft.array == "bounded" and n > ft.size:
            raise MsgValueError("序列长度 %d 超过上界 %d" % (n, ft.size))
    if ft.base in _BYTES_LIKE:
        return r.raw(n)
    if ft.is_primitive and not ft.is_string:
        fmt, size = _FMT[ft.base]
        if n == 0:
            return []
        r.align(size)
        r.need(n * size)
        vals = list(struct.unpack_from("%s%d%s" % (r.e, n, fmt), r.mv, r.pos))
        r.pos += n * size
        return vals
    el = ft.element()
    return [_read_value(r, el, reg) for _ in range(n)]


def _read_msg(r, cls, reg):
    d = cls._msgdef
    obj = cls.__new__(cls)
    if not d.fields:
        r.scalar("uint8")
        return obj
    for f in d.fields:
        setattr(obj, f.name, _read_field(r, f.type, reg))
    return obj


def decode_cdr(type_name, data, registry=None, copy=True):
    """Decode encapsulated CDR; copy=False returns byte arrays as memoryviews."""
    reg = registry or default_registry()
    mv = memoryview(data)
    if len(mv) < 4:
        raise MsgValueError("CDR 数据过短（%d 字节）" % len(mv))
    head = bytes(mv[:4])
    if head == CDR_LE_HEADER:
        little = True
    elif head == CDR_BE_HEADER:
        little = False
    else:
        raise MsgValueError("不支持的 CDR 封装头 %s（只支持 XCDR1 PLAIN_CDR）" % head.hex())
    r = _Reader(mv[4:], little, copy)
    return _read_msg(r, message_class(type_name, reg), reg)


# ---------------------------------------------------------------------------
# JSON
# ---------------------------------------------------------------------------

def to_jsonable(msg):
    out = {}
    for f in msg._msgdef.fields:
        v = getattr(msg, f.name)
        ft = f.type
        if ft.array is not None and ft.base in _BYTES_LIKE:
            out[f.name] = base64.b64encode(bytes(v)).decode("ascii")
        elif not ft.is_primitive:
            out[f.name] = [to_jsonable(x) for x in v] if ft.array is not None else to_jsonable(v)
        elif isinstance(v, float) and (math.isnan(v) or math.isinf(v)):
            out[f.name] = str(v)  # JSON does not allow NAN/Inf, expressed in string
        elif isinstance(v, (list, tuple)):
            out[f.name] = [str(x) if isinstance(x, float) and (math.isnan(x) or math.isinf(x)) else x for x in v]
        else:
            out[f.name] = v
    return out


def _from_json_scalar(base, v, path):
    if base in ("float32", "float64") and isinstance(v, str) and v.lower() in ("nan", "inf", "-inf"):
        return float(v)
    return v


def from_jsonable(type_name, data, registry=None, strict=True):
    """Build a message from a dictionary, using field defaults; strict rejects unknown fields."""
    reg = registry or default_registry()
    cls = message_class(type_name, reg)
    if not isinstance(data, dict):
        raise MsgValueError("%s: 期望对象，收到 %s" % (cls._type, type(data).__name__))
    names = set(cls._fields)
    if strict:
        extra = set(data) - names
        if extra:
            raise MsgValueError("%s 没有字段 %s" % (cls._type, ", ".join(sorted(extra))))
    obj = cls.__new__(cls)
    for f in cls._msgdef.fields:
        if f.name not in data:
            setattr(obj, f.name, _default_value(f, reg))
            continue
        v = data[f.name]
        ft = f.type
        path = "%s.%s" % (cls._type, f.name)
        if ft.array is not None and ft.base in _BYTES_LIKE:
            if isinstance(v, str):
                try:
                    v = base64.b64decode(v, validate=True)
                except Exception:
                    raise MsgValueError("%s: uint8 数组需 base64 字符串" % path)
            elif isinstance(v, list):
                v = bytes(v)
        elif not ft.is_primitive:
            if ft.array is not None:
                if not isinstance(v, list):
                    raise MsgValueError("%s: 期望数组" % path)
                v = [x if isinstance(x, Message) else from_jsonable(ft.base, x, reg, strict) for x in v]
            elif not isinstance(v, Message):
                v = from_jsonable(ft.base, v, reg, strict)
        elif ft.array is not None and isinstance(v, list):
            v = [_from_json_scalar(ft.base, x, path) for x in v]
        else:
            v = _from_json_scalar(ft.base, v, path)
        setattr(obj, f.name, v)
    return obj


def encode_json(type_name, value, registry=None):
    """Validate through the CDR write path, then encode a message or dictionary as JSON bytes."""
    reg = registry or default_registry()
    msg = _coerce(type_name, value, reg)
    _write_msg(_Writer(), msg, reg, "")  # For verification only
    return json.dumps(to_jsonable(msg), ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def decode_json(type_name, data, registry=None):
    if isinstance(data, (bytes, bytearray, memoryview)):
        data = bytes(data).decode("utf-8")
    try:
        obj = json.loads(data)
    except ValueError as e:
        raise MsgValueError("不是合法 JSON: %s" % e)
    return from_jsonable(type_name, obj, registry)


def validate(type_name, value, registry=None):
    """Return (ok, error) after validating a message, without producing encoded output."""
    try:
        reg = registry or default_registry()
        _write_msg(_Writer(), _coerce(type_name, value, reg), reg, "")
        return True, ""
    except Exception as e:  # noqa: BLE001 - External integration into (ok, err)
        return False, str(e)
