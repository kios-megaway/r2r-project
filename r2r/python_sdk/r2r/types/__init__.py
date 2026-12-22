""".. deprecated:: 0.6.0
   Legacy data types and their serialization registry. Current port declarations
   use ROS-style .msg types from r2r.msg."""


from typing import Dict, Type, Any

# Legacy type names mapped to implementation classes.
TYPE_REGISTRY: Dict[str, Type] = {}


def register_type(type_name: str):
    """Register a legacy data type under a public name.

    Example:
        @register_type("Detections2D")
        class Detections2D(DataType):
            ..."""
    def decorator(cls):
        TYPE_REGISTRY[type_name] = cls
        return cls
    return decorator


# Import Base Class
from r2r.types.base import DataType

# Import All Data Types
from r2r.types.vision import *
from r2r.types.sensor import *
from r2r.types.robot import *
from r2r.types.basic import *
from r2r.types.custom import *

# Run-time check entry (import after type registration, validate_payload relies on TYPE_REGISTRY)
from r2r.types.validation import validate_payload, PASSTHROUGH_TYPES

__all__ = [
    'DataType',
    'TYPE_REGISTRY',
    'register_type',
    # Vision types
    'Image',
    'BoundingBox2D',
    'Detections2D',
    'Tracks2D',
    # Sensor types
    'PointCloud',
    'CameraInfo',
    # Robot types
    'JointState',
    'Pose',
    # Basic types
    'JSON',
    # Custom passthrough type
    'Custom',
    # Runtime validation
    'validate_payload',
    'PASSTHROUGH_TYPES',
]
