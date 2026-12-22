"""Lazy access to decoded primitive parameters."""

from typing import Any, Optional, Dict
import json
import logging

logger = logging.getLogger(__name__)


class ParamsAccessor:
    """Dictionary-style access to lazily decoded primitive parameters.

    Examples:
        width = self.params["width"]
        threshold = self.params.get("threshold", 0.5)"""

    def __init__(self, primitive, params_json: str):
        self._primitive = primitive
        self._params_json = params_json
        self._params_dict = None
        self._parsed = False

    def _ensure_parsed(self):
        """Decode the parameter dictionary on first access."""
        if not self._parsed:
            try:
                self._params_dict = json.loads(self._params_json) if self._params_json else {}
            except Exception as e:
                logger.warning(f"Failed to parse params JSON: {e}, using empty dict")
                self._params_dict = {}
            self._parsed = True

    def __getitem__(self, key: str) -> Any:
        """Return a parameter value; raise KeyError when absent."""
        self._ensure_parsed()
        if key not in self._params_dict:
            raise KeyError(f"Parameter '{key}' not found")
        return self._params_dict[key]

    def get(self, key: str, default: Any = None) -> Any:
        """Return a parameter value or the supplied default."""
        self._ensure_parsed()
        return self._params_dict.get(key, default)

    def __contains__(self, key: str) -> bool:
        """Return whether a parameter exists."""
        self._ensure_parsed()
        return key in self._params_dict

    def keys(self):
        """Return parameter names."""
        self._ensure_parsed()
        return self._params_dict.keys()

    def values(self):
        """Return parameter values."""
        self._ensure_parsed()
        return self._params_dict.values()

    def items(self):
        """Return parameter name/value pairs."""
        self._ensure_parsed()
        return self._params_dict.items()

    def to_dict(self) -> Dict[str, Any]:
        """Return a copy of the parameter dictionary."""
        self._ensure_parsed()
        return self._params_dict.copy()

    def __repr__(self):
        self._ensure_parsed()
        return f"ParamsAccessor({self._params_dict})"


__all__ = ['ParamsAccessor']
