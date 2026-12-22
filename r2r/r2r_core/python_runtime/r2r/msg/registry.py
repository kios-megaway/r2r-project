"""Message registry and RIHS01 type hashes.

Message roots use the ROS package layout <pkg>/msg/*.msg. Sources include the
bundled msgs directory (or R2R_MSGS_DIR), the project's msgs directory, and
colon-separated R2R_MSG_PATH entries. Conflicting definitions for the same type
fail at load time. Hashes follow REP-2011 and rosidl type-description hashing."""

import hashlib
import json
import os

from .idl import EMPTY_MEMBER, MsgParseError, parse_msg

RIHS01_PREFIX = "RIHS01_"

_BASE_IDS = {
    "int8": 2, "uint8": 3, "int16": 4, "uint16": 5, "int32": 6, "uint32": 7,
    "int64": 8, "uint64": 9, "float32": 10, "float64": 11,
    # .msg's char in IDL is uint8, byte is octet
    "char": 3, "byte": 16, "bool": 15,
    "string": 17, "wstring": 18,
}
_BOUNDED_STRING_IDS = {"string": 21, "wstring": 22}
_NESTED_ID = 1
_SUFFIX_OFFSET = {None: 0, "fixed": 48, "bounded": 96, "unbounded": 144}

# The old port type name is the full name (.1). lint/ alerts when loaded.
LEGACY_ALIASES = {
    "bytes": "r2r_msgs/msg/Bytes",
    "string": "std_msgs/msg/String",
    "text": "std_msgs/msg/String",
    "JSON": "r2r_msgs/msg/Json",
    "json": "r2r_msgs/msg/Json",
    "object": "r2r_msgs/msg/Json",
    "Custom": "r2r_msgs/msg/Json",
    "any": "r2r_msgs/msg/Json",
    "Image": "sensor_msgs/msg/Image",
    "PointCloud": "sensor_msgs/msg/PointCloud2",
    "CameraInfo": "sensor_msgs/msg/CameraInfo",
    "JointState": "sensor_msgs/msg/JointState",
    "Pose": "geometry_msgs/msg/Pose",
    "Detections2D": "r2r_msgs/msg/Detections2D",
}


class TypeNotFound(KeyError):
    pass


def normalize_type_name(name):
    """Return (full_name, used_alias, humble_marker) for full, short, or legacy names."""
    s = (name or "").strip()
    humble = False
    if s.endswith("@humble"):
        s, humble = s[:-len("@humble")], True
    if s in LEGACY_ALIASES:
        return LEGACY_ALIASES[s], True, humble
    parts = s.split("/")
    if len(parts) == 2:
        s = "%s/msg/%s" % (parts[0], parts[1])
    return s, False, humble


def _type_id(ft):
    if ft.is_primitive:
        if ft.string_bound is not None:
            base = _BOUNDED_STRING_IDS[ft.base]
        else:
            base = _BASE_IDS[ft.base]
    else:
        base = _NESTED_ID
    return base + _SUFFIX_OFFSET[ft.array]


def _individual_description(msgdef):
    fields = []
    for f in msgdef.fields:
        ft = f.type
        fields.append({
            "name": f.name,
            "type": {
                "type_id": _type_id(ft),
                "capacity": ft.size if ft.array in ("fixed", "bounded") else 0,
                "string_capacity": ft.string_bound or 0,
                "nested_type_name": "" if ft.is_primitive else ft.base,
            },
        })
    if not fields:
        fields.append({"name": EMPTY_MEMBER, "type": {
            "type_id": _BASE_IDS["uint8"], "capacity": 0, "string_capacity": 0, "nested_type_name": ""}})
    return {"type_name": msgdef.full_name, "fields": fields}


class TypeRegistry(object):
    def __init__(self):
        self._defs = {}      # full_name -> MsgDef
        self._hash = {}      # full_name -> RIHS01 string (inertity)
        self.roots = []

    # ---- Loaded ----
    def add_root(self, root):
        """Load root/<pkg>/msg/*.msg; ignore roots that do not exist."""
        if not root or not os.path.isdir(root):
            return 0
        root = os.path.abspath(root)
        if root in self.roots:
            return 0
        self.roots.append(root)
        n = 0
        for pkg in sorted(os.listdir(root)):
            mdir = os.path.join(root, pkg, "msg")
            if not os.path.isdir(mdir):
                continue
            for fn in sorted(os.listdir(mdir)):
                if fn.endswith(".msg"):
                    path = os.path.join(mdir, fn)
                    with open(path, "r", encoding="utf-8") as fh:
                        self.add_text(pkg, fn[:-4], fh.read(), path)
                    n += 1
        return n

    def add_package_dir(self, pkg, msg_dir):
        """Load a primitive package message directory under the supplied package name."""
        n = 0
        if os.path.isdir(msg_dir):
            for fn in sorted(os.listdir(msg_dir)):
                if fn.endswith(".msg"):
                    path = os.path.join(msg_dir, fn)
                    with open(path, "r", encoding="utf-8") as fh:
                        self.add_text(pkg, fn[:-4], fh.read(), path)
                    n += 1
        return n

    def add_text(self, pkg, name, text, source="<string>"):
        d = parse_msg(pkg, name, text, source)
        old = self._defs.get(d.full_name)
        if old is not None:
            if _structure(old) != _structure(d):
                raise MsgParseError("类型 %s 定义冲突：%s 与 %s 结构不同" % (d.full_name, old.source, source))
            return old
        self._defs[d.full_name] = d
        self._hash.clear()
        return d

    # ---- Query ----
    def __contains__(self, name):
        return normalize_type_name(name)[0] in self._defs

    def names(self):
        return sorted(self._defs)

    def get(self, name):
        full = normalize_type_name(name)[0]
        d = self._defs.get(full)
        if d is None:
            raise TypeNotFound("未知类型 %r" % name)
        return d

    def check_resolved(self):
        """Return errors for unresolved nested types and cyclic references."""
        errs = []
        for full, d in self._defs.items():
            for n in d.nested_types():
                if n not in self._defs:
                    errs.append("%s 引用了未知类型 %s" % (full, n))
        state = {}

        def visit(n, stack):
            if state.get(n) == 2 or n not in self._defs:
                return
            if state.get(n) == 1:
                errs.append("循环引用：%s" % " -> ".join(stack + [n]))
                return
            state[n] = 1
            for c in self._defs[n].nested_types():
                visit(c, stack + [n])
            state[n] = 2

        for n in self._defs:
            visit(n, [])
        return errs

    def type_description(self, name):
        """Build the REP-2011 TypeDescription used for hashing, excluding default values."""
        top = self.get(name)
        refs, queue = set(), list(top.nested_types())
        while queue:
            n = queue.pop()
            if n in refs:
                continue
            refs.add(n)
            queue.extend(self.get(n).nested_types())
        return {
            "type_description": _individual_description(top),
            "referenced_type_descriptions": [_individual_description(self.get(n)) for n in sorted(refs)],
        }

    def type_hash(self, name):
        full = self.get(name).full_name
        h = self._hash.get(full)
        if h is None:
            text = json.dumps(self.type_description(full), ensure_ascii=True, allow_nan=False,
                              separators=(", ", ": "), sort_keys=False)
            h = RIHS01_PREFIX + hashlib.sha256(text.encode("utf-8")).hexdigest()
            self._hash[full] = h
        return h

    def type_hash_bytes(self, name):
        return bytes.fromhex(self.type_hash(name)[len(RIHS01_PREFIX):])


def _structure(d):
    return ([(f.name, str(f.type)) for f in d.fields], [(c.name, str(c.type), c.value) for c in d.constants])


def builtin_msgs_dir():
    env = os.environ.get("R2R_MSGS_DIR")
    if env:
        return env
    here = os.path.dirname(os.path.abspath(__file__))
    # Development of tree: r2r/r2r_core/python_runtime/r2r/msg -> r2r/msgs
    # Release package: <pkg>/python_runtime/r2r/msg      -> <pkg>/msgs
    for up in (4, 3):
        cand = os.path.abspath(os.path.join(here, *([".."] * up), "msgs"))
        if os.path.isdir(cand):
            return cand
    return ""


_default = None


def default_registry():
    """Return the process registry for bundled, project, and R2R_MSG_PATH messages."""
    global _default
    if _default is None:
        reg = TypeRegistry()
        directory = builtin_msgs_dir()
        if directory:
            reg.add_root(directory)
        else:
            with open(os.path.join(os.path.dirname(__file__), 'builtin.json'), encoding='utf-8') as stream:
                for path, text in json.load(stream).items():
                    package, _, filename = path.split('/')
                    reg.add_text(package, filename[:-4], text, 'builtin:' + path)
        proj = os.environ.get("R2R_PROJECT_DIR")
        if proj:
            reg.add_root(os.path.join(proj, "msgs"))
        for p in os.environ.get("R2R_MSG_PATH", "").split(os.pathsep):
            reg.add_root(p)
        _default = reg
    return _default
