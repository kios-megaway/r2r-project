"""ROS-style message definitions, serialization, and R2RM framing for R2R."""

import types as _types

from .idl import MsgParseError
from .registry import (LEGACY_ALIASES, TypeNotFound, TypeRegistry, builtin_msgs_dir,
                       default_registry, normalize_type_name)
from .codec import (Message, MsgValueError, decode_cdr, decode_json, encode_cdr, encode_json,
                    message_class, validate)

__all__ = [
    "Message", "MsgParseError", "MsgValueError", "TypeNotFound", "TypeRegistry", "LEGACY_ALIASES",
    "builtin_msgs_dir", "default_registry", "normalize_type_name", "message_class",
    "encode_cdr", "decode_cdr", "encode_json", "decode_json", "validate", "get_type",
]


def get_type(name):
    """Return the message class for a type name; equivalent to message_class(name)."""
    return message_class(name)


class _Package(_types.ModuleType):
    """Resolve r2r.msg.<package> attributes to generated message classes."""

    def __init__(self, pkg):
        _types.ModuleType.__init__(self, "r2r.msg." + pkg)
        self._pkg = pkg

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        try:
            cls = message_class("%s/msg/%s" % (self._pkg, name))
        except TypeNotFound:
            raise AttributeError("%s 包里没有消息 %s" % (self._pkg, name))
        setattr(self, name, cls)
        return cls

    def __dir__(self):
        prefix = self._pkg + "/msg/"
        return [n[len(prefix):] for n in default_registry().names() if n.startswith(prefix)]


_packages = {}


def __getattr__(name):  # PEP 562，Python 3.7+
    if name.startswith("_"):
        raise AttributeError(name)
    pkg = _packages.get(name)
    if pkg is None:
        prefix = name + "/msg/"
        if not any(n.startswith(prefix) for n in default_registry().names()):
            raise AttributeError("没有消息包 %r" % name)
        pkg = _packages[name] = _Package(name)
    return pkg
