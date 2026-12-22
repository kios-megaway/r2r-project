"""Basic legacy data types."""

from typing import Any, Dict
from dataclasses import dataclass
from r2r.types.base import DataType
from r2r.types import register_type


@register_type("JSON")
@dataclass
class JSON(DataType):
    """A value that can be serialized as JSON."""
    data: Dict[str, Any]

    def to_dict(self):
        return self.data

    @classmethod
    def from_dict(cls, data):
        return cls(data=data)


@register_type("String")
@dataclass
class String(DataType):
    """A text value."""
    value: str

    def to_dict(self):
        return {"value": self.value}

    @classmethod
    def from_dict(cls, data):
        if isinstance(data, str):
            return cls(value=data)
        return cls(value=data["value"])

    def __str__(self):
        return self.value


@register_type("Integer")
@dataclass
class Integer(DataType):
    """An integer value."""
    value: int

    def to_dict(self):
        return {"value": self.value}

    @classmethod
    def from_dict(cls, data):
        if isinstance(data, int):
            return cls(value=data)
        return cls(value=data["value"])

    def __int__(self):
        return self.value


@register_type("Float")
@dataclass
class Float(DataType):
    """A floating-point value."""
    value: float

    def to_dict(self):
        return {"value": self.value}

    @classmethod
    def from_dict(cls, data):
        if isinstance(data, (int, float)):
            return cls(value=float(data))
        return cls(value=data["value"])

    def __float__(self):
        return self.value


@register_type("Boolean")
@dataclass
class Boolean(DataType):
    """A boolean value."""
    value: bool

    def to_dict(self):
        return {"value": self.value}

    @classmethod
    def from_dict(cls, data):
        if isinstance(data, bool):
            return cls(value=data)
        return cls(value=data["value"])

    def __bool__(self):
        return self.value


__all__ = [
    'JSON',
    'String',
    'Integer',
    'Float',
    'Boolean',
]
