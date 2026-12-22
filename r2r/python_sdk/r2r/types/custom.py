"""Explicit passthrough data for legacy ports.

Custom accepts arbitrary payloads without structural validation, matching bytes
while documenting the author's intent. To validate a custom structure, register
a DataType subclass with register_type() and implement from_dict()."""

from typing import Any
from dataclasses import dataclass
from r2r.types.base import DataType
from r2r.types import register_type


@register_type("Custom")
@dataclass
class Custom(DataType):
    """Passthrough data; to_dict() and from_dict() preserve the original value."""
    data: Any = None

    def to_dict(self):
        return self.data

    @classmethod
    def from_dict(cls, data):
        return cls(data=data)


__all__ = ['Custom']
