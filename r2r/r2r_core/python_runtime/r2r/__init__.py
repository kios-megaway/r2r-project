# r2r/__init__.py

# Import Base Class
from .base import R2RPrimitiveBase, PrimitiveResult, LogLevel, PrimitiveLogger

# Import core tool (for advanced usage or global status check)
from .core import (
    primitive,
    replica_stage,
    OutputTunnel,
    InputTunnel,
    open_output,
    open_input,
    is_cancelled
)

# Import data type and help tool
from .data_types import *
from .data_helper import DataHelper, send_data, receive_data
from .primitive_result import PrimitiveResult as Result

# Create r2r Named Space Object to support @r2r.primitive() syntax
class _R2RNamespace:
    primitive = staticmethod(primitive)

r2r = _R2RNamespace()

__all__ = [
    "R2RPrimitiveBase",
    "PrimitiveResult",
    "LogLevel",
    "PrimitiveLogger",
    "Result",
    "primitive",
    "replica_stage",
    "r2r",
    "OutputTunnel",
    "InputTunnel",
    "open_output",
    "open_input",
    "is_cancelled",
    "DataHelper",
    "send_data",
    "receive_data"
]

__version__ = "0.8.0"
# Resource lifecycle API; also available as r2r.resources.
from .resources import ResourceManager, ResourceSpec, ResourceLoader, ResourceResolver
__all__ += ["ResourceManager", "ResourceSpec", "ResourceLoader", "ResourceResolver"]

# Shared resident Task calls use the existing OperationEndpoint/Worker lifecycle.
from .services import ResidentService, ServiceRequest

__all__ += ["ResidentService", "ServiceRequest"]

# One handler context for ordinary steps and resident service requests.
from .invocation import InvocationContext
from .replica_state import StateContext
__all__ += ["InvocationContext", "StateContext"]

# External step lifecycle management through the existing Daemon socket API.
from .management import DaemonClient, CapabilityClient, TaskClient, SessionClient, ResourceClient, StepClient, DaemonError, StepManagementError
__all__ += ["DaemonClient", "CapabilityClient", "TaskClient", "SessionClient", "ResourceClient", "StepClient", "DaemonError", "StepManagementError"]

def __getattr__(name):
    if name in ('MemoryClient', 'Memory', 'MemoryConflict', 'MemoryCommitUnknown'):
        from . import memory
        value = getattr(memory, name)
        globals()[name] = value
        return value
    if name == "InteractionClient":
        from .interaction import InteractionClient
        globals()[name] = InteractionClient
        return InteractionClient
    if name in ('Arbitrator', 'Detection', 'MonitorSample', 'MonitorContext'):
        if name == 'Arbitrator':
            from .arbiter import Arbitrator
            value = Arbitrator
        else:
            from . import monitoring
            value = getattr(monitoring, name)
        globals()[name] = value
        return value
    raise AttributeError("module 'r2r' has no attribute " + repr(name))

__all__ += ["InteractionClient"]

__all__ += ["Arbitrator", "Detection", "MonitorSample", "MonitorContext"]
__all__ += ["MemoryClient", "Memory", "MemoryConflict", "MemoryCommitUnknown"]
