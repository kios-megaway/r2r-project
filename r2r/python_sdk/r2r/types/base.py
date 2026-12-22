"""Base classes for legacy data types."""

from typing import Dict, Any
from abc import ABC, abstractmethod


class DataType(ABC):
    """Base for legacy types with dictionary serialization and deserialization."""

    @abstractmethod
    def to_dict(self) -> Dict[str, Any]:
        """Serialize all fields as a JSON-compatible dictionary."""
        pass

    @classmethod
    @abstractmethod
    def from_dict(cls, data: Dict[str, Any]) -> 'DataType':
        """Construct a typed instance from a dictionary."""
        pass

    def __repr__(self):
        """Return the default string representation."""
        return f"{self.__class__.__name__}({self.to_dict()})"

    def __eq__(self, other):
        """Compare data type values."""
        if not isinstance(other, self.__class__):
            return False
        return self.to_dict() == other.to_dict()
