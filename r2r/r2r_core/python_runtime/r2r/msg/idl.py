"""Parse ROS 2 .msg declarations using the Python standard library.

Supported forms include primitive types, bounded strings, fixed arrays, bounded
and unbounded sequences, nested messages, constants, and field defaults.
R2R annotations such as @r2r.unit and @r2r.range are carried in comments and
leave the structural type hash unchanged. The parser supports Python 3.8."""

import ast
import re

PRIMITIVE_TYPES = (
    "bool", "byte", "char",
    "int8", "uint8", "int16", "uint16", "int32", "uint32", "int64", "uint64",
    "float32", "float64", "string", "wstring",
)

_NAME_RE = re.compile(r"^[a-z][a-z0-9_]*$")
_PKG_RE = re.compile(r"^[a-z][a-z0-9_]*$")
_MSG_RE = re.compile(r"^[A-Z][A-Za-z0-9]*$")
_CONST_RE = re.compile(r"^[A-Z]([A-Z0-9_]*[A-Z0-9])?$")
_ANNOT_RE = re.compile(r"@r2r\.([a-z_]+)(?:\s+(\[[^\]]*\]|[^\s@]+))?")

# Empty message will be added to IDL/CDR by a member (rosidl behavior), both Hashi and the line format.
EMPTY_MEMBER = "structure_needs_at_least_one_member"


class MsgParseError(ValueError):
    pass


class FieldType(object):
    """Parsed field type and its bounds.

    base is a primitive type or a full pkg/msg/Name. string_bound limits string
    length. array is None, "fixed", "bounded", or "unbounded"; size is the fixed
    length or sequence upper bound."""

    __slots__ = ("base", "string_bound", "array", "size")

    def __init__(self, base, string_bound=None, array=None, size=None):
        self.base = base
        self.string_bound = string_bound
        self.array = array
        self.size = size

    @property
    def is_primitive(self):
        return self.base in PRIMITIVE_TYPES

    @property
    def is_string(self):
        return self.base in ("string", "wstring")

    def element(self):
        """Return the element type of an array or sequence."""
        return FieldType(self.base, self.string_bound)

    def __eq__(self, o):
        return isinstance(o, FieldType) and (self.base, self.string_bound, self.array, self.size) == (
            o.base, o.string_bound, o.array, o.size)

    def __ne__(self, o):
        return not self == o

    def __str__(self):
        s = self.base
        if self.string_bound is not None:
            s += "<=%d" % self.string_bound
        if self.array == "fixed":
            s += "[%d]" % self.size
        elif self.array == "bounded":
            s += "[<=%d]" % self.size
        elif self.array == "unbounded":
            s += "[]"
        return s

    __repr__ = __str__


class Field(object):
    __slots__ = ("name", "type", "default", "annotations", "comment")

    def __init__(self, name, ftype, default=None, annotations=None, comment=""):
        self.name = name
        self.type = ftype
        self.default = default
        self.annotations = annotations or {}
        self.comment = comment


class Constant(object):
    __slots__ = ("name", "type", "value")

    def __init__(self, name, ftype, value):
        self.name = name
        self.type = ftype
        self.value = value


class MsgDef(object):
    """Parsed .msg declaration with a full name such as sensor_msgs/msg/Image."""

    __slots__ = ("pkg", "name", "fields", "constants", "source", "comment")

    def __init__(self, pkg, name, fields, constants, source="", comment=""):
        self.pkg = pkg
        self.name = name
        self.fields = fields
        self.constants = constants
        self.source = source
        self.comment = comment

    @property
    def full_name(self):
        return "%s/msg/%s" % (self.pkg, self.name)

    def nested_types(self):
        return [f.type.base for f in self.fields if not f.type.is_primitive]


def parse_type(type_string, context_pkg):
    """Parse a field type expression into FieldType."""
    s = type_string
    array, size = None, None
    if s.endswith("]"):
        lb = s.rfind("[")
        if lb < 0:
            raise MsgParseError("类型 %r 方括号不匹配" % type_string)
        inner = s[lb + 1:-1]
        s = s[:lb]
        if inner == "":
            array = "unbounded"
        elif inner.startswith("<="):
            array, size = "bounded", _parse_uint(inner[2:], type_string)
        else:
            array, size = "fixed", _parse_uint(inner, type_string)
            if size == 0:
                raise MsgParseError("定长数组长度不能为 0: %r" % type_string)

    string_bound = None
    if "<=" in s:
        s, bound = s.split("<=", 1)
        if s not in ("string", "wstring"):
            raise MsgParseError("只有 string/wstring 能带上界: %r" % type_string)
        string_bound = _parse_uint(bound, type_string)

    if s in PRIMITIVE_TYPES:
        base = s
    else:
        parts = s.split("/")
        if len(parts) == 1:
            pkg, name = (context_pkg, s)
            if s == "Header":
                pkg = "std_msgs"
        elif len(parts) == 2:
            pkg, name = parts
        elif len(parts) == 3 and parts[1] == "msg":
            pkg, name = parts[0], parts[2]
        else:
            raise MsgParseError("无法识别的类型 %r" % type_string)
        if not _PKG_RE.match(pkg) or not _MSG_RE.match(name):
            raise MsgParseError("无效的类型名 %r" % type_string)
        base = "%s/msg/%s" % (pkg, name)
    return FieldType(base, string_bound, array, size)


def _parse_uint(s, ctx):
    try:
        v = int(s)
    except ValueError:
        raise MsgParseError("无效的长度 %r（%s）" % (s, ctx))
    if v < 0:
        raise MsgParseError("长度不能为负（%s）" % ctx)
    return v


_INT_RANGES = {
    "int8": (-2 ** 7, 2 ** 7 - 1), "uint8": (0, 2 ** 8 - 1), "char": (0, 2 ** 8 - 1), "byte": (0, 2 ** 8 - 1),
    "int16": (-2 ** 15, 2 ** 15 - 1), "uint16": (0, 2 ** 16 - 1),
    "int32": (-2 ** 31, 2 ** 31 - 1), "uint32": (0, 2 ** 32 - 1),
    "int64": (-2 ** 63, 2 ** 63 - 1), "uint64": (0, 2 ** 64 - 1),
}


def parse_scalar_value(base, text):
    text = text.strip()
    if base == "bool":
        low = text.lower()
        if low in ("true", "1"):
            return True
        if low in ("false", "0"):
            return False
        raise MsgParseError("无效的 bool 值 %r" % text)
    if base in _INT_RANGES:
        try:
            v = int(text, 0)
        except ValueError:
            raise MsgParseError("无效的整数值 %r（%s）" % (text, base))
        lo, hi = _INT_RANGES[base]
        if not lo <= v <= hi:
            raise MsgParseError("值 %d 超出 %s 范围" % (v, base))
        return v
    if base in ("float32", "float64"):
        try:
            return float(text)
        except ValueError:
            raise MsgParseError("无效的浮点值 %r" % text)
    if base in ("string", "wstring"):
        if len(text) >= 2 and text[0] == text[-1] and text[0] in "'\"":
            try:
                return ast.literal_eval(text)
            except Exception:
                return text[1:-1]
        return text
    raise MsgParseError("类型 %s 不能有默认值/常量" % base)


def parse_value(ftype, text):
    """Parse a default value, including arrays such as [1, 2, 3]."""
    if ftype.array is None:
        return parse_scalar_value(ftype.base, text)
    t = text.strip()
    if not (t.startswith("[") and t.endswith("]")):
        raise MsgParseError("数组默认值必须用 [...]: %r" % text)
    if ftype.is_string:
        try:
            vals = list(ast.literal_eval(t))
        except Exception:
            raise MsgParseError("无效的字符串数组默认值 %r" % text)
        vals = [str(v) for v in vals]
    else:
        body = t[1:-1].strip()
        vals = [parse_scalar_value(ftype.base, v) for v in body.split(",")] if body else []
    if ftype.array == "fixed" and len(vals) != ftype.size:
        raise MsgParseError("定长数组默认值长度 %d != %d" % (len(vals), ftype.size))
    if ftype.array == "bounded" and len(vals) > ftype.size:
        raise MsgParseError("有界序列默认值超过上界 %d" % ftype.size)
    return vals


def parse_annotations(comment):
    """Extract @r2r annotations from comments, parsing bracketed values as lists."""
    out = {}
    for m in _ANNOT_RE.finditer(comment or ""):
        key, raw = m.group(1), m.group(2)
        if raw is None:
            out[key] = True
            continue
        if raw.startswith("["):
            try:
                out[key] = list(ast.literal_eval(raw))
                continue
            except Exception:
                pass
        out[key] = raw
    return out


def parse_msg(pkg, name, text, source=""):
    """Parse .msg text into a MsgDef."""
    if not _PKG_RE.match(pkg):
        raise MsgParseError("无效的包名 %r" % pkg)
    if not _MSG_RE.match(name):
        raise MsgParseError("无效的消息名 %r（需大驼峰）" % name)

    fields, constants = [], []
    names = set()
    pending_comments = []
    file_comment = []
    seen_element = False
    last = None
    for lineno, raw in enumerate(text.replace("\t", " ").splitlines(), 1):
        line = raw.rstrip()
        if not line.strip():
            pending_comments = [] if seen_element else pending_comments
            continue
        comment = ""
        idx = line.find("#")
        if idx >= 0:
            comment = line[idx + 1:].strip()
            line = line[:idx]
        if not line.strip():
            # Full-line comment: Indentation leads to the previous element or leaves the next element
            if raw[:1] == " " and last is not None:
                _append_comment(last, comment)
            elif not seen_element:
                file_comment.append(comment)
            else:
                pending_comments.append(comment)
            continue

        where = "%s/%s:%d" % (pkg, name, lineno)
        type_string, _, rest = line.strip().partition(" ")
        rest = rest.strip()
        if not rest:
            raise MsgParseError("%s: 缺少字段名: %r" % (where, raw))
        try:
            ftype = parse_type(type_string, pkg)
        except MsgParseError as e:
            raise MsgParseError("%s: %s" % (where, e))
        full_comment = "\n".join(pending_comments + ([comment] if comment else []))
        pending_comments = []
        seen_element = True

        if "=" in rest:
            cname, _, cval = rest.partition("=")
            cname = cname.strip()
            if not _CONST_RE.match(cname):
                raise MsgParseError("%s: 常量名需全大写: %r" % (where, cname))
            if ftype.array is not None or not ftype.is_primitive:
                raise MsgParseError("%s: 常量只能是基本类型" % where)
            try:
                value = parse_scalar_value(ftype.base, cval)
            except MsgParseError as e:
                raise MsgParseError("%s: %s" % (where, e))
            constants.append(Constant(cname, ftype, value))
            last = None
            continue

        fname, _, default_text = rest.partition(" ")
        if not _NAME_RE.match(fname) or "__" in fname or fname.endswith("_"):
            raise MsgParseError("%s: 无效的字段名 %r" % (where, fname))
        if fname in names:
            raise MsgParseError("%s: 字段重复 %r" % (where, fname))
        names.add(fname)
        default = None
        if default_text.strip():
            if not ftype.is_primitive:
                raise MsgParseError("%s: 嵌套类型字段不能有默认值" % where)
            try:
                default = parse_value(ftype, default_text)
            except MsgParseError as e:
                raise MsgParseError("%s: %s" % (where, e))
        f = Field(fname, ftype, default, parse_annotations(full_comment), full_comment)
        fields.append(f)
        last = f

    return MsgDef(pkg, name, fields, constants, source, "\n".join(file_comment))


def _append_comment(field, comment):
    field.comment = (field.comment + "\n" + comment) if field.comment else comment
    field.annotations.update(parse_annotations(comment))
