"""Helpers for creating, parsing, and transmitting legacy data format objects."""
import json
from typing import Dict, Any, Optional, Type
from .data_types import DataFormat

class DataHelper:
    """Conversion and tunnel helpers for legacy data formats."""

    @staticmethod
    def parse(data: Dict[str, Any], format_class: Type[DataFormat]) -> DataFormat:
        """Construct format_class from a dictionary."""
        return format_class.from_dict(data)

    @staticmethod
    def parse_json(json_str: str, format_class: Type[DataFormat]) -> DataFormat:
        """Construct format_class from JSON text."""
        data = json.loads(json_str)
        return format_class.from_dict(data)

    @staticmethod
    def to_json(obj: DataFormat) -> str:
        """Serialize a data format object as JSON text."""
        return json.dumps(obj.to_dict(), ensure_ascii=False)

    @staticmethod
    def send_to_tunnel(obj: DataFormat, tunnel, validate: bool = True):
        """Serialize and send an object; validate is reserved for future validation."""
        json_str = DataHelper.to_json(obj)
        tunnel.write(json_str.encode('utf-8'))

    @staticmethod
    def receive_from_tunnel(tunnel, format_class: Type[DataFormat],
                           timeout_ms: int = 1000) -> Optional[DataFormat]:
        """Receive and decode an object as format_class; return None on timeout."""
        data_bytes = tunnel.read(timeout_ms)
        if not data_bytes:
            return None

        json_str = data_bytes.decode('utf-8')
        return DataHelper.parse_json(json_str, format_class)


# Easy Functions
def send_data(obj: DataFormat, tunnel):
    """Send a data format object through an output tunnel."""
    DataHelper.send_to_tunnel(obj, tunnel)

def receive_data(tunnel, format_class: Type[DataFormat],
                 timeout_ms: int = 1000) -> Optional[DataFormat]:
    """Receive a data format object from an input tunnel."""
    return DataHelper.receive_from_tunnel(tunnel, format_class, timeout_ms)
